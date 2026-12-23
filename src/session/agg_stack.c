/* Stack mapping shared by the wait table and the flame chart: see agg_stack.h.
 * The logic follows aggregate_tree.c frame for frame: a session
 * node maps to its result tree node once and is cached, except a leaf that is
 * resolved per sample (stub folding, or a spliced link register). */
#include <string.h>

#include "session/agg_stack.h"

#define NODE_KNOWN    0x01u
#define NODE_MOD_HIT  0x02u
#define NODE_NAME_HIT 0x04u
#define CHAIN_MAX     65540u

/* ------------------------------------------------------- tree and functions */

static bool func_eq(const void *ctx, uint32_t idx, const void *key)
{
    const SegArray *fns = ctx;
    return memcmp(&((const AggFunction *)seg_at(fns, idx))->key, key, sizeof(AggFuncKey)) == 0;
}

static bool child_eq(const void *ctx, uint32_t idx, const void *key)
{
    const AggTreeNode *n = seg_at((const SegArray *)ctx, idx);
    const uint32_t *k = key;
    return n->parent == k[0] && n->func == k[1];
}

static uint32_t func_get(AggStackMap *m, const AggFuncKey *key)
{
    uint64_t h = hash_bytes(key, sizeof *key);
    uint32_t f = table_find(&m->ftab, h, func_eq, m->functions, key);
    if (f != SESSION_NONE)
        return f;
    AggFunction *fn = seg_push(m->functions, m->a);
    if (!fn)
        return SESSION_NONE;
    fn->key = *key;
    fn->first_caller = fn->first_callee = fn->inverted_node = SESSION_NONE;
    f = m->functions->pending - 1u;
    if (!table_add(m->a, &m->ftab, h, f)) {
        m->functions->pending--; /* never visible; the slot is reused */
        return SESSION_NONE;
    }
    return f;
}

static uint32_t stack_tree_new(AggStackMap *m, uint32_t parent, uint32_t func, uint32_t depth)
{
    AggTreeNode *n = seg_push(m->tree, m->a);
    if (!n)
        return SESSION_NONE;
    AggTreeMeta *mt = seg_push(&m->meta, m->a);
    if (!mt) {
        m->tree->pending--;
        return SESSION_NONE;
    }
    n->func = func; n->parent = parent; n->depth = depth;
    n->first_child = n->next_sibling = SESSION_NONE;
    mt->last_child = SESSION_NONE;
    return m->tree->pending - 1u;
}

static uint32_t stack_child_get(AggStackMap *m, uint32_t parent, uint32_t func)
{
    uint32_t k[2] = { parent, func };
    uint64_t h = agg_pair_hash(parent, func);
    uint32_t n = table_find(&m->ttab, h, child_eq, m->tree, k);
    if (n != SESSION_NONE)
        return n;
    AggTreeNode *par = seg_at(m->tree, parent);
    n = stack_tree_new(m, parent, func, par->depth + 1u);
    if (n == SESSION_NONE)
        return SESSION_NONE;
    if (!table_add(m->a, &m->ttab, h, n)) {
        m->tree->pending--;
        m->meta.pending--;
        return SESSION_NONE;
    }
    AggTreeMeta *pm = seg_at(&m->meta, parent);
    if (pm->last_child == SESSION_NONE)
        par->first_child = n;
    else
        ((AggTreeNode *)seg_at(m->tree, pm->last_child))->next_sibling = n;
    pm->last_child = n;
    return n;
}

bool agg_stackmap_init(AggStackMap *m, Arena *a, const SessionQuery *q,
                       SegArray *functions, SegArray *tree)
{
    memset(m, 0, sizeof *m);
    m->a = a;
    m->q = q;
    m->functions = functions;
    m->tree = tree;
    seg_init(&m->meta, sizeof(AggTreeMeta), 10);
    m->chain = arena_push(a, (size_t)CHAIN_MAX * sizeof *m->chain);
    if (!m->chain || !agg_splice_init(&m->splice, a))
        return false;
    if (stack_tree_new(m, SESSION_NONE, SESSION_NONE, 0) != 0)
        return false;
    return true;
}

void agg_stackmap_publish(AggStackMap *m)
{
    seg_publish(m->functions);
    seg_publish(m->tree);
}

