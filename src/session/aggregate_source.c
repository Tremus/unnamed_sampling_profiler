/* AggSource: per-address hits of one
 * function, for the Source view's per-line counts.
 *
 * A sample counts when the query keeps it (range, mode, thread and process
 * lists, module filter, name search), exactly as for AggProfile: stacks are
 * walked with the same rules (agg_splice, stub folding, inlined frames, hiding
 * or collapsing system frames). The function F is "in" a frame when one of the
 * frame's shown keys equals F (memcmp). Then:
 *   - total: the frame's address gets the sample's weight, once per sample per
 *     address (recursion through one call site counts once); AggSource.total_*
 *     counts the sample once when F is in any frame, so it equals F's
 *     AggFunction totals in the profile of the same query;
 *   - self: when the innermost shown key of the sample is F, the frame holding
 *     it gets the self weight (with system frames hidden, time in a hidden
 *     callee lands on F's call site, as in the profile); AggSource.self_* is
 *     F's AggFunction self.
 *
 * Addresses. AggAddrHit.offset is from the header of F's module (the image
 * inside a shared-cache region: AggResolver.image_offset) and is always a
 * program-counter-like address: a return address is stored minus 1, so the
 * Source view looks every hit up without SYM_LOOKUP_RETURN_ADDRESS and a
 * return address lands on the line of its call. A folded stub frame whose key
 * is F (QUERY_FOLD_STUBS) is not F's code: it counts in the totals but makes
 * no hit. A key with no address (process, truncated, no module) makes no hit.
 *
 * Caching. Each session node keeps its filter bits, whether F is shown in its
 * frame and at what offset, the nearest node at or outside it that shows F
 * (so a sample visits only the frames holding F), and the node that takes self
 * time; like aggregate_tree.c's, the info depends only on the node's ancestors.
 * A leaf resolved per sample (stub folding, a spliced link register) is not
 * cached. Hits are made lazily, when a sample that passes the filters credits
 * them, in a fixed order (inner per-sample frames, then outward), so an
 * incremental fold makes the same hits in the same order as a full build. */
#include <string.h>

#include "session/agg_stack.h"
#include "session/agg_table.h"
#include "session/session.h"

#define NODE_KNOWN    0x01u  /* info computed */
#define NODE_MOD_HIT  0x02u  /* a frame at or outside this node is in the module filter */
#define NODE_NAME_HIT 0x04u  /* ... matches the name search */
#define NODE_SYS      0x08u  /* the node's last frame is a system frame (hide/collapse) */
#define NODE_MATCH    0x10u  /* F is a shown key of this node's frame */
#define NODE_ADDR     0x20u  /* ... and the frame's address is F's code: off is valid */
#define CHAIN_MAX     65540u
#define EXTRA_MAX     2u     /* per-sample frames: a spliced lr and the leaf */

typedef struct {
    uint64_t off;    /* NODE_ADDR: the hit offset (pc-like, from F's module header) */
    uint32_t bits;
    uint32_t hit;    /* NODE_ADDR: the AggAddrHit, made lazily; SESSION_NONE until */
    uint32_t up;     /* nearest node at or outside this one with NODE_MATCH, SESSION_NONE */
    uint32_t selfn;  /* the node whose frame holds the innermost shown key when that key
                        is F, SESSION_NONE when it is another key */
} NodeInfo;

typedef struct {
    NodeInfo *ninfo;       /* per session node */
    uint32_t  ncap;
    Table     htab;        /* offset -> hit */
    SegArray  stamps;      /* uint32_t per hit: once-per-sample marks */
    uint32_t  stamp;
    uint32_t  started;
    uint32_t *chain;       /* scratch: CHAIN_MAX session nodes */
    AggSplice splice;
    AggRate   rate;
} AsrcIndex;

typedef struct {
    const Session         *s;
    const SessionSnapshot *upto;
    const AggResolver     *r;
    AggSource             *src;
    AsrcIndex                 *x;
    uint32_t               rflags;
    bool                   stubs, hide, collapse, filtered;
    bool                   addressable; /* F is a real or inlined function (hits possible) */
} AsrcCtx;

