/* AggProfile: the top-down call tree, the function table with
 * caller/callee edges and the bottom-up tree, for on-CPU or waiting samples.
 *
 * Fold: samples go to a leaf of the top-down tree (self time and count);
 * after the fold's samples, every leaf whose self changed pushes its delta up
 * its chain once: tree totals, function totals (a function counts once per
 * chain, so recursion is not double counted), edges (once per caller/callee
 * pair) and the inverted tree. Changed leaves are kept in a dirty list, so an
 * incremental fold costs the new samples and their chains, not the size
 * of the tree. A fold that returns AGG_CANCELLED or AGG_NO_SPACE keeps the
 * leaves it has not pushed yet in the list; until a later fold pushes them,
 * the tree's self and total disagree (drop such a result).
 *
 * Session nodes (deduplicated stacks) map to their result tree node, so a
 * frame is resolved once per distinct stack node, not once per sample. With
 * QUERY_FOLD_STUBS the leaf is resolved per sample (the answer depends on the
 * sample's time) and not cached. So is a leaf whose caller is spliced in from
 * the link register (agg_splice, docs/research/leaf-unwind.md): the stack is then [parent
 * chain..., lr, leaf], and lr counts for the module filter and the name search
 * like any frame.
 *
 * System libraries: with QUERY_HIDE_SYSTEM a frame whose key is in a
 * system module (AggResolver.is_system) gets no tree level, so its self time
 * goes to the nearest shown caller (the process level at worst) and totals are
 * unchanged. With QUERY_COLLAPSE_SYSTEM only the outermost system frame of each
 * run of system frames gets a level. A node's tree level depends only on its
 * ancestors, so the per-node cache stays valid; AtreeNodeInfo.sys remembers whether
 * the node's last frame was a system one, for the run test of its children.
 * The module filter and the name search are applied to whole samples; the
 * module filter looks at every frame of the real stack, the name search only
 * at frames the tree shows. */
#include <stdlib.h>
#include <string.h>

#include "session/agg_table.h"
#include "session/session.h"

#define KEYS_MAX      16u
#define NODE_KNOWN    0x01u  /* AtreeNodeInfo.bits: filter bits computed */
#define NODE_MOD_HIT  0x02u  /* a frame at or outside this node is in the module filter */
#define NODE_NAME_HIT 0x04u  /* ... matches the name search */
#define CHAIN_MAX     65540u

/* ------------------------------------------------------------- the index */

typedef struct {
    uint64_t done_ns;      /* part of this node's self already pushed up the chain */
    uint32_t done_samples;
    uint32_t last_child;
} TreeMeta;

typedef struct {
    SegArray *tree;
    SegArray  meta;        /* TreeMeta, parallel to the tree */
    Table     tab;         /* (parent, func) -> node */
} TreeSet;

typedef struct {
    uint32_t tree;         /* result tree node of this session node, SESSION_NONE */
    uint32_t bits;
    uint32_t sys;          /* the node's last frame is a system frame (hide/collapse) */
} AtreeNodeInfo;

typedef struct {
    TreeSet   td, inv;
    Table     ftab;        /* AggFuncKey -> function */
    Table     etab;        /* (caller, callee) -> edge */
    AtreeNodeInfo *ninfo;       /* per session node */
    uint32_t  ncap;
    uint32_t  stamp;       /* once-per-chain marks in AggFunction/AggEdge.reserved;
                              on wrap every mark is cleared (push_delta) */
    uint32_t *dirty;       /* top-down leaves whose self changed since their last push */
    uint32_t  ndirty, dcap;
    uint32_t  mark_cur;    /* next unread mark */
    uint32_t  rate_hz;
    uint32_t  started;
    uint32_t *chain;       /* scratch: CHAIN_MAX session nodes */
    AggSplice splice;      /* leaf-caller splice */
} Index;

typedef struct {
    const Session       *s;
    const SessionSnapshot *upto;
    const AggResolver   *r;
    AggProfile          *p;
    Index               *x;
    uint32_t             rflags;   /* AggResolveFlags common to every frame */
    bool                 stubs;
    bool                 hide;     /* QUERY_HIDE_SYSTEM */
    bool                 collapse; /* QUERY_COLLAPSE_SYSTEM */
    bool                 filtered; /* module filter or search */
} Ctx;

