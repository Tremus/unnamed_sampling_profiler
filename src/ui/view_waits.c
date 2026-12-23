/* Waits view: the wait stacks of the current range ranked
 * by total time waited, with the count of waits and who ended them. A row opens
 * to its wakers (thread, count, time), then the waits ended by an interrupt
 * handler (no thread blamed), those with no wake-up found, and those of unknown
 * length. The result's rows are in order of first appearance; the view ranks
 * them by the chosen column each frame, on integers only (no name is looked up
 * while sorting). Names are formatted for the rows in view alone.
 *
 * UI state only: the sort, the keyboard row and the open rows as hashes of the
 * stack's function keys, so they survive a rebuild. A key that is provisional
 * (module not read yet) changes identity when symbols arrive, so a row opened
 * by hand then closes, as in the call tree. Clear resets all of it. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "symbols/symbols.h"
#include "ui/func_label.h"
#include "ui/view.h"
#include "ui/waits_rank.h"

enum { WAITS_COL_STACK, WAITS_COL_TOTAL, WAITS_COL_MAX, WAITS_COL_COUNT, WAITS_COL_WAKERS };
enum { ROW_STACK, ROW_WAKER, ROW_INTERRUPT, ROW_NOWAKE, ROW_UNKNOWN };
enum { FRAMES_SHOWN = 3 };   /* innermost frames in a stack's label */

typedef struct WaitsRow {
    uint8_t  kind;
    uint32_t wait;    /* the AggWaitRow */
    uint32_t waker;   /* ROW_WAKER: the AggWaker */
} WaitsRow;

typedef struct WaitsState {
    cui_table_sort sort;
    int            cursor;
    bool           has_cursor;
    uint64_t       cursor_path;
    uint64_t      *open;        /* sorted path hashes of open rows */
    uint32_t       open_n, open_cap;
    uint64_t       sel_path;    /* the stack row the user picked here ... */
    uint32_t       sel_gen;     /* ... for this selection generation */
    bool           touched;     /* the user opened or closed a row */
    bool           collapse_req; /* Collapse all was pressed: applied before the next frame's tree is built */
    uint32_t       epoch;       /* the session epoch the state belongs to */
    /* per frame scratch */
    cui_tree_node *nodes;
    WaitsRow           *rows;
    uint64_t      *hash;
    uint32_t       n, cap;
    WaitRank      *rank;
    uint32_t       rank_cap;
} WaitsState;

static WaitsState g_w = { .sort = { WAITS_COL_TOTAL, true }, .cursor = -1 };

/* ------------------------------------------------------------- open set */

static uint32_t waits_open_find(const WaitsState *s, uint64_t h)
{
    uint32_t lo = 0, hi = s->open_n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (s->open[mid] < h) lo = mid + 1; else hi = mid;
    }
    return lo;
}

static bool waits_open_has(const WaitsState *s, uint64_t h)
{
    uint32_t i = waits_open_find(s, h);
    return i < s->open_n && s->open[i] == h;
}

static void waits_open_add(WaitsState *s, uint64_t h)
{
    uint32_t i = waits_open_find(s, h);
    if (i < s->open_n && s->open[i] == h) return;
    if (s->open_n == s->open_cap) {
        uint32_t nc = s->open_cap ? s->open_cap * 2 : 256;
        uint64_t *p = realloc(s->open, (size_t)nc * sizeof *p);
        if (!p) return;
        s->open = p;
        s->open_cap = nc;
    }
    memmove(s->open + i + 1, s->open + i, (size_t)(s->open_n - i) * sizeof *s->open);
    s->open[i] = h;
    s->open_n++;
}

static void waits_open_remove(WaitsState *s, uint64_t h)
{
    uint32_t i = waits_open_find(s, h);
    if (i >= s->open_n || s->open[i] != h) return;
    memmove(s->open + i, s->open + i + 1, (size_t)(s->open_n - i - 1) * sizeof *s->open);
    s->open_n--;
}

/* The open set holds only rows of the current result: when it has grown well
 * past the rows now shown, drop the hashes no top row has. One binary search
 * per top row (the set is sorted), then one compaction. */