/* One frame resolved per sample. */
typedef struct {
    uint64_t off;
    bool     match, addr;
} Extra;

/* ------------------------------------------------------------------- hits */

static bool hit_eq(const void *ctx, uint32_t idx, const void *key)
{
    const AggSource *src = ctx;
    return ((const AggAddrHit *)seg_at(&src->hits, idx))->offset == *(const uint64_t *)key;
}

static uint32_t hit_get(AsrcCtx *c, uint64_t off)
{
    AggSource *src = c->src;
    Arena *a = &src->h.arena;
    uint64_t h = mix64(off);
    uint32_t i = table_find(&c->x->htab, h, hit_eq, src, &off);
    if (i != SESSION_NONE)
        return i;
    AggAddrHit *hit = seg_push(&src->hits, a);
    if (!hit)
        return SESSION_NONE;
    uint32_t *st = seg_push(&c->x->stamps, a);
    if (!st) {
        src->hits.pending--;
        return SESSION_NONE;
    }
    memset(hit, 0, sizeof *hit);
    hit->offset = off;
    *st = 0;
    i = src->hits.pending - 1u;
    if (!table_add(a, &c->x->htab, h, i)) {
        src->hits.pending--; /* never visible; the slot is reused */
        c->x->stamps.pending--;
        return SESSION_NONE;
    }
    return i;
}

/* ----------------------------------------------------------- resolution */

static bool asrc_key_is_system(const AsrcCtx *c, const AggFuncKey *k)
{
    return k->module && c->r->is_system &&
           !(k->flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED | AGG_FUNC_NO_MODULE)) &&
           c->r->is_system(c->r->ctx, k->module);
}

/* As aggregate_tree.c: whether the tree shows this key; *prev_sys is whether
 * the key outside it was a system frame, and becomes this key's. */
static bool asrc_key_shown(const AsrcCtx *c, const AggFuncKey *k, bool *prev_sys)
{
    bool sys = (c->hide || c->collapse) && asrc_key_is_system(c, k);
    bool shown = !(sys && (c->hide || *prev_sys));
    *prev_sys = sys;
    return shown;
}

static uint32_t asrc_key_bits(const AsrcCtx *c, const AggFuncKey *k, bool shown)
{
    const SessionQuery *q = &c->src->h.query;
    uint32_t b = 0;
    if (q->module_count && k->module &&
        agg_in_sorted((const uint32_t *)q->modules, q->module_count, k->module))
        b |= NODE_MOD_HIT;
    if (shown && q->search_len &&
        (!c->r->name_matches ||
         (!(k->flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED | AGG_FUNC_NO_MODULE)) &&
          c->r->name_matches(c->r->ctx, k, q->search, q->search_len))))
        b |= NODE_NAME_HIT;
    return b;
}

/* Keys of a frame, outermost first; raw is the key's start when nothing is
 * known. ask: call the resolver (a spliced lr with no module is not asked,
 * as in aggregate_tree.c). */
static uint32_t resolve(const AsrcCtx *c, const AggFrameRef *ref, uint32_t fl, AggFuncKey *out, uint64_t raw, bool ask)
{
    memset(out, 0, AGG_KEYS_MAX * sizeof *out);
    uint32_t k = ask ? c->r->frames(c->r->ctx, ref, fl, out, AGG_KEYS_MAX) : 0;
    if (k == 0 || k > AGG_KEYS_MAX) {
        memset(out, 0, sizeof *out);
        out[0].flags = AGG_FUNC_NO_MODULE;
        out[0].start = raw;
        k = 1;
    }
    return k;
}

/* The hit offset of a frame that shows F. */
static uint64_t frame_offset(const AsrcCtx *c, const AggFrameRef *ref, uint32_t fl)
{
    uint64_t off = ref->offset;
    if (c->src->func.module != ref->module && c->r->image_offset)
        off = c->r->image_offset(c->r->ctx, ref, fl & AGG_RESOLVE_RETURN);
    if ((fl & AGG_RESOLVE_RETURN) && off > 0)
        off--;
    return off;
}