static bool atree_func_eq(const void *ctx, uint32_t idx, const void *key)
{
    const AggProfile *p = ctx;
    return memcmp(&((const AggFunction *)seg_at(&p->functions, idx))->key, key, sizeof(AggFuncKey)) == 0;
}

static bool edge_eq(const void *ctx, uint32_t idx, const void *key)
{
    const AggProfile *p = ctx;
    const AggEdge *e = seg_at(&p->edges, idx);
    const uint32_t *k = key;
    return e->caller == k[0] && e->callee == k[1];
}

static bool atree_child_eq(const void *ctx, uint32_t idx, const void *key)
{
    const SegArray *tree = ctx;
    const AggTreeNode *n = seg_at(tree, idx);
    const uint32_t *k = key;
    return n->parent == k[0] && n->func == k[1];
}

static uint64_t pair_hash(uint32_t a, uint32_t b)
{
    return mix64(((uint64_t)a << 32) | b);
}

static uint32_t atree_func_get(Ctx *c, const AggFuncKey *key)
{
    AggProfile *p = c->p;
    uint64_t h = hash_bytes(key, sizeof *key);
    uint32_t f = table_find(&c->x->ftab, h, atree_func_eq, p, key);
    if (f != SESSION_NONE)
        return f;
    AggFunction *fn = seg_push(&p->functions, &p->h.arena);
    if (!fn)
        return SESSION_NONE;
    fn->key = *key;
    fn->first_caller = fn->first_callee = fn->inverted_node = SESSION_NONE;
    f = p->functions.pending - 1u;
    if (!table_add(&p->h.arena, &c->x->ftab, h, f)) {
        p->functions.pending--; /* never visible; the slot is reused */
        return SESSION_NONE;
    }
    return f;
}

static uint32_t tree_new(Arena *a, TreeSet *t, uint32_t parent, uint32_t func, uint32_t depth)
{
    AggTreeNode *n = seg_push(t->tree, a);
    if (!n)
        return SESSION_NONE;
    TreeMeta *m = seg_push(&t->meta, a);
    if (!m) {
        t->tree->pending--;
        return SESSION_NONE;
    }
    n->func = func; n->parent = parent; n->depth = depth;
    n->first_child = n->next_sibling = SESSION_NONE;
    m->last_child = SESSION_NONE;
    return t->tree->pending - 1u;
}

static uint32_t child_get(Ctx *c, TreeSet *t, uint32_t parent, uint32_t func)
{
    Arena *a = &c->p->h.arena;
    uint32_t k[2] = { parent, func };
    uint64_t h = pair_hash(parent, func);
    uint32_t n = table_find(&t->tab, h, atree_child_eq, t->tree, k);
    if (n != SESSION_NONE)
        return n;
    AggTreeNode *par = seg_at(t->tree, parent);
    n = tree_new(a, t, parent, func, par->depth + 1u);
    if (n == SESSION_NONE)
        return SESSION_NONE;
    if (!table_add(a, &t->tab, h, n)) {
        t->tree->pending--;
        t->meta.pending--;
        return SESSION_NONE;
    }
    TreeMeta *pm = seg_at(&t->meta, parent);
    if (pm->last_child == SESSION_NONE)
        par->first_child = n;
    else
        ((AggTreeNode *)seg_at(t->tree, pm->last_child))->next_sibling = n;
    pm->last_child = n;
    return n;
}

/* ----------------------------------------------------------- resolution */

/* Keys of a spliced link register (a return address), outermost first. */
static uint32_t atree_lr_keys(Ctx *c, const AggFrameRef *lr, AggFuncKey *out)
{
    memset(out, 0, KEYS_MAX * sizeof *out);
    uint32_t k = 0;
    if (lr->module)
        k = c->r->frames(c->r->ctx, lr, c->rflags | AGG_RESOLVE_RETURN, out, KEYS_MAX);
    if (k == 0 || k > KEYS_MAX) {
        memset(out, 0, sizeof *out);
        out[0].flags = AGG_FUNC_NO_MODULE;
        out[0].start = lr->offset; /* the raw address when there is no module */
        k = 1;
    }
    return k;
}

