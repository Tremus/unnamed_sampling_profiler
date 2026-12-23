/* Functions view: every function of the current query as
 * a flat list, heaviest self time first; a row opens to its callers.
 *
 * Opening walks the aggregate's own structure, one level per step: a function
 * with self time opens through its node under the inverted tree (the callers
 * that reach its self time, then their callers, each row the self time that
 * path accounts for); a function with none opens through its caller edges
 * (each row the time of that caller-to-callee pair, which cannot be told
 * apart by path). The view keeps only UI state: the sort, the keyboard node
 * and the open rows as hashes of the path of function keys from the top, so
 * openness survives a rebuild. Each frame it links a cui_tree_node array for
 * the functions plus the open rows, and the table draws just the rows in view. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui/func_label.h"
#include "ui/view.h"

enum { FN_COL_NAME, FN_COL_SELF, FN_COL_TOTAL, FN_COL_SAMPLES, FN_COL_MODULE };
enum { ROW_FUNC, ROW_INV, ROW_EDGE };

typedef struct Row {
    uint8_t  kind;
    uint32_t idx;        /* ROW_FUNC, ROW_EDGE: function; ROW_INV: inverted node */
    uint32_t func;       /* the row's function */
    uint32_t samples;
    uint64_t ns;         /* ROW_FUNC: self; ROW_INV: self through this path; ROW_EDGE: pair time */
} Row;

typedef struct FunctionsState {
    cui_table_sort sort;
    int            cursor;
    uint64_t      *open;        /* sorted path hashes of open rows */
    uint32_t       open_n, open_cap;
    uint64_t       sel_path;    /* the row the user picked here ... */
    uint32_t       sel_gen;     /* ... for this selection generation */
    bool           shot_open;   /* screenshot: the first row was opened */
    /* per frame scratch */
    cui_tree_node *nodes;
    Row           *rows;
    uint64_t      *hash;
    uint32_t       n, cap;
    Row           *tmp;         /* sibling scratch */
    uint32_t       tmp_n, tmp_cap;
    const ViewCtx *vc;
    uint32_t       reset_serial;
} FunctionsState;

static FunctionsState g_fn = { .sort = { FN_COL_SELF, true }, .cursor = -1 };

/* ------------------------------------------------------------- open set */

static uint32_t fn_open_find(const FunctionsState *s, uint64_t h)   /* first index with open[i] >= h */
{
    uint32_t lo = 0, hi = s->open_n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (s->open[mid] < h) lo = mid + 1; else hi = mid;
    }
    return lo;
}

static bool fn_open_has(const FunctionsState *s, uint64_t h)
{
    uint32_t i = fn_open_find(s, h);
    return i < s->open_n && s->open[i] == h;
}

static void fn_open_add(FunctionsState *s, uint64_t h)
{
    uint32_t i = fn_open_find(s, h);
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

static void fn_open_remove(FunctionsState *s, uint64_t h)
{
    uint32_t i = fn_open_find(s, h);
    if (i >= s->open_n || s->open[i] != h) return;
    memmove(s->open + i, s->open + i + 1, (size_t)(s->open_n - i - 1) * sizeof *s->open);
    s->open_n--;
}

/* ---------------------------------------------------------------- hashing */

static uint64_t fn_mix(uint64_t h, uint64_t v)
{
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h *= 0xff51afd7ed558ccdull;
    return h ^ (h >> 32);
}

static uint64_t fn_key_hash(const AggFuncKey *k)
{
    uint64_t h = fn_mix(0x7654321ull, k->flags);
    h = fn_mix(h, k->module);
    h = fn_mix(h, k->start);
    h = fn_mix(h, k->inl_line);
    h = fn_mix(h, (uint64_t)(uintptr_t)k->inl_name);
    h = fn_mix(h, (uint64_t)(uintptr_t)k->inl_file);
    return h;
}

/* ------------------------------------------------------------ accessors */

static const AggFunction *tfunc(const AggProfile *p, uint32_t i) { return (const AggFunction *)seg_at(&p->functions, i); }
static const AggEdge *fn_tedge(const AggProfile *p, uint32_t i) { return (const AggEdge *)seg_at(&p->edges, i); }
static const AggTreeNode *inode(const AggProfile *p, uint32_t i) { return (const AggTreeNode *)seg_at(&p->inverted, i); }
static const AggTreeNode *fn_tnode(const AggProfile *p, uint32_t i) { return (const AggTreeNode *)seg_at(&p->tree, i); }

static bool fn_selectable(const AggFuncKey *k) { return !(k->flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED)); }

/* ------------------------------------------------------------ sorting */

typedef struct FnSortCtx {
    const AggProfile *p;
    cui_table_sort    sort;
    const ViewCtx    *vc;
    const char       *pool;   /* name or module text of each function, by pool_off[function] */
    const uint32_t   *pool_off;
} FnSortCtx;
static FnSortCtx g_sc;   /* UI thread only, set around each qsort */