/* Scans one frame's keys, outermost first: filter bits, the system run state,
 * whether F is shown, and *last: 1 when the innermost shown key is F, 0 when it
 * is another key, unchanged when no key is shown. */
static bool scan_keys(const AsrcCtx *c, const AggFuncKey *keys, uint32_t k, uint32_t *bits, bool *sys, int *last)
{
    bool match = false;
    for (uint32_t i = 0; i < k; i++) {
        bool shown = asrc_key_shown(c, &keys[i], sys);
        *bits |= asrc_key_bits(c, &keys[i], shown);
        if (!shown)
            continue;
        bool f = memcmp(&keys[i], &c->src->func, sizeof keys[i]) == 0;
        match = match || f;
        *last = f ? 1 : 0;
    }
    return match;
}

/* The frame of one session node; false for a node with no module (its keys
 * are pseudo keys, filled into keys). */
static bool node_frame(const AsrcCtx *c, uint32_t snode, uint64_t time_ns, AggFrameRef *ref, uint32_t *fl,
                       AggFuncKey *keys, uint32_t *k)
{
    const SessionNode *n = session_node(c->s, snode);
    memset(keys, 0, sizeof *keys);
    *k = 1;
    if (n->flags & SESSION_NODE_ROOT) {
        keys[0].flags = AGG_FUNC_PROCESS;
        keys[0].start = n->process;
        return false;
    }
    if (n->flags & SESSION_NODE_TRUNCATED) {
        keys[0].flags = AGG_FUNC_TRUNCATED;
        return false;
    }
    if (n->module == SESSION_NONE || n->module >= c->upto->modules) {
        keys[0].flags = AGG_FUNC_NO_MODULE;
        keys[0].start = n->addr;
        return false;
    }
    const SessionModule *m = session_module(c->s, n->module);
    ref->offset = n->addr - m->base;
    ref->time_ns = time_ns;
    ref->module = m->sym;
    ref->process = n->process;
    *fl = c->rflags | ((n->flags & SESSION_NODE_RETURN) ? AGG_RESOLVE_RETURN : 0u);
    return true;
}

/* Fills the info of base and of every ancestor not yet known. */
static void node_info(AsrcCtx *c, uint32_t base, uint64_t time_ns)
{
    AsrcIndex *x = c->x;
    uint32_t cnt = 0, u = base;
    while (u != SESSION_NONE && !(x->ninfo[u].bits & NODE_KNOWN)) {
        x->chain[cnt++] = u;
        u = session_node(c->s, u)->parent;
    }
    AggFuncKey keys[AGG_KEYS_MAX];
    while (cnt) {
        uint32_t n = x->chain[--cnt];
        uint32_t p = session_node(c->s, n)->parent;
        const NodeInfo *pi = p != SESSION_NONE ? &x->ninfo[p] : NULL;
        uint32_t bits = pi ? pi->bits & (NODE_MOD_HIT | NODE_NAME_HIT) : 0;
        bool sys = pi && (pi->bits & NODE_SYS);
        int last = -1;
        AggFrameRef ref;
        uint32_t fl = 0, k;
        bool real = node_frame(c, n, time_ns, &ref, &fl, keys, &k);
        if (real)
            k = resolve(c, &ref, fl, keys, session_node(c->s, n)->addr, true);
        bool match = scan_keys(c, keys, k, &bits, &sys, &last);
        NodeInfo *ni = &x->ninfo[n];
        ni->bits = bits | NODE_KNOWN | (sys ? NODE_SYS : 0u) | (match ? NODE_MATCH : 0u);
        ni->hit = SESSION_NONE;
        if (match && real && c->addressable) {
            ni->bits |= NODE_ADDR;
            ni->off = frame_offset(c, &ref, fl);
        }
        ni->up = match ? n : pi ? pi->up : SESSION_NONE;
        ni->selfn = last == 1 ? n : last == 0 ? SESSION_NONE : pi ? pi->selfn : SESSION_NONE;
    }
}