/* Keys of one session node, outermost first. */
static uint32_t atree_node_keys(Ctx *c, uint32_t snode, uint64_t time_ns, bool stub_ok, AggFuncKey *out)
{
    const SessionNode *n = session_node(c->s, snode);
    memset(out, 0, sizeof *out);
    if (n->flags & SESSION_NODE_ROOT) {
        out[0].flags = AGG_FUNC_PROCESS;
        out[0].start = n->process;
        return 1;
    }
    if (n->flags & SESSION_NODE_TRUNCATED) {
        out[0].flags = AGG_FUNC_TRUNCATED;
        return 1;
    }
    if (n->module == SESSION_NONE || n->module >= c->upto->modules) {
        out[0].flags = AGG_FUNC_NO_MODULE;
        out[0].start = n->addr;
        return 1;
    }
    const SessionModule *m = session_module(c->s, n->module);
    AggFrameRef ref = { n->addr - m->base, time_ns, m->sym, n->process };
    uint32_t fl = c->rflags;
    if (n->flags & SESSION_NODE_RETURN)
        fl |= AGG_RESOLVE_RETURN;
    if (stub_ok && c->stubs)
        fl |= AGG_RESOLVE_STUBS;
    memset(out, 0, KEYS_MAX * sizeof *out);
    uint32_t k = c->r->frames(c->r->ctx, &ref, fl, out, KEYS_MAX);
    if (k == 0 || k > KEYS_MAX) {
        memset(out, 0, sizeof *out);
        out[0].flags = AGG_FUNC_NO_MODULE;
        out[0].start = n->addr;
        k = 1;
    }
    return k;
}

static bool in_sorted(const uint32_t *v, uint32_t n, uint32_t x)
{
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (v[mid] < x) lo = mid + 1u; else hi = mid;
    }
    return lo < n && v[lo] == x;
}

static bool atree_key_is_system(const Ctx *c, const AggFuncKey *k)
{
    return k->module && c->r->is_system &&
           !(k->flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED | AGG_FUNC_NO_MODULE)) &&
           c->r->is_system(c->r->ctx, k->module);
}

/* Whether the tree shows this key; *prev_sys is whether the previous key (the
 * one outside it) was a system frame, and becomes this key's. */
static bool atree_key_shown(const Ctx *c, const AggFuncKey *k, bool *prev_sys)
{
    bool sys = (c->hide || c->collapse) && atree_key_is_system(c, k);
    bool shown = !(sys && (c->hide || *prev_sys));
    *prev_sys = sys;
    return shown;
}

static uint32_t atree_key_bits(Ctx *c, const AggFuncKey *k, bool shown)
{
    const SessionQuery *q = &c->p->h.query;
    uint32_t b = 0;
    if (q->module_count && k->module &&
        in_sorted((const uint32_t *)q->modules, q->module_count, k->module))
        b |= NODE_MOD_HIT;
    if (shown && q->search_len &&
        (!c->r->name_matches || /* no name source: everything matches (AggResolver) */
         (!(k->flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED | AGG_FUNC_NO_MODULE)) &&
          c->r->name_matches(c->r->ctx, k, q->search, q->search_len))))
        b |= NODE_NAME_HIT;
    return b;
}

static bool atree_ensure_ninfo(Ctx *c)
{
    Index *x = c->x;
    uint32_t need = c->upto->nodes;
    if (need <= x->ncap)
        return true;
    uint32_t cap = x->ncap ? x->ncap : 4096u;
    while (cap < need)
        cap *= 2u;
    AtreeNodeInfo *ni = arena_push(&c->p->h.arena, (size_t)cap * sizeof *ni);
    if (!ni)
        return false;
    if (x->ncap)
        memcpy(ni, x->ninfo, (size_t)x->ncap * sizeof *ni);
    for (uint32_t i = x->ncap; i < cap; i++) {
        ni[i].tree = SESSION_NONE;
        ni[i].bits = 0;
        ni[i].sys = 0;
    }
    x->ninfo = ni;
    x->ncap = cap;
    return true;
}

