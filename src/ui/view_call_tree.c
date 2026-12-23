/* Call tree view: the top-down tree of the current query as a
 * sortable tree table with total, self, samples and module columns.
 *
 * The aggregate tree is the model; this file keeps only UI state: which nodes
 * are open (as hashes of the path from the root, so they survive a rebuild of
 * the result), the sort and the keyboard node. Each frame it links a
 * cui_tree_node array for the open part of the tree only, so a result with a
 * million nodes costs what its open rows cost, and the table draws just the
 * rows in view. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui/func_label.h"
#include "ui/view.h"

enum { COL_NAME, COL_TOTAL, COL_SELF, COL_SAMPLES, COL_MODULE };

typedef struct Sib {
    uint32_t agg;     /* aggregate tree node */
    uint32_t label;   /* offset into the label pool, name or module sorts only */
} Sib;

typedef struct CallTreeState {
    cui_table_sort sort;
    int            cursor;
    uint64_t       cursor_path; /* the keyboard node as a path hash: indices change every frame */
    bool           has_cursor;
    uint64_t      *open;        /* sorted path hashes of open nodes */
    uint32_t       open_n, open_cap, prune_at;
    uint64_t       sel_path;    /* the node the user selected here ... */
    uint32_t       sel_gen;     /* ... for this selection generation */
    bool           auto_done;   /* the hot path opened for this result's symbol generation */
    bool           touched;     /* the user opened or closed a node: no more automatic expansion */
    uint64_t       gen_seen;    /* symbol generation of the result the open set was made for */
    bool           hot_req;
    /* per frame scratch */
    cui_tree_node *nodes;
    uint32_t      *agg;         /* aggregate tree node of each cui node */
    uint64_t      *hash;        /* path hash of each cui node */
    uint32_t       n, cap;
    Sib           *tmp;         /* sibling sort scratch */
    uint32_t       tmp_n, tmp_cap;
    char          *pool;        /* sibling labels for a name or module sort, offsets in Sib.label */
    size_t         pool_n, pool_cap;
    const ViewCtx *vc;
    uint32_t       reset_serial;
} CallTreeState;

static CallTreeState g_ct = { .sort = { COL_TOTAL, true }, .cursor = -1 };

/* ------------------------------------------------------------- open set */

static uint32_t open_find(const CallTreeState *s, uint64_t h)   /* first index with open[i] >= h */
{
    uint32_t lo = 0, hi = s->open_n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (s->open[mid] < h) lo = mid + 1; else hi = mid;
    }
    return lo;
}

static bool open_has(const CallTreeState *s, uint64_t h)
{
    uint32_t i = open_find(s, h);
    return i < s->open_n && s->open[i] == h;
}