static bool ensure_ninfo(AsrcCtx *c)
{
    AsrcIndex *x = c->x;
    uint32_t need = c->upto->nodes;
    if (need <= x->ncap)
        return true;
    uint32_t cap = x->ncap ? x->ncap : 4096u;
    while (cap < need)
        cap *= 2u;
    NodeInfo *ni = arena_push(&c->src->h.arena, (size_t)cap * sizeof *ni);
    if (!ni)
        return false;
    if (x->ncap)
        memcpy(ni, x->ninfo, (size_t)x->ncap * sizeof *ni);
    memset(ni + x->ncap, 0, (size_t)(cap - x->ncap) * sizeof *ni);
    x->ninfo = ni; /* the old array is abandoned in the arena, sizes double */
    x->ncap = cap;
    return true;
}

/* ---------------------------------------------------------------- samples */

static bool credit(AsrcCtx *c, uint32_t hit, uint64_t w, bool self)
{
    if (hit == SESSION_NONE)
        return false;
    AggAddrHit *h = seg_at(&c->src->hits, hit);
    uint32_t *st = seg_at(&c->x->stamps, hit);
    if (*st != c->x->stamp) {
        *st = c->x->stamp;
        h->total_ns += w;
        h->total_samples++;
    }
    if (self) {
        h->self_ns += w;
        h->self_samples++;
    }
    return true;
}

static uint32_t node_hit(AsrcCtx *c, uint32_t n)
{
    NodeInfo *ni = &c->x->ninfo[n];
    if (ni->hit == SESSION_NONE)
        ni->hit = hit_get(c, ni->off);
    return ni->hit;
}

static void next_stamp(AsrcCtx *c)
{
    AsrcIndex *x = c->x;
    if (++x->stamp == 0) { /* wrapped: forget every mark so no old one matches */
        for (uint32_t i = 0; i < x->stamps.pending; i++)
            *(uint32_t *)seg_at(&x->stamps, i) = 0;
        x->stamp = 1;
    }
}

static bool thread_ok(const AsrcCtx *c, uint32_t thread)
{
    const SessionQuery *q = &c->src->h.query;
    if (thread >= c->upto->threads)
        return false;
    if (q->thread_count && !agg_in_sorted(q->threads, q->thread_count, thread))
        return false;
    if (q->process_count &&
        !agg_in_sorted(q->processes, q->process_count, session_thread(c->s, thread)->process))
        return false;
    return true;
}