/* Filter bits of a sample's stack: 1 pass, 0 filtered out, -1 no space. lr:
 * the spliced link register, or NULL. */
static int atree_stack_passes(Ctx *c, uint32_t leaf, uint64_t time_ns, const AggFrameRef *lr)
{
    const SessionQuery *q = &c->p->h.query;
    Index *x = c->x;
    const SessionNode *ln = session_node(c->s, leaf);
    bool stub_leaf = (c->stubs || lr) && ln->parent != SESSION_NONE;
    uint32_t start = stub_leaf ? ln->parent : leaf;
    uint32_t cnt = 0, u = start, bits = 0;
    bool sys = false;
    AggFuncKey keys[KEYS_MAX];
    while (u != SESSION_NONE && !(x->ninfo[u].bits & NODE_KNOWN)) {
        x->chain[cnt++] = u;
        u = session_node(c->s, u)->parent;
    }
    if (u != SESSION_NONE) {
        bits = x->ninfo[u].bits;
        sys = x->ninfo[u].sys != 0;
    }
    while (cnt) {
        uint32_t n = x->chain[--cnt];
        uint32_t k = atree_node_keys(c, n, time_ns, false, keys);
        for (uint32_t i = 0; i < k; i++)
            bits |= atree_key_bits(c, &keys[i], atree_key_shown(c, &keys[i], &sys));
        x->ninfo[n].bits = bits | NODE_KNOWN;
        x->ninfo[n].sys = sys;
    }
    if (stub_leaf) {
        bits = x->ninfo[start].bits;
        if (lr) {
            uint32_t k = atree_lr_keys(c, lr, keys);
            for (uint32_t i = 0; i < k; i++)
                bits |= atree_key_bits(c, &keys[i], atree_key_shown(c, &keys[i], &sys));
        }
        uint32_t k = atree_node_keys(c, leaf, time_ns, true, keys);
        for (uint32_t i = 0; i < k; i++)
            bits |= atree_key_bits(c, &keys[i], atree_key_shown(c, &keys[i], &sys));
    } else {
        bits = x->ninfo[leaf].bits;
    }
    if (q->module_count && !(bits & NODE_MOD_HIT))
        return 0;
    if (q->search_len && !(bits & NODE_NAME_HIT))
        return 0;
    return 1;
}

/* Descend the tree for one frame's keys. SESSION_NONE: no space. */
static uint32_t atree_descend_keys(Ctx *c, uint32_t cur, const AggFuncKey *keys, uint32_t k, bool *sys)
{
    for (uint32_t i = 0; i < k; i++) {
        if (!atree_key_shown(c, &keys[i], sys))
            continue;
        uint32_t f = atree_func_get(c, &keys[i]);
        if (f == SESSION_NONE)
            return SESSION_NONE;
        cur = child_get(c, &c->x->td, cur, f);
        if (cur == SESSION_NONE)
            return SESSION_NONE;
    }
    return cur;
}

/* Descend the tree for one session node's keys. SESSION_NONE: no space. */
static uint32_t atree_descend(Ctx *c, uint32_t cur, uint32_t snode, uint64_t time_ns, bool stub_ok,
                        bool *sys)
{
    AggFuncKey keys[KEYS_MAX];
    uint32_t k = atree_node_keys(c, snode, time_ns, stub_ok, keys);
    return atree_descend_keys(c, cur, keys, k, sys);
}

/* The top-down tree node a sample's leaf maps to, with lr (or NULL) spliced
 * between the leaf and its parent. SESSION_NONE: no space. */