bool agg_stackmap_begin(AggStackMap *m, const Session *s, const SessionSnapshot *upto,
                        const AggResolver *r)
{
    m->s = s;
    m->upto = upto;
    m->r = r;
    m->rflags = (m->q->flags & QUERY_INLINED) ? AGG_RESOLVE_INLINED : 0;
    m->stubs = (m->q->flags & QUERY_FOLD_STUBS) != 0;
    m->hide = (m->q->flags & QUERY_HIDE_SYSTEM) != 0;
    m->collapse = (m->q->flags & QUERY_COLLAPSE_SYSTEM) != 0;
    m->filtered = m->q->module_count || m->q->search_len;

    uint32_t need = upto->nodes;
    if (need <= m->ncap)
        return true;
    uint32_t cap = m->ncap ? m->ncap : 4096u;
    while (cap < need)
        cap *= 2u;
    AggNodeInfo *ni = arena_push(m->a, (size_t)cap * sizeof *ni);
    if (!ni)
        return false;
    if (m->ncap)
        memcpy(ni, m->ninfo, (size_t)m->ncap * sizeof *ni);
    for (uint32_t i = m->ncap; i < cap; i++) {
        ni[i].tree = SESSION_NONE;
        ni[i].bits = 0;
        ni[i].sys = 0;
    }
    m->ninfo = ni;
    m->ncap = cap;
    return true;
}

/* ----------------------------------------------------------- resolution */

/* Keys of a spliced link register (a return address), outermost first. */
static uint32_t lr_keys(const AggStackMap *m, const AggFrameRef *lr, AggFuncKey *out)
{
    memset(out, 0, AGG_KEYS_MAX * sizeof *out);
    uint32_t k = 0;
    if (lr->module)
        k = m->r->frames(m->r->ctx, lr, m->rflags | AGG_RESOLVE_RETURN, out, AGG_KEYS_MAX);
    if (k == 0 || k > AGG_KEYS_MAX) {
        memset(out, 0, sizeof *out);
        out[0].flags = AGG_FUNC_NO_MODULE;
        out[0].start = lr->offset; /* the raw address when there is no module */
        k = 1;
    }
    return k;
}

/* Keys of one session node, outermost first. */
static uint32_t node_keys(const AggStackMap *m, uint32_t snode, uint64_t time_ns, bool stub_ok,
                          AggFuncKey *out)
{
    const SessionNode *n = session_node(m->s, snode);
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
    if (n->module == SESSION_NONE || n->module >= m->upto->modules) {
        out[0].flags = AGG_FUNC_NO_MODULE;
        out[0].start = n->addr;
        return 1;
    }
    const SessionModule *md = session_module(m->s, n->module);
    AggFrameRef ref = { n->addr - md->base, time_ns, md->sym, n->process };
    uint32_t fl = m->rflags;
    if (n->flags & SESSION_NODE_RETURN)
        fl |= AGG_RESOLVE_RETURN;
    if (stub_ok && m->stubs)
        fl |= AGG_RESOLVE_STUBS;
    memset(out, 0, AGG_KEYS_MAX * sizeof *out);
    uint32_t k = m->r->frames(m->r->ctx, &ref, fl, out, AGG_KEYS_MAX);
    if (k == 0 || k > AGG_KEYS_MAX) {
        memset(out, 0, sizeof *out);
        out[0].flags = AGG_FUNC_NO_MODULE;
        out[0].start = n->addr;
        k = 1;
    }
    return k;
}

static bool key_is_system(const AggStackMap *m, const AggFuncKey *k)
{
    return k->module && m->r->is_system &&
           !(k->flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED | AGG_FUNC_NO_MODULE)) &&
           m->r->is_system(m->r->ctx, k->module);
}

/* Whether the tree shows this key; *prev_sys is whether the previous key (the
 * one outside it) was a system frame, and becomes this key's. */
static bool key_shown(const AggStackMap *m, const AggFuncKey *k, bool *prev_sys)
{
    bool sys = (m->hide || m->collapse) && key_is_system(m, k);
    bool shown = !(sys && (m->hide || *prev_sys));
    *prev_sys = sys;
    return shown;
}

static uint32_t key_bits(const AggStackMap *m, const AggFuncKey *k, bool shown)
{
    const SessionQuery *q = m->q;
    uint32_t b = 0;
    if (q->module_count && k->module &&
        agg_in_sorted((const uint32_t *)q->modules, q->module_count, k->module))
        b |= NODE_MOD_HIT;
    if (shown && q->search_len &&
        (!m->r->name_matches ||
         (!(k->flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED | AGG_FUNC_NO_MODULE)) &&
          m->r->name_matches(m->r->ctx, k, q->search, q->search_len))))
        b |= NODE_NAME_HIT;
    return b;
}