/* One sample. 1 added, 0 filtered, -1 no space. */
static int add_sample(AsrcCtx *c, uint32_t thread, uint32_t leaf, uint64_t lr, uint64_t time_ns, uint64_t w)
{
    AsrcIndex *x = c->x;
    if (!thread_ok(c, thread) || leaf >= c->upto->nodes)
        return 0;
    AggFrameRef lref;
    bool spliced = agg_splice(&x->splice, c->s, c->upto, c->r, leaf, lr, time_ns, &lref);
    const SessionNode *ln = session_node(c->s, leaf);
    bool stub_leaf = (c->stubs || spliced) && ln->parent != SESSION_NONE;
    uint32_t base = stub_leaf ? ln->parent : leaf;
    node_info(c, base, time_ns);

    const NodeInfo *bi = &x->ninfo[base];
    uint32_t bits = bi->bits & (NODE_MOD_HIT | NODE_NAME_HIT);
    Extra ex[EXTRA_MAX];
    uint32_t nex = 0;
    int last = -1, self_ex = -1; /* the per-sample frame that takes self time */
    if (stub_leaf) {
        AggFuncKey keys[AGG_KEYS_MAX];
        bool sys = (bi->bits & NODE_SYS) != 0;
        if (spliced) { /* lr, a return address, between the leaf and its parent */
            uint32_t fl = c->rflags | AGG_RESOLVE_RETURN;
            uint32_t k = resolve(c, &lref, fl, keys, lref.offset, lref.module != 0);
            Extra *e = &ex[nex++];
            int l = -1;
            e->match = scan_keys(c, keys, k, &bits, &sys, &l);
            e->addr = e->match && lref.module && c->addressable;
            e->off = e->addr ? frame_offset(c, &lref, fl) : 0;
            if (l >= 0) {
                last = l;
                self_ex = (int)nex - 1;
            }
        }
        AggFrameRef ref;
        uint32_t fl = 0, k;
        bool real = node_frame(c, leaf, time_ns, &ref, &fl, keys, &k);
        if (real)
            k = resolve(c, &ref, fl | (c->stubs ? AGG_RESOLVE_STUBS : 0u), keys, ln->addr, true);
        Extra *e = &ex[nex++];
        int l = -1;
        e->match = scan_keys(c, keys, k, &bits, &sys, &l);
        e->addr = e->match && real && c->addressable;
        if (e->addr && c->stubs) { /* a folded stub is not F's code */
            AggFuncKey own[AGG_KEYS_MAX];
            uint32_t ko = resolve(c, &ref, fl, own, ln->addr, true);
            bool in = false;
            for (uint32_t i = 0; i < ko && !in; i++)
                in = memcmp(&own[i], &c->src->func, sizeof own[i]) == 0;
            e->addr = in;
        }
        e->off = e->addr ? frame_offset(c, &ref, fl) : 0;
        if (l >= 0) {
            last = l;
            self_ex = (int)nex - 1;
        }
    }
    const SessionQuery *q = &c->src->h.query;
    if (q->module_count && !(bits & NODE_MOD_HIT))
        return 0;
    if (q->search_len && !(bits & NODE_NAME_HIT))
        return 0;

    /* totals: every frame holding F, inner per-sample frames first, then outward */
    next_stamp(c);
    bool any = false;
    for (uint32_t i = nex; i-- > 0;) {
        if (!ex[i].match)
            continue;
        any = true;
        bool self = last == 1 && self_ex == (int)i;
        if (ex[i].addr && !credit(c, hit_get(c, ex[i].off), w, self))
            return -1;
    }
    uint32_t selfn = last == -1 ? bi->selfn : SESSION_NONE;
    for (uint32_t u = bi->up; u != SESSION_NONE;) {
        any = true;
        if ((x->ninfo[u].bits & NODE_ADDR) && !credit(c, node_hit(c, u), w, u == selfn))
            return -1;
        uint32_t p = session_node(c->s, u)->parent;
        u = p != SESSION_NONE ? x->ninfo[p].up : SESSION_NONE;
    }
    AggSource *src = c->src;
    if (any) {
        src->total_ns += w;
        src->total_samples++;
    }
    if (last == 1 || (last == -1 && selfn != SESSION_NONE)) {
        src->self_ns += w;
        src->self_samples++;
    }
    return 1;
}

/* ------------------------------------------------------------- the fold */

static AggStatus fold_cpu(AsrcCtx *c, const AggCancel *cancel)
{
    const Session *s = c->s;
    const SessionQuery *q = &c->src->h.query;
    uint32_t i = c->src->h.folded.cpu_samples, n = c->upto->cpu_samples;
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
        uint64_t w = agg_rate_period(&c->x->rate, s, c->upto, sm->time_ns);
        if (add_sample(c, sm->thread, sm->node, sm->lr, sm->time_ns, w) < 0) {
            st = AGG_NO_SPACE;
            break;
        }
    }
    c->src->h.folded.cpu_samples = i;
    return st;
}

static int wait_cb(void *ctx, const SessionWaitSample *w, uint64_t weight)
{
    AsrcCtx *c = ctx;
    return add_sample(c, w->thread, w->node, w->lr, w->time_ns, weight) < 0 ? -1 : 1;
}