static uint32_t atree_leaf_tree_node(Ctx *c, uint32_t leaf, uint64_t time_ns, const AggFrameRef *lr)
{
    Index *x = c->x;
    const SessionNode *ln = session_node(c->s, leaf);
    bool stub_leaf = (c->stubs || lr) && ln->parent != SESSION_NONE;
    uint32_t start = stub_leaf ? ln->parent : leaf;
    uint32_t cnt = 0, u = start;
    bool sys = false;
    while (u != SESSION_NONE && x->ninfo[u].tree == SESSION_NONE) {
        x->chain[cnt++] = u;
        u = session_node(c->s, u)->parent;
    }
    uint32_t cur = u != SESSION_NONE ? x->ninfo[u].tree : 0;
    if (u != SESSION_NONE)
        sys = x->ninfo[u].sys != 0;
    while (cnt) {
        uint32_t n = x->chain[--cnt];
        cur = atree_descend(c, cur, n, time_ns, false, &sys);
        if (cur == SESSION_NONE)
            return SESSION_NONE;
        x->ninfo[n].tree = cur;
        x->ninfo[n].sys = sys;
    }
    if (stub_leaf) {
        if (lr) {
            AggFuncKey keys[KEYS_MAX];
            cur = atree_descend_keys(c, cur, keys, atree_lr_keys(c, lr, keys), &sys);
            if (cur == SESSION_NONE)
                return SESSION_NONE;
        }
        return atree_descend(c, cur, leaf, time_ns, true, &sys);
    }
    return cur;
}

/* ---------------------------------------------------------------- weights */

static uint64_t cpu_weight(Ctx *c, uint64_t time_ns)
{
    Index *x = c->x;
    const Session *s = c->s;
    while (x->mark_cur < c->upto->marks) {
        const SessionMark *m = seg_at(&s->marks, x->mark_cur);
        if (m->time_ns > time_ns)
            break;
        if (m->kind != SESSION_MARK_STOPPED)
            x->rate_hz = m->value;
        x->mark_cur++;
    }
    uint32_t hz = x->rate_hz ? x->rate_hz : atomic_load_acquire_u32(&s->rate_hz);
    return hz ? 1000000000ull / hz : 0;
}

static bool thread_passes(Ctx *c, uint32_t thread)
{
    const SessionQuery *q = &c->p->h.query;
    if (q->thread_count && !in_sorted(q->threads, q->thread_count, thread))
        return false;
    if (q->process_count &&
        !in_sorted(q->processes, q->process_count, session_thread(c->s, thread)->process))
        return false;
    return true;
}

static bool mark_dirty(Ctx *c, uint32_t t)
{
    Index *x = c->x;
    if (x->ndirty == x->dcap) { /* the old array is abandoned in the arena, sizes double */
        uint32_t cap = x->dcap ? x->dcap * 2u : 1024u;
        uint32_t *d = arena_push(&c->p->h.arena, (size_t)cap * sizeof *d);
        if (!d)
            return false;
        if (x->ndirty)
            memcpy(d, x->dirty, (size_t)x->ndirty * sizeof *d);
        x->dirty = d;
        x->dcap = cap;
    }
    x->dirty[x->ndirty++] = t;
    return true;
}

/* One sample into the tree. 1 added, 0 filtered, -1 no space. */
static int atree_add_sample(Ctx *c, uint32_t thread, uint32_t leaf, uint64_t lr, uint64_t time_ns, uint64_t w)
{
    if (!thread_passes(c, thread))
        return 0;
    if (leaf >= c->upto->nodes)
        return 0;
    AggFrameRef lref;
    const AggFrameRef *spliced =
        agg_splice(&c->x->splice, c->s, c->upto, c->r, leaf, lr, time_ns, &lref) ? &lref : NULL;
    if (c->filtered) {
        int ok = atree_stack_passes(c, leaf, time_ns, spliced);
        if (ok <= 0)
            return ok;
    }
    uint32_t t = atree_leaf_tree_node(c, leaf, time_ns, spliced);
    if (t == SESSION_NONE)
        return -1;
    AggTreeNode *n = seg_at(&c->p->tree, t);
    const TreeMeta *m = seg_at(&c->x->td.meta, t);
    if (n->self_samples == m->done_samples && !mark_dirty(c, t))
        return -1;
    n->self_ns += w;
    n->self_samples++;
    return 1;
}

/* ------------------------------------------------------ pushing a delta up */