static void waits_open_prune(WaitsState *s, uint32_t tops)
{
    if (s->open_n <= 4096 || s->open_n <= 2 * tops) return;
    uint8_t *keep = calloc(s->open_n, 1);
    if (!keep) return;
    for (uint32_t j = 0; j < tops; j++) {
        uint32_t i = waits_open_find(s, s->hash[j]);
        if (i < s->open_n && s->open[i] == s->hash[j]) keep[i] = 1;
    }
    uint32_t k = 0;
    for (uint32_t i = 0; i < s->open_n; i++)
        if (keep[i]) s->open[k++] = s->open[i];
    s->open_n = k;
    free(keep);
}

static void waits_state_reset(WaitsState *s)
{
    s->open_n = 0;
    s->cursor = -1;
    s->has_cursor = false;
    s->sel_gen = 0;
    s->touched = false;
    s->collapse_req = false;
}

/* ---------------------------------------------------------------- hashing */

static uint64_t mix(uint64_t h, uint64_t v)
{
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h *= 0xff51afd7ed558ccdull;
    return h ^ (h >> 32);
}

static uint64_t waits_key_hash(const AggFuncKey *k)
{
    uint64_t h = mix(0x1234567ull, k->flags);
    h = mix(h, k->module);
    h = mix(h, k->start);
    h = mix(h, k->inl_line);
    h = mix(h, (uint64_t)(uintptr_t)k->inl_name);
    h = mix(h, (uint64_t)(uintptr_t)k->inl_file);
    return h;
}

/* ------------------------------------------------------------ accessors */

static const AggFunction *wfunc(const AggWaits *w, uint32_t i) { return (const AggFunction *)seg_at(&w->functions, i); }
static const AggTreeNode *wnode(const AggWaits *w, uint32_t i) { return (const AggTreeNode *)seg_at(&w->tree, i); }
static const AggWaitRow *wrow(const AggWaits *w, uint32_t i) { return (const AggWaitRow *)seg_at(&w->rows, i); }
static const AggWaker *wwaker(const AggWaits *w, uint32_t i) { return (const AggWaker *)seg_at(&w->wakers, i); }

static bool waits_selectable(const AggFuncKey *k) { return !(k->flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED)); }

/* The leaf function's key of a wait row, NULL when the tree has none. */
static const AggFuncKey *leaf_key(const AggWaits *w, const AggWaitRow *r)
{
    if (r->node >= seg_count(&w->tree)) return NULL;
    uint32_t f = wnode(w, r->node)->func;
    if (f == SESSION_NONE || f >= seg_count(&w->functions)) return NULL;
    return &wfunc(w, f)->key;
}

/* Hash of the whole stack: every function key from the leaf up to the process
 * node. Bounded by the tree's depth. */
static uint64_t stack_hash(const AggWaits *w, const AggWaitRow *r)
{
    uint64_t h = 0x57ac4ull;
    uint32_t nodes = seg_count(&w->tree), funcs = seg_count(&w->functions);
    uint32_t n = r->node;
    for (uint32_t guard = 0; n < nodes && guard < 4096; guard++) {
        const AggTreeNode *tn = wnode(w, n);
        if (tn->func != SESSION_NONE && tn->func < funcs) h = mix(h, waits_key_hash(&wfunc(w, tn->func)->key));
        n = tn->parent;
    }
    return h;
}

/* ---------------------------------------------------------------- labels */

static const char *waits_base_name(const char *path)
{
    const char *b = strrchr(path, '/');
    return b ? b + 1 : path;
}

static const char *waits_string_at(const ViewCtx *vc, uint32_t i)
{
    if (!i || i >= vc->snap->strings) return NULL;
    return session_string(vc->session, i)->ptr;
}

/* "name (tid N)" for a waker thread, with its process when known. */
static void waker_label(const ViewCtx *vc, const AggWaker *k, char *buf, size_t cap)
{
    uint32_t proc = k->process;
    char who[96] = "";
    if (k->thread != SESSION_NONE && k->thread < vc->snap->threads) {
        const SessionThread *t = session_thread(vc->session, k->thread);
        const char *nm = waits_string_at(vc, atomic_load_acquire_u32(&t->name));
        if (nm && *nm) snprintf(who, sizeof who, "%s (tid %llu)", nm, (unsigned long long)t->tid);
        else snprintf(who, sizeof who, "thread %llu", (unsigned long long)t->tid);
        if (proc == SESSION_NONE) proc = t->process;
    } else if (proc != SESSION_NONE) {
        snprintf(who, sizeof who, "unknown thread");
    } else {
        snprintf(buf, cap, "unknown waker");
        return;
    }
    if (proc != SESSION_NONE && proc < vc->snap->processes) {
        const SessionProcess *p = session_process(vc->session, proc);
        const char *path = waits_string_at(vc, atomic_load_acquire_u32(&p->name));
        const char *base = path ? waits_base_name(path) : "";
        if (*base) { snprintf(buf, cap, "%s in %s (pid %u)", who, base, (unsigned)p->pid); return; }
        snprintf(buf, cap, "%s in pid %u", who, (unsigned)p->pid);
        return;
    }
    snprintf(buf, cap, "%s", who);
}