/* Filter bits of a sample's stack: 1 pass, 0 filtered out. lr: the spliced
 * link register, or NULL. */
static int stack_passes(AggStackMap *m, uint32_t leaf, uint64_t time_ns, const AggFrameRef *lr)
{
    const SessionQuery *q = m->q;
    const SessionNode *ln = session_node(m->s, leaf);
    bool stub_leaf = (m->stubs || lr) && ln->parent != SESSION_NONE;
    uint32_t start = stub_leaf ? ln->parent : leaf;
    uint32_t cnt = 0, u = start, bits = 0;
    bool sys = false;
    AggFuncKey keys[AGG_KEYS_MAX];
    while (u != SESSION_NONE && !(m->ninfo[u].bits & NODE_KNOWN)) {
        m->chain[cnt++] = u;
        u = session_node(m->s, u)->parent;
    }
    if (u != SESSION_NONE) {
        bits = m->ninfo[u].bits;
        sys = m->ninfo[u].sys != 0;
    }
    while (cnt) {
        uint32_t n = m->chain[--cnt];
        uint32_t k = node_keys(m, n, time_ns, false, keys);
        for (uint32_t i = 0; i < k; i++)
            bits |= key_bits(m, &keys[i], key_shown(m, &keys[i], &sys));
        m->ninfo[n].bits = bits | NODE_KNOWN;
        m->ninfo[n].sys = sys;
    }
    if (stub_leaf) {
        bits = m->ninfo[start].bits;
        if (lr) {
            uint32_t k = lr_keys(m, lr, keys);
            for (uint32_t i = 0; i < k; i++)
                bits |= key_bits(m, &keys[i], key_shown(m, &keys[i], &sys));
        }
        uint32_t k = node_keys(m, leaf, time_ns, true, keys);
        for (uint32_t i = 0; i < k; i++)
            bits |= key_bits(m, &keys[i], key_shown(m, &keys[i], &sys));
    } else {
        bits = m->ninfo[leaf].bits;
    }
    if (q->module_count && !(bits & NODE_MOD_HIT))
        return 0;
    if (q->search_len && !(bits & NODE_NAME_HIT))
        return 0;
    return 1;
}

/* Descend the tree for one frame's keys. SESSION_NONE: no space. */
static uint32_t descend_keys(AggStackMap *m, uint32_t cur, const AggFuncKey *keys, uint32_t k,
                             bool *sys)
{
    for (uint32_t i = 0; i < k; i++) {
        if (!key_shown(m, &keys[i], sys))
            continue;
        uint32_t f = func_get(m, &keys[i]);
        if (f == SESSION_NONE)
            return SESSION_NONE;
        cur = stack_child_get(m, cur, f);
        if (cur == SESSION_NONE)
            return SESSION_NONE;
    }
    return cur;
}

static uint32_t descend(AggStackMap *m, uint32_t cur, uint32_t snode, uint64_t time_ns, bool stub_ok,
                        bool *sys)
{
    AggFuncKey keys[AGG_KEYS_MAX];
    uint32_t k = node_keys(m, snode, time_ns, stub_ok, keys);
    return descend_keys(m, cur, keys, k, sys);
}

static uint32_t leaf_tree_node(AggStackMap *m, uint32_t leaf, uint64_t time_ns, const AggFrameRef *lr)
{
    const SessionNode *ln = session_node(m->s, leaf);
    bool stub_leaf = (m->stubs || lr) && ln->parent != SESSION_NONE;
    uint32_t start = stub_leaf ? ln->parent : leaf;
    uint32_t cnt = 0, u = start;
    bool sys = false;
    while (u != SESSION_NONE && m->ninfo[u].tree == SESSION_NONE) {
        m->chain[cnt++] = u;
        u = session_node(m->s, u)->parent;
    }
    uint32_t cur = u != SESSION_NONE ? m->ninfo[u].tree : 0;
    if (u != SESSION_NONE)
        sys = m->ninfo[u].sys != 0;
    while (cnt) {
        uint32_t n = m->chain[--cnt];
        cur = descend(m, cur, n, time_ns, false, &sys);
        if (cur == SESSION_NONE)
            return SESSION_NONE;
        m->ninfo[n].tree = cur;
        m->ninfo[n].sys = sys;
    }
    if (stub_leaf) {
        if (lr) {
            AggFuncKey keys[AGG_KEYS_MAX];
            cur = descend_keys(m, cur, keys, lr_keys(m, lr, keys), &sys);
            if (cur == SESSION_NONE)
                return SESSION_NONE;
        }
        return descend(m, cur, leaf, time_ns, true, &sys);
    }
    return cur;
}