static AggEdge *edge_get(Ctx *c, uint32_t caller, uint32_t callee)
{
    AggProfile *p = c->p;
    uint32_t k[2] = { caller, callee };
    uint64_t h = pair_hash(caller, callee);
    uint32_t e = table_find(&c->x->etab, h, edge_eq, p, k);
    if (e != SESSION_NONE)
        return seg_at(&p->edges, e);
    AggEdge *ed = seg_push(&p->edges, &p->h.arena);
    if (!ed)
        return NULL;
    ed->caller = caller;
    ed->callee = callee;
    ed->next_same_caller = ed->next_same_callee = SESSION_NONE;
    e = p->edges.pending - 1u;
    if (!table_add(&p->h.arena, &c->x->etab, h, e)) {
        p->edges.pending--;
        return NULL;
    }
    AggFunction *fc = seg_at(&p->functions, caller), *fe = seg_at(&p->functions, callee);
    ed->next_same_caller = fc->first_callee;
    fc->first_callee = e;
    ed->next_same_callee = fe->first_caller;
    fe->first_caller = e;
    return ed;
}

static bool push_delta(Ctx *c, uint32_t t, uint64_t dns, uint32_t dsamples)
{
    AggProfile *p = c->p;
    Index *x = c->x;
    if (++x->stamp == 0) { /* wrapped: forget every mark so no old one matches */
        for (uint32_t i = 0; i < p->functions.pending; i++)
            ((AggFunction *)seg_at(&p->functions, i))->reserved = 0;
        for (uint32_t i = 0; i < p->edges.pending; i++)
            ((AggEdge *)seg_at(&p->edges, i))->reserved = 0;
        x->stamp = 1;
    }
    uint32_t stamp = x->stamp;
    uint32_t prev = SESSION_NONE;
    for (uint32_t u = t; u != 0; ) {
        AggTreeNode *n = seg_at(&p->tree, u);
        n->total_ns += dns;
        n->total_samples += dsamples;
        AggFunction *f = seg_at(&p->functions, n->func);
        if (f->reserved != stamp) {
            f->reserved = stamp;
            f->total_ns += dns;
            f->total_samples += dsamples;
        }
        if (u == t) {
            f->self_ns += dns;
            f->self_samples += dsamples;
        }
        if (prev != SESSION_NONE) {
            AggEdge *e = edge_get(c, n->func, prev);
            if (!e)
                return false;
            if (e->reserved != stamp) {
                e->reserved = stamp;
                e->ns += dns;
                e->samples += dsamples;
            }
        }
        prev = n->func;
        u = n->parent;
    }
    AggTreeNode *root = seg_at(&p->tree, 0);
    root->total_ns += dns;
    root->total_samples += dsamples;

    /* bottom-up: the leaf function, then its callers */
    uint32_t cur = 0;
    for (uint32_t u = t, first = 1; u != 0; first = 0) {
        AggTreeNode *n = seg_at(&p->tree, u);
        cur = child_get(c, &x->inv, cur, n->func);
        if (cur == SESSION_NONE)
            return false;
        AggTreeNode *in = seg_at(&p->inverted, cur);
        in->total_ns += dns;
        in->total_samples += dsamples;
        if (first) {
            in->self_ns += dns;
            in->self_samples += dsamples;
            ((AggFunction *)seg_at(&p->functions, n->func))->inverted_node = cur;
        }
        u = n->parent;
    }
    AggTreeNode *iroot = seg_at(&p->inverted, 0);
    iroot->total_ns += dns;
    iroot->total_samples += dsamples;
    return true;
}

/* ------------------------------------------------------------- the fold */

static bool wait_overlap(const SessionWaitSample *w, const SessionQuery *q, uint64_t *out)
{
    if (w->flags & SAMPLE_WAIT_UNKNOWN) {
        *out = 0;
        return w->time_ns >= q->start_ns && w->time_ns < q->end_ns;
    }
    uint64_t b = w->time_ns - w->wait_ns, e = w->time_ns;
    if (b < q->start_ns) b = q->start_ns;
    if (e > q->end_ns) e = q->end_ns;
    if (e <= b)
        return false;
    *out = e - b;
    return true;
}