static int cmp_u64(uint64_t a, uint64_t b) { return a < b ? -1 : a > b ? 1 : 0; }

static int func_cmp(const void *pa, const void *pb)
{
    const Row *ra = pa, *rb = pb;
    const AggFunction *fa = tfunc(g_sc.p, ra->idx), *fb = tfunc(g_sc.p, rb->idx);
    int c = 0;
    switch (g_sc.sort.column) {
    case FN_COL_NAME: case FN_COL_MODULE:
        c = strcmp(g_sc.pool + g_sc.pool_off[ra->idx], g_sc.pool + g_sc.pool_off[rb->idx]);
        break;
    case FN_COL_TOTAL:   c = cmp_u64(fa->total_ns, fb->total_ns); break;
    case FN_COL_SAMPLES: c = cmp_u64(fa->total_samples, fb->total_samples); break;
    default:          c = cmp_u64(fa->self_ns, fb->self_ns); break;
    }
    if (g_sc.sort.descending) c = -c;
    if (c) return c;
    c = cmp_u64(fb->self_ns, fa->self_ns);   /* ties: more self time, then creation order */
    if (c) return c;
    return ra->idx < rb->idx ? -1 : ra->idx > rb->idx;
}

static int weight_cmp(const void *pa, const void *pb)   /* callers: heaviest first */
{
    const Row *a = pa, *b = pb;
    int c = cmp_u64(b->ns, a->ns);
    if (c) return c;
    return a->idx < b->idx ? -1 : a->idx > b->idx;
}

/* ----------------------------------------------------------- tree build */

static bool fn_grow_nodes(FunctionsState *s, uint32_t need)
{
    if (need <= s->cap) return true;
    uint32_t nc = s->cap ? s->cap : 1024;
    while (nc < need) nc *= 2;
    cui_tree_node *a = realloc(s->nodes, (size_t)nc * sizeof *a);
    if (a) s->nodes = a;
    Row *b = realloc(s->rows, (size_t)nc * sizeof *b);
    if (b) s->rows = b;
    uint64_t *c = realloc(s->hash, (size_t)nc * sizeof *c);
    if (c) s->hash = c;
    if (!a || !b || !c) return false;
    s->cap = nc;
    return true;
}

static bool tmp_push(FunctionsState *s, Row r)
{
    if (s->tmp_n == s->tmp_cap) {
        uint32_t nc = s->tmp_cap ? s->tmp_cap * 2 : 256;
        Row *t = realloc(s->tmp, (size_t)nc * sizeof *t);
        if (!t) return false;
        s->tmp = t;
        s->tmp_cap = nc;
    }
    s->tmp[s->tmp_n++] = r;
    return true;
}

/* Does the row have callers to show? */
static bool has_callers(const AggProfile *p, const Row *r)
{
    switch (r->kind) {
    case ROW_INV:  return inode(p, r->idx)->first_child != SESSION_NONE;
    case ROW_EDGE: return tfunc(p, r->idx)->first_caller != SESSION_NONE;
    default: {
        const AggFunction *f = tfunc(p, r->idx);
        if (f->inverted_node != SESSION_NONE) return inode(p, f->inverted_node)->first_child != SESSION_NONE;
        return f->first_caller != SESSION_NONE;
    }
    }
}

static void gather_callers(FunctionsState *s, const AggProfile *p, const Row *r)
{
    if (r->kind == ROW_EDGE || (r->kind == ROW_FUNC && tfunc(p, r->idx)->inverted_node == SESSION_NONE)) {
        for (uint32_t e = tfunc(p, r->idx)->first_caller; e != SESSION_NONE; e = fn_tedge(p, e)->next_same_callee) {
            const AggEdge *ed = fn_tedge(p, e);
            if (!tmp_push(s, (Row){ ROW_EDGE, ed->caller, ed->caller, ed->samples, ed->ns })) break;
        }
        return;
    }
    uint32_t node = r->kind == ROW_INV ? r->idx : tfunc(p, r->idx)->inverted_node;
    for (uint32_t c = inode(p, node)->first_child; c != SESSION_NONE; c = inode(p, c)->next_sibling) {
        const AggTreeNode *n = inode(p, c);
        if (!tmp_push(s, (Row){ ROW_INV, c, n->func, n->total_samples, n->total_ns })) break;
    }
}

/* Links rows tmp[base..] as siblings below parent_idx (-1: top level), then
 * the open ones' callers. Returns the first cui node, -1 for none. */