/* The innermost frames of a stack, "leaf < caller < caller". */
static void stack_label(const ViewCtx *vc, const AggWaits *w, const AggWaitRow *r, char *buf, size_t cap)
{
    size_t len = 0;
    int shown = 0;
    uint32_t nodes = seg_count(&w->tree), funcs = seg_count(&w->functions);
    uint32_t n = r->node;
    bool more = false;
    if (cap) buf[0] = 0;
    for (uint32_t guard = 0; n < nodes && guard < 4096; guard++) {
        const AggTreeNode *tn = wnode(w, n);
        n = tn->parent;
        if (tn->func == SESSION_NONE || tn->func >= funcs) continue;
        const AggFuncKey *k = &wfunc(w, tn->func)->key;
        if (k->flags & AGG_FUNC_PROCESS) break;
        if (shown == FRAMES_SHOWN) { more = true; break; }
        char nm[160];
        view_func_name(vc, k, nm, sizeof nm);
        int put = snprintf(buf + len, cap - len, "%s%s", shown ? " < " : "", nm);
        if (put < 0 || (size_t)put >= cap - len) { len = cap - 1; break; }
        len += (size_t)put;
        shown++;
    }
    if (more && len + 4 < cap) snprintf(buf + len, cap - len, " ...");
}

/* ---------------------------------------------------------- tree build */

static bool waits_grow_nodes(WaitsState *s, uint32_t need)
{
    if (need <= s->cap) return true;
    uint32_t nc = s->cap ? s->cap : 1024;
    while (nc < need) nc *= 2;
    cui_tree_node *a = realloc(s->nodes, (size_t)nc * sizeof *a);
    if (a) s->nodes = a;
    WaitsRow *b = realloc(s->rows, (size_t)nc * sizeof *b);
    if (b) s->rows = b;
    uint64_t *c = realloc(s->hash, (size_t)nc * sizeof *c);
    if (c) s->hash = c;
    if (!a || !b || !c) return false;
    s->cap = nc;
    return true;
}

static bool has_detail(const AggWaitRow *r)
{
    return r->first_waker != SESSION_NONE || r->interrupt_wakeups || r->no_wakeup || r->unknown_duration;
}

static uint32_t waker_count(const AggWaits *w, const AggWaitRow *r)
{
    uint32_t n = 0, total = seg_count(&w->wakers);
    for (uint32_t k = r->first_waker; k != SESSION_NONE && k < total && n < total; k = wwaker(w, k)->next) n++;
    return n;
}

static int add_node(WaitsState *s, WaitsRow row, uint64_t hash, int parent, bool expandable)
{
    if (!waits_grow_nodes(s, s->n + 1)) return -1;
    uint32_t id = s->n++;
    s->rows[id] = row;
    s->hash[id] = hash;
    s->nodes[id].parent = parent;
    s->nodes[id].first_child = -1;
    s->nodes[id].next_sibling = -1;
    s->nodes[id].flags = expandable ? CUI_TREE_HAS_CHILDREN : 0;
    return (int)id;
}

/* The children of an open stack row: its wakers (most waits first), then the
 * rows that name no thread. */