bool agg_stackmap_thread_ok(const AggStackMap *m, uint32_t thread)
{
    const SessionQuery *q = m->q;
    if (thread >= m->upto->threads)
        return false;
    if (q->thread_count && !agg_in_sorted(q->threads, q->thread_count, thread))
        return false;
    if (q->process_count &&
        !agg_in_sorted(q->processes, q->process_count, session_thread(m->s, thread)->process))
        return false;
    return true;
}

int agg_stackmap_map(AggStackMap *m, uint32_t leaf, uint64_t lr, uint64_t time_ns, uint32_t *node)
{
    if (leaf >= m->upto->nodes)
        return 0;
    AggFrameRef lref;
    const AggFrameRef *spliced =
        agg_splice(&m->splice, m->s, m->upto, m->r, leaf, lr, time_ns, &lref) ? &lref : NULL;
    if (m->filtered && !stack_passes(m, leaf, time_ns, spliced))
        return 0;
    uint32_t t = leaf_tree_node(m, leaf, time_ns, spliced);
    if (t == SESSION_NONE)
        return -1;
    *node = t;
    return 1;
}

/* ---------------------------------------------------------------- weights */

uint64_t agg_rate_period(AggRate *r, const Session *s, const SessionSnapshot *upto, uint64_t time_ns)
{
    while (r->mark_cur < upto->marks) {
        const SessionMark *mk = seg_at(&s->marks, r->mark_cur);
        if (mk->time_ns > time_ns)
            break;
        if (mk->kind != SESSION_MARK_STOPPED)
            r->rate_hz = mk->value;
        r->mark_cur++;
    }
    uint32_t hz = r->rate_hz ? r->rate_hz : atomic_load_acquire_u32(&s->rate_hz);
    return hz ? 1000000000ull / hz : 0;
}

/* ------------------------------------------------------------------ waits */

bool agg_wait_clip(const SessionWaitSample *w, const SessionQuery *q, uint64_t *b, uint64_t *e)
{
    if (w->flags & SAMPLE_WAIT_UNKNOWN)
        return false;
    uint64_t bb = w->time_ns - w->wait_ns, ee = w->time_ns;
    if (bb < q->start_ns) bb = q->start_ns;
    if (ee > q->end_ns) ee = q->end_ns;
    if (ee <= bb)
        return false;
    *b = bb;
    *e = ee;
    return true;
}

static bool wait_in_query(const SessionWaitSample *w, const SessionQuery *q, uint64_t *weight)
{
    if (w->flags & SAMPLE_WAIT_UNKNOWN) {
        *weight = 0;
        return w->time_ns >= q->start_ns && w->time_ns < q->end_ns;
    }
    uint64_t b, e;
    if (!agg_wait_clip(w, q, &b, &e))
        return false;
    *weight = e - b;
    return true;
}

AggStatus agg_wait_scan(const Session *s, const SessionQuery *q, const SessionSnapshot *upto,
                        uint32_t *next, const AggCancel *cancel, AggWaitFn fn, void *ctx)
{
    uint32_t i = *next, n = upto->wait_samples;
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
        if (i % SESSION_WAIT_BLOCK == 0 && i / SESSION_WAIT_BLOCK < upto->wait_blocks &&
            i + SESSION_WAIT_BLOCK <= n) {
            const SessionWaitBlock *b = seg_at(&s->wait_blocks, i / SESSION_WAIT_BLOCK);
            if (b->min_begin_ns >= q->end_ns &&
                session_wait_sample(s, i + SESSION_WAIT_BLOCK - 1u)->time_ns < upto->time_ns) {
                /* the whole block begins after the range; a block that ends
                 * at or after upto's time is not skipped */
                i += SESSION_WAIT_BLOCK - 1u;
                continue;
            }
        }
        const SessionWaitSample *w = session_wait_sample(s, i);
        if (w->time_ns >= upto->time_ns)
            break;
        uint64_t weight;
        if (!wait_in_query(w, q, &weight))
            continue;
        if (fn(ctx, w, weight) < 0) {
            st = AGG_NO_SPACE;
            break;
        }
    }
    *next = i;
    return st;
}