static AggStatus atree_fold_cpu(Ctx *c, const AggCancel *cancel)
{
    const Session *s = c->s;
    const SessionQuery *q = &c->p->h.query;
    uint32_t i = c->p->h.folded.cpu_samples, n = c->upto->cpu_samples;
    if (i < n && session_cpu_sample(s, i)->time_ns < q->start_ns) {
        uint32_t lo = i, hi = n; /* first sample with time >= start_ns */
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2u;
            if (session_cpu_sample(s, mid)->time_ns < q->start_ns) lo = mid + 1u; else hi = mid;
        }
        i = lo;
    }
    AggStatus st = AGG_DONE;
    for (; i < n; i++) {
        if ((i & 1023u) == 0 && agg_cancelled(cancel)) {
            st = AGG_CANCELLED;
            break;
        }
        const SessionCpuSample *sm = session_cpu_sample(s, i);
        if (sm->time_ns >= c->upto->time_ns || sm->time_ns >= q->end_ns)
            break;
        if (atree_add_sample(c, sm->thread, sm->node, sm->lr, sm->time_ns, cpu_weight(c, sm->time_ns)) < 0) {
            st = AGG_NO_SPACE;
            break;
        }
    }
    c->p->h.folded.cpu_samples = i;
    return st;
}

static AggStatus fold_wait(Ctx *c, const AggCancel *cancel)
{
    const Session *s = c->s;
    const SessionQuery *q = &c->p->h.query;
    uint32_t i = c->p->h.folded.wait_samples, n = c->upto->wait_samples;
    if (i < n && session_wait_sample(s, i)->time_ns < q->start_ns) {
        uint32_t lo = i, hi = n; /* end-time order: first wait ending at or after start_ns */
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2u;
            if (session_wait_sample(s, mid)->time_ns < q->start_ns) lo = mid + 1u; else hi = mid;
        }
        i = lo;
    }
    AggStatus st = AGG_DONE;
    for (; i < n; i++) {
        if ((i & 1023u) == 0 && agg_cancelled(cancel)) {
            st = AGG_CANCELLED;
            break;
        }
        if (i % SESSION_WAIT_BLOCK == 0 && i / SESSION_WAIT_BLOCK < c->upto->wait_blocks &&
            i + SESSION_WAIT_BLOCK <= n) {
            const SessionWaitBlock *b = seg_at(&s->wait_blocks, i / SESSION_WAIT_BLOCK);
            if (b->min_begin_ns >= q->end_ns) {
                /* the whole block begins after the range; samples that end
                 * at or after upto's time are not skipped */
                if (session_wait_sample(s, i + SESSION_WAIT_BLOCK - 1u)->time_ns < c->upto->time_ns) {
                    i += SESSION_WAIT_BLOCK - 1u;
                    continue;
                }
            }
        }
        const SessionWaitSample *w = session_wait_sample(s, i);
        if (w->time_ns >= c->upto->time_ns)
            break;
        uint64_t weight;
        if (!wait_overlap(w, q, &weight))
            continue;
        if (atree_add_sample(c, w->thread, w->node, w->lr, w->time_ns, weight) < 0) {
            st = AGG_NO_SPACE;
            break;
        }
    }
    c->p->h.folded.wait_samples = i;
    return st;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

AggStatus agg_profile_fold(AggProfile *p, const Session *s, const SessionSnapshot *upto,
                           const AggResolver *r, const AggCancel *cancel)
{
    Index *x = p->index;
    const SessionQuery *q = &p->h.query;
    Ctx c = { s, upto, r, p, x, 0, false, false, false, false };
    if (!x->started) {
        x->started = 1;
        p->h.symbols_generation = r->generation ? r->generation(r->ctx) : 0;
    }
    if (q->flags & QUERY_INLINED)
        c.rflags |= AGG_RESOLVE_INLINED;
    c.stubs = (q->flags & QUERY_FOLD_STUBS) != 0;
    c.hide = (q->flags & QUERY_HIDE_SYSTEM) != 0;
    c.collapse = (q->flags & QUERY_COLLAPSE_SYSTEM) != 0;
    c.filtered = q->module_count || q->search_len;
    if (!atree_ensure_ninfo(&c))
        return AGG_NO_SPACE;

    AggStatus st = q->mode == QUERY_WAITING ? fold_wait(&c, cancel) : atree_fold_cpu(&c, cancel);
    if (st == AGG_CANCELLED)
        return st;

    /* in tree order, so a full build creates edges and inverted nodes in the
     * same order as before the dirty list */
    if (x->ndirty > 1)
        qsort(x->dirty, x->ndirty, sizeof *x->dirty, cmp_u32);
    uint32_t k = 0;
    for (; st == AGG_DONE && k < x->ndirty; k++) {
        uint32_t t = x->dirty[k];
        const AggTreeNode *n = seg_at(&p->tree, t);
        TreeMeta *m = seg_at(&x->td.meta, t);
        if (!push_delta(&c, t, n->self_ns - m->done_ns, n->self_samples - m->done_samples)) {
            st = AGG_NO_SPACE;
            break;
        }
        m->done_ns = n->self_ns;
        m->done_samples = n->self_samples;
    }
    if (k) { /* keep what was not pushed for the next fold */
        memmove(x->dirty, x->dirty + k, (size_t)(x->ndirty - k) * sizeof *x->dirty);
        x->ndirty -= k;
    }

    seg_publish(&p->functions);
    seg_publish(&p->edges);
    seg_publish(&p->tree);
    seg_publish(&p->inverted);
    uint32_t cpu = p->h.folded.cpu_samples, wait = p->h.folded.wait_samples;
    p->h.folded = *upto;
    p->h.folded.cpu_samples = cpu;
    p->h.folded.wait_samples = wait;
    return st;
}