static void open_add(CallTreeState *s, uint64_t h)
{
    uint32_t i = open_find(s, h);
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

static void open_remove(CallTreeState *s, uint64_t h)
{
    uint32_t i = open_find(s, h);
    if (i >= s->open_n || s->open[i] != h) return;
    memmove(s->open + i, s->open + i + 1, (size_t)(s->open_n - i - 1) * sizeof *s->open);
    s->open_n--;
}

/* ---------------------------------------------------------------- hashing */

static uint64_t ct_mix(uint64_t h, uint64_t v)
{
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h *= 0xff51afd7ed558ccdull;
    return h ^ (h >> 32);
}

static uint64_t key_hash(const AggFuncKey *k)
{
    uint64_t h = ct_mix(0x1234567ull, k->flags);
    h = ct_mix(h, k->module);
    h = ct_mix(h, k->start);
    h = ct_mix(h, k->inl_line);
    h = ct_mix(h, (uint64_t)(uintptr_t)k->inl_name);
    h = ct_mix(h, (uint64_t)(uintptr_t)k->inl_file);
    return h;
}

/* ------------------------------------------------------------ sorting */

typedef struct SortCtx {
    const AggProfile *p;
    cui_table_sort    sort;
    const ViewCtx    *vc;
} SortCtx;
static SortCtx g_ct_sc;   /* UI thread only, set around each qsort */

static const AggTreeNode *tnode(const AggProfile *p, uint32_t i) { return (const AggTreeNode *)seg_at(&p->tree, i); }
static const AggFunction *ct_tfunc(const AggProfile *p, uint32_t i) { return (const AggFunction *)seg_at(&p->functions, i); }

static int ct_cmp_u64(uint64_t a, uint64_t b) { return a < b ? -1 : a > b ? 1 : 0; }

static int sibling_cmp(const void *pa, const void *pb)
{
    const Sib *sa = pa, *sb = pb;
    uint32_t a = sa->agg, b = sb->agg;
    const AggTreeNode *na = tnode(g_ct_sc.p, a), *nb = tnode(g_ct_sc.p, b);
    int c = 0;
    switch (g_ct_sc.sort.column) {
    case COL_NAME: case COL_MODULE:
        c = strcmp(g_ct.pool + sa->label, g_ct.pool + sb->label);
        break;
    case COL_SELF:    c = ct_cmp_u64(na->self_ns, nb->self_ns); break;
    case COL_SAMPLES: c = ct_cmp_u64(na->total_samples, nb->total_samples); break;
    default:          c = ct_cmp_u64(na->total_ns, nb->total_ns); break;
    }
    if (g_ct_sc.sort.descending) c = -c;
    if (c) return c;
    /* ties: heavier first, then creation order, so the order is stable */
    c = ct_cmp_u64(nb->total_ns, na->total_ns);
    if (c) return c;
    return a < b ? -1 : a > b;
}

/* ----------------------------------------------------------- tree build */

static bool grow_nodes(CallTreeState *s, uint32_t need)
{
    if (need <= s->cap) return true;
    uint32_t nc = s->cap ? s->cap : 1024;
    while (nc < need) nc *= 2;
    cui_tree_node *a = realloc(s->nodes, (size_t)nc * sizeof *a);
    if (a) s->nodes = a;
    uint32_t *b = realloc(s->agg, (size_t)nc * sizeof *b);
    if (b) s->agg = b;
    uint64_t *c = realloc(s->hash, (size_t)nc * sizeof *c);
    if (c) s->hash = c;
    if (!a || !b || !c) return false;
    s->cap = nc;
    return true;
}

/* Links the children of aggregate node `parent` (sorted) below cui node
 * parent_idx; returns the first cui node, -1 for none. Recurses into the open
 * ones, so the depth is the depth of the open path. */
static int build_level(CallTreeState *s, const AggProfile *p, uint32_t parent, int parent_idx, uint64_t parent_hash)
{
    uint32_t base = s->tmp_n;
    bool by_text = s->sort.column == COL_NAME || s->sort.column == COL_MODULE;
    s->pool_n = 0;
    for (uint32_t c = tnode(p, parent)->first_child; c != SESSION_NONE; c = tnode(p, c)->next_sibling) {
        if (s->tmp_n == s->tmp_cap) {
            uint32_t nc = s->tmp_cap ? s->tmp_cap * 2 : 256;
            Sib *t = realloc(s->tmp, (size_t)nc * sizeof *t);
            if (!t) break;
            s->tmp = t;
            s->tmp_cap = nc;
        }
        Sib *sb = &s->tmp[s->tmp_n++];
        sb->agg = c;
        sb->label = 0;
        if (by_text) {   /* each label formatted once, not once per comparison */
            if (s->pool_n + 200 > s->pool_cap) {
                size_t nc = s->pool_cap ? s->pool_cap * 2 : 8192;
                char *pp = realloc(s->pool, nc);
                if (!pp) { by_text = false; continue; }
                s->pool = pp;
                s->pool_cap = nc;
            }
            const AggFuncKey *key = &ct_tfunc(p, tnode(p, c)->func)->key;
            sb->label = (uint32_t)s->pool_n;
            if (s->sort.column == COL_NAME) view_func_name(s->vc, key, s->pool + s->pool_n, 200);
            else view_func_module(s->vc, key, s->pool + s->pool_n, 200);
            s->pool_n += strlen(s->pool + s->pool_n) + 1;
        }
    }
    uint32_t k = s->tmp_n - base;
    if (k == 0) return -1;
    if (!by_text && (s->sort.column == COL_NAME || s->sort.column == COL_MODULE)) s->sort.column = COL_TOTAL;   /* out of memory */
    g_ct_sc.p = p; g_ct_sc.sort = s->sort; g_ct_sc.vc = s->vc;
    qsort(s->tmp + base, k, sizeof *s->tmp, sibling_cmp);

    uint32_t first = s->n;
    if (!grow_nodes(s, first + k)) { s->tmp_n = base; return -1; }
    for (uint32_t i = 0; i < k; i++) {
        uint32_t a = s->tmp[base + i].agg;
        uint32_t id = first + i;
        const AggTreeNode *n = tnode(p, a);
        s->agg[id] = a;
        s->hash[id] = ct_mix(parent_hash, key_hash(&ct_tfunc(p, n->func)->key));
        s->nodes[id].parent = parent_idx;
        s->nodes[id].first_child = -1;
        s->nodes[id].next_sibling = i + 1 < k ? (int)(id + 1) : -1;
        s->nodes[id].flags = n->first_child != SESSION_NONE ? CUI_TREE_HAS_CHILDREN : 0;
    }
    s->n = first + k;
    s->tmp_n = base;   /* the siblings now live in agg[] */

    for (uint32_t i = 0; i < k; i++) {
        uint32_t id = first + i;
        if ((s->nodes[id].flags & CUI_TREE_HAS_CHILDREN) && open_has(s, s->hash[id])) {
            int fc = build_level(s, p, s->agg[id], (int)id, s->hash[id]);
            if (fc >= 0) {
                s->nodes[id].first_child = fc;
                s->nodes[id].flags |= CUI_TREE_OPEN;
            }
        }
    }
    return (int)first;
}

/* ------------------------------------------------------------- hot path */

/* Opens the heaviest path, and any sibling on the way worth a fifth of its
 * parent, so a split like sin against sqrt shows both sides. */
static void hot_open(CallTreeState *s, const AggProfile *p, uint32_t parent, uint64_t parent_hash, uint32_t depth, uint32_t *budget)
{
    if (depth > 512 || *budget == 0) return;
    const AggTreeNode *pn = tnode(p, parent);
    uint32_t best = SESSION_NONE;
    uint64_t best_ns = 0;
    for (uint32_t c = pn->first_child; c != SESSION_NONE; c = tnode(p, c)->next_sibling)
        if (best == SESSION_NONE || tnode(p, c)->total_ns > best_ns) { best = c; best_ns = tnode(p, c)->total_ns; }
    for (uint32_t c = pn->first_child; c != SESSION_NONE; c = tnode(p, c)->next_sibling) {
        const AggTreeNode *cn = tnode(p, c);
        if (cn->first_child == SESSION_NONE) continue;
        if (c != best && cn->total_ns * 5 < pn->total_ns) continue;
        uint64_t h = ct_mix(parent_hash, key_hash(&ct_tfunc(p, cn->func)->key));
        if (*budget == 0) return;
        (*budget)--;
        open_add(s, h);
        hot_open(s, p, c, h, depth + 1, budget);
    }
}

/* Drops open hashes that name no node of this result (left by earlier
 * results, queries or captures): one walk of the whole tree, so only when the
 * set has grown large. */
typedef struct PruneItem { uint32_t agg; uint64_t hash; } PruneItem;

static void open_prune(CallTreeState *s, const AggProfile *p)
{
    uint8_t *keep = calloc(s->open_n ? s->open_n : 1, 1);
    uint32_t cap = 1024, sp = 0;
    PruneItem *st = malloc(cap * sizeof *st);
    if (!keep || !st) { free(keep); free(st); return; }
    st[sp++] = (PruneItem){ 0, 0 };
    while (sp) {
        PruneItem it = st[--sp];
        for (uint32_t c = tnode(p, it.agg)->first_child; c != SESSION_NONE; c = tnode(p, c)->next_sibling) {
            uint64_t h = ct_mix(it.hash, key_hash(&ct_tfunc(p, tnode(p, c)->func)->key));
            uint32_t i = open_find(s, h);
            if (i < s->open_n && s->open[i] == h) keep[i] = 1;
            if (tnode(p, c)->first_child == SESSION_NONE) continue;
            if (sp == cap) {
                PruneItem *t = realloc(st, (cap *= 2) * sizeof *t);
                if (!t) { free(keep); free(st); return; }
                st = t;
            }
            st[sp++] = (PruneItem){ c, h };
        }
    }
    uint32_t w = 0;
    for (uint32_t i = 0; i < s->open_n; i++)
        if (keep[i]) s->open[w++] = s->open[i];
    s->open_n = w;
    free(keep);
    free(st);
}

static void view_reset(CallTreeState *s)
{
    s->open_n = 0;
    s->auto_done = false;
    s->touched = false;
    s->has_cursor = false;
    s->sel_path = 0;
    s->gen_seen = 0;
}

/* -------------------------------------------------------------------- draw */

static void ct_cell_time(cui_ctx *ui, uint64_t ns, uint64_t whole)
{
    char t[32], b[64];
    view_format_ns(ns, t, sizeof t);
    if (whole) snprintf(b, sizeof b, "%s  %.1f%%", t, 100.0 * (double)ns / (double)whole);
    else snprintf(b, sizeof b, "%s", t);
    cui_data_grid_cell_text(ui, b);
}

void view_call_tree_draw(ViewCtx *vc)
{
    cui_ctx *ui = vc->ui;
    CallTreeState *s = &g_ct;
    const AggProfile *p = vc->stale ? NULL : vc->profile;
    uint32_t tree_n = p ? seg_count(&p->tree) : 0;

    if (vc->stale || s->reset_serial != vc->reset_serial) { /* a clear or new capture, even if this tab was hidden */
        view_reset(s);
        s->reset_serial = vc->reset_serial;
    }

    if (!p) {
        view_placeholder(vc, "Call tree", "Waiting for samples.");
        return;
    }
    if (tree_n < 2) {
        view_placeholder(vc, "Call tree", "No samples in this range.");
        return;
    }
    uint64_t whole = tnode(p, 0)->total_ns;
    /* Opening by itself: once the first samples arrive, and again when the symbol
     * generation of the result changes (a provisional function key has another
     * identity once it is resolved, so its path hash changes), until the user
     * has opened or closed something. Nodes the user opened or selected under
     * provisional keys do not survive a regroup. */
    if (!s->touched && (!s->auto_done || p->h.symbols_generation != s->gen_seen)) {
        s->open_n = 0;
        s->hot_req = true;
    }
    s->auto_done = true;
    s->gen_seen = p->h.symbols_generation;
    if (s->open_n > (s->prune_at > 4096 ? s->prune_at : 4096)) {
        open_prune(s, p);
        s->prune_at = s->open_n * 2;
    }

    cui_row(ui, .gap = 8, .pad = 6, .align = CUI_ALIGN_CENTER) {
        if (cui_button(ui, "Expand hot path", .variant = CUI_BUTTON_OUTLINE, .size = CUI_SIZE_SM)) s->hot_req = true;
        if (cui_button(ui, "Collapse all", .variant = CUI_BUTTON_OUTLINE, .size = CUI_SIZE_SM)) { s->open_n = 0; s->touched = true; }
        char total[32], line[96];
        view_format_ns(whole, total, sizeof total);
        snprintf(line, sizeof line, "%s over %u samples", total, (unsigned)tnode(p, 0)->total_samples);
        cui_muted(ui, line);
    }
    if (s->hot_req) {
        s->hot_req = false;
        uint32_t budget = 5000;
        hot_open(s, p, 0, 0, 0, &budget);
    }

    s->vc = vc;
    s->n = 0;
    s->tmp_n = 0;
    int root = build_level(s, p, 0, -1, 0);
    if (root < 0 || s->n == 0) return;

    /* Highlight: the node picked here, or every use of a function picked elsewhere. */
    ViewState *vs = vc->state;
    bool own = s->sel_gen == vs->selection_gen;
    if (vs->has_selected)
        for (uint32_t i = 0; i < s->n; i++) {
            const AggFuncKey *k = &ct_tfunc(p, tnode(p, s->agg[i])->func)->key;
            if (own ? s->hash[i] == s->sel_path : memcmp(k, &vs->selected, sizeof *k) == 0)
                s->nodes[i].flags |= CUI_TREE_SELECTED;
        }

    s->cursor = -1;
    if (s->has_cursor)
        for (uint32_t i = 0; i < s->n; i++)
            if (s->hash[i] == s->cursor_path) { s->cursor = (int)i; break; }

    static const cui_grid_column cols[] = {
        { "Function", 360, CUI_TEXT_LEFT,  true, false, 0, false },
        { "Total",    150, CUI_TEXT_RIGHT, true, false, 0, true },
        { "Self",     150, CUI_TEXT_RIGHT, true, false, 0, true },
        { "Samples",   90, CUI_TEXT_RIGHT, true, false, 1, true },
        { "Module",   160, CUI_TEXT_LEFT,  true, false, 2, false },
    };
    cui_tree_table_begin(ui, "calltree", cols, 5, s->nodes, (int)s->n, .root = root, .sort = &s->sort,
                         .cursor = &s->cursor, .guides = true, .row_height = 26);
    int n;
    while ((n = cui_tree_table_row(ui)) >= 0) {
        const AggTreeNode *tn = tnode(p, s->agg[n]);
        const AggFuncKey *key = &ct_tfunc(p, tn->func)->key;
        char name[200], mod[96];
        view_func_name(vc, key, name, sizeof name);
        view_func_module(vc, key, mod, sizeof mod);
        cui_tree_table_name(ui, name, NULL);
        ct_cell_time(ui, tn->total_ns, whole);
        ct_cell_time(ui, tn->self_ns, whole);
        char cnt[24];
        snprintf(cnt, sizeof cnt, "%u", (unsigned)tn->total_samples);
        cui_data_grid_cell_text(ui, cnt);
        cui_data_grid_cell_text(ui, mod);
    }
    cui_tree_table_events ev = cui_tree_table_end(ui);

    /* Open state: follow the flags the table toggled. */
    for (int k = 0; k < ev.load_count; k++) s->nodes[ev.load[k]].flags &= ~(uint32_t)CUI_TREE_LOADING;
    for (uint32_t i = 0; i < s->n; i++) {
        if (!(s->nodes[i].flags & CUI_TREE_HAS_CHILDREN)) continue;
        bool was = open_has(s, s->hash[i]);
        bool now = (s->nodes[i].flags & CUI_TREE_OPEN) != 0;
        if (was == now) continue;
        if (now) open_add(s, s->hash[i]);
        else open_remove(s, s->hash[i]);
        s->touched = true;
    }
    s->has_cursor = s->cursor >= 0 && s->cursor < (int)s->n;
    if (s->has_cursor) s->cursor_path = s->hash[s->cursor];

    if (ev.selection_changed) {
        int pick = -1;
        if (s->cursor >= 0 && s->cursor < (int)s->n && (s->nodes[s->cursor].flags & CUI_TREE_SELECTED)) pick = s->cursor;
        for (uint32_t i = 0; pick < 0 && i < s->n; i++)
            if (s->nodes[i].flags & CUI_TREE_SELECTED) pick = (int)i;
        if (pick >= 0) {
            const AggFuncKey *k = &ct_tfunc(p, tnode(p, s->agg[pick])->func)->key;
            if (k->flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED)) view_deselect(vs);
            else view_select(vs, k);
            s->sel_path = s->hash[pick];
        } else view_deselect(vs);
        s->sel_gen = vs->selection_gen;
    }
}