AggStatus agg_source_fold(AggSource *src, const Session *s, const SessionSnapshot *upto,
                          const AggResolver *r, const AggCancel *cancel)
{
    AsrcIndex *x = src->index;
    const SessionQuery *q = &src->h.query;
    AsrcCtx c;
    memset(&c, 0, sizeof c);
    c.s = s;
    c.upto = upto;
    c.r = r;
    c.src = src;
    c.x = x;
    if (!x->started) {
        x->started = 1;
        src->h.symbols_generation = r->generation ? r->generation(r->ctx) : 0;
    }
    c.rflags = (q->flags & QUERY_INLINED) ? AGG_RESOLVE_INLINED : 0u;
    c.stubs = (q->flags & QUERY_FOLD_STUBS) != 0;
    c.hide = (q->flags & QUERY_HIDE_SYSTEM) != 0;
    c.collapse = (q->flags & QUERY_COLLAPSE_SYSTEM) != 0;
    c.filtered = q->module_count || q->search_len;
    c.addressable = src->func.module != 0 &&
                    !(src->func.flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED | AGG_FUNC_NO_MODULE));
    if (!ensure_ninfo(&c))
        return AGG_NO_SPACE;

    AggStatus st;
    if (q->mode == QUERY_WAITING) {
        uint32_t next = src->h.folded.wait_samples;
        st = agg_wait_scan(s, q, upto, &next, cancel, wait_cb, &c);
        src->h.folded.wait_samples = next;
    } else {
        st = fold_cpu(&c, cancel);
    }
    seg_publish(&src->hits);
    uint32_t cpu = src->h.folded.cpu_samples, wait = src->h.folded.wait_samples;
    src->h.folded = *upto;
    src->h.folded.cpu_samples = cpu;
    src->h.folded.wait_samples = wait;
    return st;
}

/* --------------------------------------------------------- create, release */

static void *copy_list(Arena *a, const void *src, size_t bytes)
{
    if (!bytes || !src)
        return NULL;
    void *d = arena_push(a, bytes);
    if (d)
        memcpy(d, src, bytes);
    return d;
}

AggSource *agg_source_create(const SessionQuery *q, uint64_t serial, const AggFuncKey *func)
{
    Arena a;
    if (!q || !func || !arena_init(&a, AGG_ARENA_RESERVE))
        return NULL;
    AggSource *src = arena_push(&a, sizeof *src);
    AsrcIndex *x = src ? arena_push(&a, sizeof *x) : NULL;
    if (!x) {
        arena_release(&a);
        return NULL;
    }
    memset(src, 0, sizeof *src);
    memset(x, 0, sizeof *x);
    src->h.arena = a;
    Arena *ar = &src->h.arena;
    src->h.query = *q;
    src->h.serial = serial;
    src->func = *func;
    src->index = x;

    SessionQuery *pq = &src->h.query;
    bool ok = true;
    if (q->thread_count) {
        pq->threads = copy_list(ar, q->threads, (size_t)q->thread_count * sizeof(uint32_t));
        ok = ok && pq->threads;
    }
    if (q->process_count) {
        pq->processes = copy_list(ar, q->processes, (size_t)q->process_count * sizeof(uint32_t));
        ok = ok && pq->processes;
    }
    if (q->module_count) {
        pq->modules = copy_list(ar, q->modules, (size_t)q->module_count * sizeof(SymModule));
        ok = ok && pq->modules;
    }
    if (q->search_len) {
        pq->search = copy_list(ar, q->search, q->search_len);
        ok = ok && pq->search;
    }
    x->chain = arena_push(ar, (size_t)CHAIN_MAX * sizeof *x->chain);
    ok = ok && x->chain && agg_splice_init(&x->splice, ar);
    seg_init(&src->hits, sizeof(AggAddrHit), 8);
    seg_init(&x->stamps, sizeof(uint32_t), 8);
    if (!ok) {
        Arena tmp = src->h.arena;
        arena_release(&tmp);
        return NULL;
    }
    return src;
}

void agg_source_release(AggSource *src)
{
    if (!src)
        return;
    Arena a = src->h.arena;
    arena_release(&a);
}