static int link_level(FunctionsState *s, const AggProfile *p, uint32_t base, int parent_idx, uint64_t parent_hash)
{
    uint32_t k = s->tmp_n - base;
    if (k == 0) return -1;
    uint32_t first = s->n;
    if (!fn_grow_nodes(s, first + k)) { s->tmp_n = base; return -1; }
    for (uint32_t i = 0; i < k; i++) {
        uint32_t id = first + i;
        s->rows[id] = s->tmp[base + i];
        s->hash[id] = fn_mix(parent_hash, fn_key_hash(&tfunc(p, s->rows[id].func)->key));
        s->nodes[id].parent = parent_idx;
        s->nodes[id].first_child = -1;
        s->nodes[id].next_sibling = i + 1 < k ? (int)(id + 1) : -1;
        s->nodes[id].flags = has_callers(p, &s->rows[id]) ? CUI_TREE_HAS_CHILDREN : 0;
    }
    s->n = first + k;
    s->tmp_n = base;   /* the siblings now live in rows[] */

    for (uint32_t i = 0; i < k; i++) {
        uint32_t id = first + i;
        if (!(s->nodes[id].flags & CUI_TREE_HAS_CHILDREN) || !fn_open_has(s, s->hash[id])) continue;
        uint32_t cb = s->tmp_n;
        gather_callers(s, p, &s->rows[id]);
        qsort(s->tmp + cb, s->tmp_n - cb, sizeof *s->tmp, weight_cmp);
        int fc = link_level(s, p, cb, (int)id, s->hash[id]);
        if (fc >= 0) {
            s->nodes[id].first_child = fc;
            s->nodes[id].flags |= CUI_TREE_OPEN;
        }
    }
    return (int)first;
}

/* ------------------------------------------------------------------- draw */

static void cell_time(cui_ctx *ui, uint64_t ns, uint64_t whole)
{
    char t[32], b[64];
    view_format_ns(ns, t, sizeof t);
    if (whole) snprintf(b, sizeof b, "%s  %.1f%%", t, 100.0 * (double)ns / (double)whole);
    else snprintf(b, sizeof b, "%s", t);
    cui_data_grid_cell_text(ui, b);
}