static void link_children(WaitsState *s, const AggWaits *w, int parent, uint32_t wait_idx)
{
    const AggWaitRow *r = wrow(w, wait_idx);
    uint64_t ph = s->hash[parent];
    int last = -1;
#define CHILD(row_, h_) do { \
        int c_ = add_node(s, (row_), (h_), parent, false); \
        if (c_ >= 0) { \
            if (last < 0) s->nodes[parent].first_child = c_; else s->nodes[last].next_sibling = c_; \
            last = c_; \
        } } while (0)

    uint32_t nw = waker_count(w, r);
    if (nw) {
        WaitRank *rk = malloc((size_t)nw * sizeof *rk);
        if (rk) {
            uint32_t m = 0, total = seg_count(&w->wakers);
            for (uint32_t k = r->first_waker; k != SESSION_NONE && k < total && m < nw; k = wwaker(w, k)->next) {
                const AggWaker *wk = wwaker(w, k);
                rk[m++] = (WaitRank){ wk->count, wk->total_ns, wk->count, k };
            }
            waits_rank_sort(rk, m, true);
            for (uint32_t i = 0; i < m; i++) {
                const AggWaker *wk = wwaker(w, rk[i].idx);
                uint64_t h = mix(mix(ph, 1), ((uint64_t)wk->thread << 32) ^ wk->process);
                CHILD(((WaitsRow){ ROW_WAKER, wait_idx, rk[i].idx }), h);
            }
            free(rk);
        }
    }
    if (r->interrupt_wakeups) CHILD(((WaitsRow){ ROW_INTERRUPT, wait_idx, 0 }), mix(ph, 2));
    if (r->no_wakeup) CHILD(((WaitsRow){ ROW_NOWAKE, wait_idx, 0 }), mix(ph, 3));
    if (r->unknown_duration) CHILD(((WaitsRow){ ROW_UNKNOWN, wait_idx, 0 }), mix(ph, 4));
#undef CHILD
    if (last >= 0) s->nodes[parent].flags |= CUI_TREE_OPEN;
}

/* ------------------------------------------------------------------- draw */

static void waits_cell_time(cui_ctx *ui, uint64_t ns)
{
    char t[32];
    view_format_ns(ns, t, sizeof t);
    cui_data_grid_cell_text(ui, t);
}

static void cell_total(cui_ctx *ui, uint64_t ns, uint64_t whole)
{
    char t[32], b[64];
    view_format_ns(ns, t, sizeof t);
    uint32_t x10 = waits_share_x10(ns, whole);
    snprintf(b, sizeof b, "%s  %u.%u%%", t, (unsigned)(x10 / 10), (unsigned)(x10 % 10));
    cui_data_grid_cell_text(ui, b);
}

static void cell_count(cui_ctx *ui, uint32_t n)
{
    char b[24];
    snprintf(b, sizeof b, "%u", (unsigned)n);
    cui_data_grid_cell_text(ui, b);
}

/* The order of wakers everywhere (same as waits_rank_sort on count): more
 * waits, then more time, then the older entry. */
static bool waker_before(const AggWaits *w, uint32_t a, uint32_t b)
{
    const AggWaker *x = wwaker(w, a), *y = wwaker(w, b);
    if (x->count != y->count) return x->count > y->count;
    if (x->total_ns != y->total_ns) return x->total_ns > y->total_ns;
    return a < b;
}

/* One line for a stack row's Wakers column: the two threads that ended most of
 * its waits, then interrupt and no-wake-up counts. */
static void wakers_summary(const ViewCtx *vc, const AggWaits *w, const AggWaitRow *r, char *buf, size_t cap)
{
    uint32_t best[2] = { SESSION_NONE, SESSION_NONE };
    uint32_t total = seg_count(&w->wakers), seen = 0, nwk = 0;
    for (uint32_t k = r->first_waker; k != SESSION_NONE && k < total && seen++ < total; k = wwaker(w, k)->next) {
        nwk++;
        if (best[0] == SESSION_NONE || waker_before(w, k, best[0])) { best[1] = best[0]; best[0] = k; }
        else if (best[1] == SESSION_NONE || waker_before(w, k, best[1])) best[1] = k;
    }
    size_t len = 0;
    if (cap) buf[0] = 0;
#define APPEND(...) do { if (len + 1 < cap) { int p_ = snprintf(buf + len, cap - len, __VA_ARGS__); \
        if (p_ > 0) len += (size_t)p_ < cap - len ? (size_t)p_ : cap - len - 1; } } while (0)
    for (int i = 0; i < 2; i++) {
        if (best[i] == SESSION_NONE) continue;
        char who[128];
        waker_label(vc, wwaker(w, best[i]), who, sizeof who);
        APPEND("%s%s x%u", len ? ", " : "", who, (unsigned)wwaker(w, best[i])->count);
    }
    if (nwk > 2) APPEND(" +%u more", (unsigned)(nwk - 2));
    if (r->interrupt_wakeups) APPEND("%sinterrupt x%u", len ? ", " : "", (unsigned)r->interrupt_wakeups);
    if (r->no_wakeup) APPEND("%sno wake-up x%u", len ? ", " : "", (unsigned)r->no_wakeup);