/* --------------------------------------------------------- create, release */

static void *atree_copy_list(Arena *a, const void *src, size_t bytes)
{
    if (!bytes || !src)
        return NULL;
    void *d = arena_push(a, bytes);
    if (d)
        memcpy(d, src, bytes);
    return d;
}

AggProfile *agg_profile_create(const SessionQuery *q, uint64_t serial)
{
    Arena a;
    if (!arena_init(&a, AGG_ARENA_RESERVE))
        return NULL;
    AggProfile *p = arena_push(&a, sizeof *p);
    Index *x = p ? arena_push(&a, sizeof *x) : NULL;
    if (!x) {
        arena_release(&a);
        return NULL;
    }
    memset(p, 0, sizeof *p);
    memset(x, 0, sizeof *x);
    p->h.arena = a;
    Arena *ar = &p->h.arena;
    p->h.query = *q;
    p->h.serial = serial;
    p->index = x;

    SessionQuery *pq = &p->h.query;
    bool ok = true;
    if (q->thread_count) {
        pq->threads = atree_copy_list(ar, q->threads, (size_t)q->thread_count * sizeof(uint32_t));
        ok = ok && pq->threads;
    }
    if (q->process_count) {
        pq->processes = atree_copy_list(ar, q->processes, (size_t)q->process_count * sizeof(uint32_t));
        ok = ok && pq->processes;
    }
    if (q->module_count) {
        pq->modules = atree_copy_list(ar, q->modules, (size_t)q->module_count * sizeof(SymModule));
        ok = ok && pq->modules;
    }
    if (q->search_len) {
        pq->search = atree_copy_list(ar, q->search, q->search_len);
        ok = ok && pq->search;
    }
    x->chain = arena_push(ar, (size_t)CHAIN_MAX * sizeof *x->chain);
    ok = ok && x->chain && agg_splice_init(&x->splice, ar);

    seg_init(&p->functions, sizeof(AggFunction), 8);
    seg_init(&p->edges, sizeof(AggEdge), 8);
    seg_init(&p->tree, sizeof(AggTreeNode), 10);
    seg_init(&p->inverted, sizeof(AggTreeNode), 10);
    x->td.tree = &p->tree;
    x->inv.tree = &p->inverted;
    seg_init(&x->td.meta, sizeof(TreeMeta), 10);
    seg_init(&x->inv.meta, sizeof(TreeMeta), 10);
    if (ok) { /* the two roots */
        ok = tree_new(ar, &x->td, SESSION_NONE, SESSION_NONE, 0) == 0 &&
             tree_new(ar, &x->inv, SESSION_NONE, SESSION_NONE, 0) == 0;
    }
    if (!ok) {
        Arena tmp = p->h.arena;
        arena_release(&tmp);
        return NULL;
    }
    seg_publish(&p->tree);
    seg_publish(&p->inverted);
    return p;
}

void agg_profile_release(AggProfile *p)
{
    if (!p)
        return;
    Arena a = p->h.arena;
    arena_release(&a);
}