void view_functions_draw(ViewCtx *vc)
{
    cui_ctx *ui = vc->ui;
    FunctionsState *s = &g_fn;
    const AggProfile *p = vc->stale ? NULL : vc->profile;
    uint32_t fn_n = p ? seg_count(&p->functions) : 0;

    if (vc->stale || s->reset_serial != vc->reset_serial) { /* a clear or new capture, even if this tab was hidden */
        s->open_n = 0;
        s->sel_path = 0;
        s->cursor = -1;
        s->shot_open = false;
        s->reset_serial = vc->reset_serial;
    }
    if (!p) {
        view_placeholder(vc, "Functions", "Waiting for samples.");
        return;
    }
    if (seg_count(&p->tree) < 2) {
        view_placeholder(vc, "Functions", "No samples in this range.");
        return;
    }
    uint64_t whole = fn_tnode(p, 0)->total_ns;

    s->vc = vc;
    s->n = 0;
    s->tmp_n = 0;
    for (uint32_t i = 0; i < fn_n; i++) {
        const AggFunction *f = tfunc(p, i);
        if (f->key.flags & AGG_FUNC_PROCESS) continue;
        if (!tmp_push(s, (Row){ ROW_FUNC, i, i, f->total_samples, f->self_ns })) break;
    }
    if (s->tmp_n == 0) {
        view_placeholder(vc, "Functions", "No functions in this range.");
        return;
    }
    g_sc.p = p; g_sc.sort = s->sort; g_sc.vc = vc;
    g_sc.pool = NULL; g_sc.pool_off = NULL;
    char *pool = NULL;
    uint32_t *poff = NULL;
    if (s->sort.column == FN_COL_NAME || s->sort.column == FN_COL_MODULE) {
        /* format each text once, not twice per comparison */
        size_t cap = (size_t)s->tmp_n * 48 + 64, len = 0;
        pool = malloc(cap);
        poff = malloc((size_t)fn_n * sizeof *poff);
        if (pool && poff) {
            for (uint32_t i = 0; i < s->tmp_n; i++) {
                char txt[200];
                const AggFuncKey *k = &tfunc(p, s->tmp[i].idx)->key;
                if (s->sort.column == FN_COL_NAME) view_func_name(vc, k, txt, sizeof txt);
                else view_func_module(vc, k, txt, sizeof txt);
                size_t l = strlen(txt) + 1;
                if (len + l > cap) {
                    cap = cap * 2 + l;
                    char *np = realloc(pool, cap);
                    if (!np) { len = (size_t)-1; break; }
                    pool = np;
                }
                poff[s->tmp[i].idx] = (uint32_t)len;
                memcpy(pool + len, txt, l);
                len += l;
            }
        }
        if (pool && poff && len != (size_t)-1) { g_sc.pool = pool; g_sc.pool_off = poff; }
        else g_sc.sort.column = FN_COL_SELF;   /* out of memory: fall back to self time */
    }
    qsort(s->tmp, s->tmp_n, sizeof *s->tmp, func_cmp);
    free(pool);
    free(poff);

    cui_row(ui, .gap = 8, .pad = 6, .align = CUI_ALIGN_CENTER) {
        if (cui_button(ui, "Collapse all", .variant = CUI_BUTTON_OUTLINE, .size = CUI_SIZE_SM)) s->open_n = 0;
        char total[32], line[96];
        view_format_ns(whole, total, sizeof total);
        snprintf(line, sizeof line, "%u functions, %s", (unsigned)s->tmp_n, total);
        cui_muted(ui, line);
    }

    /* A screenshot has no pointer: it opens the heaviest function's callers. */
    if (vc->screenshot && !s->shot_open) {
        s->shot_open = true;
        fn_open_add(s, fn_mix(0, fn_key_hash(&tfunc(p, s->tmp[0].func)->key)));
    }
    int root = link_level(s, p, 0, -1, 0);
    if (root < 0 || s->n == 0) return;

    /* Highlight: the row picked here, or every use of a function picked elsewhere. */
    ViewState *vs = vc->state;
    bool own = s->sel_gen == vs->selection_gen;
    if (vs->has_selected)
        for (uint32_t i = 0; i < s->n; i++) {
            const AggFuncKey *k = &tfunc(p, s->rows[i].func)->key;
            if (own ? s->hash[i] == s->sel_path : memcmp(k, &vs->selected, sizeof *k) == 0)
                s->nodes[i].flags |= CUI_TREE_SELECTED;
        }

    static const cui_grid_column cols[] = {
        { "Function", 360, CUI_TEXT_LEFT,  true, false, 0, false },
        { "Self",     150, CUI_TEXT_RIGHT, true, false, 0, true },
        { "Total",    150, CUI_TEXT_RIGHT, true, false, 0, true },
        { "Samples",   90, CUI_TEXT_RIGHT, true, false, 1, true },
        { "Module",   160, CUI_TEXT_LEFT,  true, false, 2, false },
    };
    cui_tree_table_begin(ui, "functions", cols, 5, s->nodes, (int)s->n, .root = root, .sort = &s->sort,
                         .cursor = &s->cursor, .guides = true, .row_height = 26);
    int n;
    while ((n = cui_tree_table_row(ui)) >= 0) {
        const Row *r = &s->rows[n];
        const AggFunction *f = tfunc(p, r->func);
        char name[200], mod[96], cnt[24];
        view_func_name(vc, &f->key, name, sizeof name);
        view_func_module(vc, &f->key, mod, sizeof mod);
        cui_tree_table_name(ui, name, NULL);
        if (r->kind == ROW_FUNC) {
            cell_time(ui, f->self_ns, whole);
            cell_time(ui, f->total_ns, whole);
        } else if (r->kind == ROW_INV) {   /* self time reaching the top function through this caller */
            cell_time(ui, r->ns, whole);
            cui_data_grid_cell_text(ui, "");
        } else {                           /* a caller edge: time of the pair */
            cui_data_grid_cell_text(ui, "");
            cell_time(ui, r->ns, whole);
        }
        snprintf(cnt, sizeof cnt, "%u", (unsigned)r->samples);
        cui_data_grid_cell_text(ui, cnt);
        cui_data_grid_cell_text(ui, mod);
    }
    cui_tree_table_events ev = cui_tree_table_end(ui);

    for (int k = 0; k < ev.load_count; k++) s->nodes[ev.load[k]].flags &= ~(uint32_t)CUI_TREE_LOADING;
    for (uint32_t i = 0; i < s->n; i++) {
        if (!(s->nodes[i].flags & CUI_TREE_HAS_CHILDREN)) continue;
        if (s->nodes[i].flags & CUI_TREE_OPEN) fn_open_add(s, s->hash[i]);
        else fn_open_remove(s, s->hash[i]);
    }

    if (ev.selection_changed) {
        int pick = -1;
        if (s->cursor >= 0 && s->cursor < (int)s->n && (s->nodes[s->cursor].flags & CUI_TREE_SELECTED)) pick = s->cursor;
        for (uint32_t i = 0; pick < 0 && i < s->n; i++)
            if (s->nodes[i].flags & CUI_TREE_SELECTED) pick = (int)i;
        if (pick >= 0) {
            const AggFuncKey *k = &tfunc(p, s->rows[pick].func)->key;
            if (fn_selectable(k)) view_select(vs, k);
            else view_deselect(vs);
            s->sel_path = s->hash[pick];
        } else view_deselect(vs);
        s->sel_gen = vs->selection_gen;
    }
}