#undef APPEND
}

void view_waits_draw(ViewCtx *vc)
{
    cui_ctx *ui = vc->ui;
    WaitsState *s = &g_w;
    const AggWaits *w = vc->stale ? NULL : vc->waits;

    if (vc->stale || (vc->snap && s->epoch != vc->snap->epoch)) {   /* Clear: nothing of the old session stays */
        waits_state_reset(s);
        if (vc->snap) s->epoch = vc->snap->epoch;
    }
    if (s->collapse_req) {
        s->collapse_req = false;
        s->open_n = 0;
    }
    if (!w) {
        view_placeholder(vc, "Waits", "Waiting for samples.");
        return;
    }
    uint32_t nrows = seg_count(&w->rows);
    if (nrows == 0) {
        view_placeholder(vc, "Waits", "No waits in this range.");
        return;
    }

    /* Rank the stacks on integers: no label is built before the sort. */
    if (nrows > s->rank_cap) {
        WaitRank *nr = realloc(s->rank, (size_t)nrows * sizeof *nr);
        if (!nr) return;
        s->rank = nr;
        s->rank_cap = nrows;
    }
    uint64_t whole = 0;
    for (uint32_t i = 0; i < nrows; i++) {
        const AggWaitRow *r = wrow(w, i);
        uint64_t key = s->sort.column == WAITS_COL_MAX ? r->max_ns : s->sort.column == WAITS_COL_COUNT ? r->count : r->total_ns;
        s->rank[i] = (WaitRank){ key, r->total_ns, r->count, i };
        whole += r->total_ns;
    }
    waits_rank_sort(s->rank, nrows, s->sort.descending);

    s->n = 0;
    /* link the top level, then the open rows' children after it */
    int prev = -1, root = -1;
    for (uint32_t i = 0; i < nrows; i++) {
        uint32_t wi = s->rank[i].idx;
        const AggWaitRow *r = wrow(w, wi);
        int id = add_node(s, (WaitsRow){ ROW_STACK, wi, 0 }, stack_hash(w, r), -1, has_detail(r));
        if (id < 0) break;
        if (prev >= 0) s->nodes[prev].next_sibling = id; else root = id;
        prev = id;
    }
    if (root < 0) return;
    uint32_t tops = s->n;

    /* A screenshot has no pointer: it opens the heaviest stack, until the user's
     * own open set exists (never in a screenshot). */
    if (vc->screenshot && !s->touched) waits_open_add(s, s->hash[root]);
    for (uint32_t i = 0; i < tops; i++)
        if ((s->nodes[i].flags & CUI_TREE_HAS_CHILDREN) && waits_open_has(s, s->hash[i]))
            link_children(s, w, (int)i, s->rows[i].wait);
    waits_open_prune(s, tops);

    /* Highlight: the stack picked here, or every stack ending in a function picked elsewhere. */
    ViewState *vs = vc->state;
    bool own = s->sel_gen == vs->selection_gen;
    if (vs->has_selected)
        for (uint32_t i = 0; i < tops; i++) {
            const AggFuncKey *k = leaf_key(w, wrow(w, s->rows[i].wait));
            if (own ? s->hash[i] == s->sel_path : (k && memcmp(k, &vs->selected, sizeof *k) == 0))
                s->nodes[i].flags |= CUI_TREE_SELECTED;
        }

    s->cursor = -1;
    if (s->has_cursor)
        for (uint32_t i = 0; i < s->n; i++)
            if (s->hash[i] == s->cursor_path) { s->cursor = (int)i; break; }

    cui_row(ui, .gap = 8, .pad = 6, .align = CUI_ALIGN_CENTER) {
        if (cui_button(ui, "Collapse all", .variant = CUI_BUTTON_OUTLINE, .size = CUI_SIZE_SM)) {
            s->collapse_req = true;   /* the tree of this frame is built; the next one starts closed */
            s->touched = true;
        }
        char total[32], line[96];
        view_format_ns(whole, total, sizeof total);
        snprintf(line, sizeof line, "%u wait stacks, %s waited", (unsigned)nrows, total);
        cui_muted(ui, line);
    }

    static const cui_grid_column cols[] = {
        { "Stack",    420, CUI_TEXT_LEFT,  false, false, 0, false },
        { "Total",    160, CUI_TEXT_RIGHT, true,  false, 0, true },
        { "Longest",  100, CUI_TEXT_RIGHT, true,  false, 1, true },
        { "Waits",     80, CUI_TEXT_RIGHT, true,  false, 0, true },
        { "Ended by", 360, CUI_TEXT_LEFT,  false, false, 2, false },
    };
    cui_tree_table_begin(ui, "waits", cols, 5, s->nodes, (int)s->n, .root = root, .sort = &s->sort,
                         .cursor = &s->cursor, .guides = true, .row_height = 26);
    int n;
    while ((n = cui_tree_table_row(ui)) >= 0) {
        const WaitsRow *rw = &s->rows[n];
        const AggWaitRow *r = wrow(w, rw->wait);
        char name[240], who[240];
        switch (rw->kind) {
        case ROW_STACK:
            stack_label(vc, w, r, name, sizeof name);
            wakers_summary(vc, w, r, who, sizeof who);
            cui_tree_table_name(ui, name, NULL);
            cell_total(ui, r->total_ns, whole);
            waits_cell_time(ui, r->max_ns);
            cell_count(ui, r->count);
            cui_data_grid_cell_text(ui, who);
            break;
        case ROW_WAKER: {
            const AggWaker *wk = wwaker(w, rw->waker);
            waker_label(vc, wk, name, sizeof name);
            uint32_t x10 = waits_share_x10(wk->count, r->count);
            snprintf(who, sizeof who, "%u.%u%% of this stack's waits", (unsigned)(x10 / 10), (unsigned)(x10 % 10));
            cui_tree_table_name(ui, name, NULL);
            cell_total(ui, wk->total_ns, whole);
            cui_data_grid_cell_text(ui, "");
            cell_count(ui, wk->count);
            cui_data_grid_cell_text(ui, who);
            break;
        }
        default: {
            uint32_t c = rw->kind == ROW_INTERRUPT ? r->interrupt_wakeups
                       : rw->kind == ROW_NOWAKE ? r->no_wakeup : r->unknown_duration;
            const char *what = rw->kind == ROW_INTERRUPT ? "Interrupt wake-ups (no thread blamed)"
                             : rw->kind == ROW_NOWAKE ? "No wake-up found"
                             : "Of these, length unknown (counted, no time)";
            cui_tree_table_name(ui, what, NULL);
            cui_data_grid_cell_text(ui, "");
            cui_data_grid_cell_text(ui, "");
            cell_count(ui, c);
            cui_data_grid_cell_text(ui, "");
            break;
        }
        }
    }
    cui_tree_table_events ev = cui_tree_table_end(ui);

    for (int k = 0; k < ev.load_count; k++)
        if (ev.load[k] >= 0 && (uint32_t)ev.load[k] < s->n) s->nodes[ev.load[k]].flags &= ~(uint32_t)CUI_TREE_LOADING;
    for (uint32_t i = 0; i < tops; i++) {
        if (!(s->nodes[i].flags & CUI_TREE_HAS_CHILDREN)) continue;
        bool was = waits_open_has(s, s->hash[i]);
        bool now = (s->nodes[i].flags & CUI_TREE_OPEN) != 0;
        if (was == now) continue;
        if (now) waits_open_add(s, s->hash[i]); else waits_open_remove(s, s->hash[i]);
        s->touched = true;
    }
    s->has_cursor = s->cursor >= 0 && s->cursor < (int)s->n;
    if (s->has_cursor) s->cursor_path = s->hash[s->cursor];

    if (ev.selection_changed) {
        int pick = -1;
        if (s->has_cursor && (s->nodes[s->cursor].flags & CUI_TREE_SELECTED)) pick = s->cursor;
        for (uint32_t i = 0; pick < 0 && i < s->n; i++)
            if (s->nodes[i].flags & CUI_TREE_SELECTED) pick = (int)i;
        if (pick >= 0 && s->rows[pick].kind == ROW_STACK) {
            const AggFuncKey *k = leaf_key(w, wrow(w, s->rows[pick].wait));
            if (k && waits_selectable(k)) view_select(vs, k);
            else view_deselect(vs);
            s->sel_path = s->hash[pick];
            s->sel_gen = vs->selection_gen;
        } else if (pick < 0) {
            view_deselect(vs);
            s->sel_gen = vs->selection_gen;
        }   /* a waker row names no function: the selection stays */
    }
}
