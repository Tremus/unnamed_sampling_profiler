/* Incremental folding and worker rebuilds (src/session/agg_live.c).
 *
 * 1. The fake backend's stream at 10 kHz, with a rate change and a pause,
 *    ingested a few records at a time: after every publish, results folded
 *    incrementally equal full builds at the same snapshot (profile, waits,
 *    chart; several queries: ranges, filters, hide/collapse, stubs, search).
 * 2. A random hand-built session (deep and recursive stacks in two modules,
 *    link-register splices, more than one wait block, long waits across a
 *    closed range, rate marks), published in random batches, the same check,
 *    once with direct folds and once through AggLive frames.
 * 3. AggLive and the symbol generation: a result with provisional keys is
 *    rebuilt when the generation advances, a resolved one is not, a name
 *    search always depends on names, the timeline never; drop and rebuild;
 *    a query overtaking another.
 * 4. Threads: an ingest thread runs the stream, a "symbols" thread advances
 *    the generation, and the test thread changes the query of four AggLive
 *    (profile, waits, chart, timeline) every few frames while folding and
 *    reading their results. Run under ThreadSanitizer as agg_live_tsan
 *    (AGG_LIVE_TEST_MAIN). The last result equals a full build. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_thread.h"
#include "capture/backend.h"
#include "capture/fake/fake_backend.h"
#include "capture/fake/fake_modules.h"
#include "session/agg_live.h"
#include "session/ingest.h"

/* The fake backend only checks that LaunchSpec.user is set. */
static const OsUser zero_user;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define MS(n) ((uint64_t)(n) * 1000000ull)

static int failures;
static int g_threads_only; /* agg_live_tsan: only the threaded tests */

/* ----------------------------------------------------- comparing results */

static const AggFuncKey *node_key(const SegArray *tree, const SegArray *fns, uint32_t n)
{
    const AggTreeNode *t = seg_at(tree, n);
    return t->func == SESSION_NONE ? NULL : &((const AggFunction *)seg_at(fns, t->func))->key;
}

static bool key_eq(const AggFuncKey *a, const AggFuncKey *b)
{
    if (!a || !b)
        return a == b;
    return memcmp(a, b, sizeof *a) == 0;
}

/* Same shape and numbers, children matched by function key. *bad counts
 * differences; the first few are printed. */
static void tree_cmp(const SegArray *ta, const SegArray *fa, uint32_t a,
                     const SegArray *tb, const SegArray *fb, uint32_t b, int *bad)
{
    const AggTreeNode *x = seg_at(ta, a), *y = seg_at(tb, b);
    if (x->total_ns != y->total_ns || x->self_ns != y->self_ns ||
        x->total_samples != y->total_samples || x->self_samples != y->self_samples ||
        x->depth != y->depth) {
        if ((*bad)++ < 5)
            fprintf(stderr, "  node depth %u: total %llu/%llu self %llu/%llu samples %u/%u self %u/%u\n",
                    x->depth, (unsigned long long)x->total_ns, (unsigned long long)y->total_ns,
                    (unsigned long long)x->self_ns, (unsigned long long)y->self_ns,
                    x->total_samples, y->total_samples, x->self_samples, y->self_samples);
        return;
    }
    uint32_t na = 0, nb = 0;
    for (uint32_t c = y->first_child; c != SESSION_NONE; c = ((const AggTreeNode *)seg_at(tb, c))->next_sibling)
        nb++;
    for (uint32_t c = x->first_child; c != SESSION_NONE; c = ((const AggTreeNode *)seg_at(ta, c))->next_sibling) {
        na++;
        const AggFuncKey *k = node_key(ta, fa, c);
        uint32_t m = SESSION_NONE;
        for (uint32_t d = y->first_child; d != SESSION_NONE; d = ((const AggTreeNode *)seg_at(tb, d))->next_sibling)
            if (key_eq(k, node_key(tb, fb, d))) {
                m = d;
                break;
            }
        if (m == SESSION_NONE) {
            if ((*bad)++ < 5)
                fprintf(stderr, "  child at depth %u missing\n", x->depth + 1u);
            continue;
        }
        tree_cmp(ta, fa, c, tb, fb, m, bad);
    }
    if (na != nb && (*bad)++ < 5)
        fprintf(stderr, "  depth %u: %u vs %u children\n", x->depth, na, nb);
}

/* Function indices sorted by key, for binary search. */
static const SegArray *g_sort_fns;
static int fn_order(const void *a, const void *b)
{
    return memcmp(&((const AggFunction *)seg_at(g_sort_fns, *(const uint32_t *)a))->key,
                  &((const AggFunction *)seg_at(g_sort_fns, *(const uint32_t *)b))->key, sizeof(AggFuncKey));
}

static uint32_t *fn_sorted(const SegArray *fns)
{
    uint32_t n = seg_count(fns);
    uint32_t *v = malloc((size_t)(n ? n : 1u) * sizeof *v);
    for (uint32_t i = 0; i < n; i++)
        v[i] = i;
    g_sort_fns = fns;
    qsort(v, n, sizeof *v, fn_order);
    return v;
}

static uint32_t func_find(const SegArray *fns, const uint32_t *sorted, const AggFuncKey *k)
{
    uint32_t lo = 0, hi = seg_count(fns);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        int c = memcmp(&((const AggFunction *)seg_at(fns, sorted[mid]))->key, k, sizeof *k);
        if (c == 0)
            return sorted[mid];
        if (c < 0) lo = mid + 1u; else hi = mid;
    }
    return SESSION_NONE;
}

static int profile_cmp(const AggProfile *a, const AggProfile *b)
{
    int bad = 0;
    tree_cmp(&a->tree, &a->functions, 0, &b->tree, &b->functions, 0, &bad);
    tree_cmp(&a->inverted, &a->functions, 0, &b->inverted, &b->functions, 0, &bad);
    if (seg_count(&a->functions) != seg_count(&b->functions) || seg_count(&a->edges) != seg_count(&b->edges)) {
        fprintf(stderr, "  functions %u/%u edges %u/%u\n", seg_count(&a->functions), seg_count(&b->functions),
                seg_count(&a->edges), seg_count(&b->edges));
        bad++;
    }
    uint32_t *sorted = fn_sorted(&b->functions);
    for (uint32_t i = 0; i < seg_count(&a->functions); i++) {
        const AggFunction *f = seg_at(&a->functions, i);
        uint32_t j = func_find(&b->functions, sorted, &f->key);
        const AggFunction *g = j == SESSION_NONE ? NULL : seg_at(&b->functions, j);
        if (!g || f->self_ns != g->self_ns || f->total_ns != g->total_ns ||
            f->self_samples != g->self_samples || f->total_samples != g->total_samples ||
            (f->inverted_node == SESSION_NONE) != (g->inverted_node == SESSION_NONE)) {
            bad++;
            continue;
        }
        /* edges of this function as caller */
        for (uint32_t e = f->first_callee; e != SESSION_NONE; e = ((const AggEdge *)seg_at(&a->edges, e))->next_same_caller) {
            const AggEdge *ea = seg_at(&a->edges, e);
            const AggFuncKey *ck = &((const AggFunction *)seg_at(&a->functions, ea->callee))->key;
            const AggEdge *eb = NULL;
            for (uint32_t d = g->first_callee; d != SESSION_NONE; d = ((const AggEdge *)seg_at(&b->edges, d))->next_same_caller) {
                const AggEdge *x = seg_at(&b->edges, d);
                if (key_eq(&((const AggFunction *)seg_at(&b->functions, x->callee))->key, ck)) {
                    eb = x;
                    break;
                }
            }
            if (!eb || eb->ns != ea->ns || eb->samples != ea->samples)
                bad++;
        }
    }
    free(sorted);
    return bad;
}

/* B's tree node with the same key path from the root as A's node a. */
static uint32_t same_node(const SegArray *ta, const SegArray *fa, uint32_t a, const SegArray *tb, const SegArray *fb)
{
    uint32_t path[512], n = 0;
    for (uint32_t u = a; u != 0 && n < 512; u = ((const AggTreeNode *)seg_at(ta, u))->parent)
        path[n++] = u;
    uint32_t cur = 0;
    while (n) {
        const AggFuncKey *k = node_key(ta, fa, path[--n]);
        uint32_t m = SESSION_NONE;
        for (uint32_t d = ((const AggTreeNode *)seg_at(tb, cur))->first_child; d != SESSION_NONE;
             d = ((const AggTreeNode *)seg_at(tb, d))->next_sibling)
            if (key_eq(k, node_key(tb, fb, d))) {
                m = d;
                break;
            }
        if (m == SESSION_NONE)
            return SESSION_NONE;
        cur = m;
    }
    return cur;
}

static int waits_cmp(const AggWaits *a, const AggWaits *b)
{
    int bad = 0;
    tree_cmp(&a->tree, &a->functions, 0, &b->tree, &b->functions, 0, &bad);
    if (seg_count(&a->rows) != seg_count(&b->rows) || seg_count(&a->wakers) != seg_count(&b->wakers))
        bad++;
    uint32_t nt = seg_count(&b->tree);
    uint32_t *row_of = malloc((size_t)(nt ? nt : 1u) * sizeof *row_of); /* B's tree node -> row */
    memset(row_of, 0xff, (size_t)(nt ? nt : 1u) * sizeof *row_of);
    for (uint32_t j = 0; j < seg_count(&b->rows); j++)
        row_of[((const AggWaitRow *)seg_at(&b->rows, j))->node] = j;
    for (uint32_t i = 0; i < seg_count(&a->rows); i++) {
        const AggWaitRow *ra = seg_at(&a->rows, i);
        uint32_t nb = same_node(&a->tree, &a->functions, ra->node, &b->tree, &b->functions);
        const AggWaitRow *rb = nb != SESSION_NONE && row_of[nb] != SESSION_NONE ? seg_at(&b->rows, row_of[nb]) : NULL;
        if (!rb || ra->total_ns != rb->total_ns || ra->max_ns != rb->max_ns || ra->count != rb->count ||
            ra->unknown_duration != rb->unknown_duration || ra->interrupt_wakeups != rb->interrupt_wakeups ||
            ra->no_wakeup != rb->no_wakeup) {
            bad++;
            continue;
        }
        uint32_t ka = 0, kb = 0;
        for (uint32_t k = rb->first_waker; k != SESSION_NONE; k = ((const AggWaker *)seg_at(&b->wakers, k))->next)
            kb++;
        for (uint32_t k = ra->first_waker; k != SESSION_NONE; k = ((const AggWaker *)seg_at(&a->wakers, k))->next) {
            const AggWaker *wa = seg_at(&a->wakers, k);
            const AggWaker *wb = NULL;
            ka++;
            for (uint32_t m = rb->first_waker; m != SESSION_NONE; m = ((const AggWaker *)seg_at(&b->wakers, m))->next) {
                const AggWaker *x = seg_at(&b->wakers, m);
                if (x->thread == wa->thread && x->process == wa->process)
                    wb = x;
            }
            if (!wb || wb->total_ns != wa->total_ns || wb->count != wa->count)
                bad++;
        }
        if (ka != kb)
            bad++;
    }
    free(row_of);
    return bad;
}

static int span_order(const void *pa, const void *pb)
{
    const AggChartSpan *a = pa, *b = pb;
    if (a->thread != b->thread) return a->thread < b->thread ? -1 : 1;
    if (a->depth != b->depth) return a->depth < b->depth ? -1 : 1;
    if (a->start_ns != b->start_ns) return a->start_ns < b->start_ns ? -1 : 1;
    if (a->end_ns != b->end_ns) return a->end_ns < b->end_ns ? -1 : 1;
    return memcmp(&a->key, &b->key, sizeof a->key);
}

static AggChartSpan *spans_sorted(const AggChart *c, uint32_t *n)
{
    *n = seg_count(&c->spans);
    AggChartSpan *v = malloc((size_t)(*n ? *n : 1u) * sizeof *v);
    for (uint32_t i = 0; i < *n; i++)
        v[i] = *(const AggChartSpan *)seg_at(&c->spans, i);
    qsort(v, *n, sizeof *v, span_order);
    return v;
}

static int chart_cmp(const AggChart *a, const AggChart *b)
{
    uint32_t na, nb;
    AggChartSpan *x = spans_sorted(a, &na), *y = spans_sorted(b, &nb);
    int bad = na != nb;
    for (uint32_t i = 0; i < na && i < nb; i++)
        if (span_order(&x[i], &y[i]) != 0) {
            if (bad++ < 3)
                fprintf(stderr, "  span %u: thread %u/%u depth %u/%u [%llu,%llu) vs [%llu,%llu)\n", i,
                        x[i].thread, y[i].thread, x[i].depth, y[i].depth,
                        (unsigned long long)x[i].start_ns, (unsigned long long)x[i].end_ns,
                        (unsigned long long)y[i].start_ns, (unsigned long long)y[i].end_ns);
        }
    free(x);
    free(y);
    return bad;
}

/* total == self + children everywhere */
static int tree_sums(const SegArray *tree)
{
    int bad = 0;
    for (uint32_t i = 0; i < seg_count(tree); i++) {
        const AggTreeNode *n = seg_at(tree, i);
        uint64_t ns = n->self_ns;
        uint32_t cnt = n->self_samples;
        for (uint32_t c = n->first_child; c != SESSION_NONE; c = ((const AggTreeNode *)seg_at(tree, c))->next_sibling) {
            ns += ((const AggTreeNode *)seg_at(tree, c))->total_ns;
            cnt += ((const AggTreeNode *)seg_at(tree, c))->total_samples;
        }
        bad += n->total_ns != ns || n->total_samples != cnt;
    }
    return bad;
}

/* The three foldable kinds, incremental (held) against a full build at snap. */
typedef struct {
    AggProfile *p;
    AggWaits   *w;
    AggChart   *c;
} Inc;

static bool inc_create(Inc *i, const SessionQuery *q)
{
    i->p = agg_profile_create(q, 1);
    i->w = agg_waits_create(q, 1);
    i->c = agg_chart_create(q, 1);
    return i->p && i->w && i->c;
}

static void inc_release(Inc *i)
{
    agg_profile_release(i->p);
    agg_waits_release(i->w);
    agg_chart_release(i->c);
}

/* Folds i up to snap, builds the three from scratch at snap and compares.
 * Returns the number of differences. */
static int inc_check(Inc *i, const Session *s, const SessionSnapshot *snap, const AggResolver *r,
                     const SessionQuery *q)
{
    int bad = 0;
    bad += agg_profile_fold(i->p, s, snap, r, NULL) != AGG_DONE;
    bad += agg_waits_fold(i->w, s, snap, r, NULL) != AGG_DONE;
    bad += agg_chart_fold(i->c, s, snap, r, NULL) != AGG_DONE;
    Inc full;
    if (!inc_create(&full, q))
        return bad + 1;
    bad += agg_profile_fold(full.p, s, snap, r, NULL) != AGG_DONE;
    bad += agg_waits_fold(full.w, s, snap, r, NULL) != AGG_DONE;
    bad += agg_chart_fold(full.c, s, snap, r, NULL) != AGG_DONE;
    int dp = profile_cmp(i->p, full.p), dw = waits_cmp(i->w, full.w), dc = chart_cmp(i->c, full.c);
    if (dp || dw || dc)
        fprintf(stderr, "  incremental != full at %llu: profile %d waits %d chart %d\n",
                (unsigned long long)snap->time_ns, dp, dw, dc);
    bad += dp + dw + dc + tree_sums(&i->p->tree) + tree_sums(&i->w->tree);
    inc_release(&full);
    return bad;
}

/* ------------------------------------------- fake world: symbols, resolver */

/* Generation of the fake symbols; images inside the shared cache resolve only
 * from g_cache_gen on (before that their keys are provisional, as while the
 * real cache is being read). */
static uint64_t g_gen = 1;
static uint64_t g_cache_gen = 1;

static SymModule fw_add_module(Symbols *s, const SymModuleDesc *d)
{
    (void)s;
    FakeModuleId m = fake_module_by_path(d->path, d->path_len);
    if (m == FAKE_MOD_COUNT)
        m = fake_module_by_id(d->id_kind, d->id_len, d->id);
    return m == FAKE_MOD_COUNT ? FAKE_MOD_COUNT + 1u : m + 1u; /* stateless: any thread */
}

static const SymbolsOps fw_ops = { .add_module = fw_add_module };

static uint32_t fw_frames(void *ctx, const AggFrameRef *fr, uint32_t flags, AggFuncKey *out, uint32_t max)
{
    (void)ctx; (void)max;
    memset(out, 0, sizeof *out);
    FakeModuleId m = fr->module >= 1 && fr->module <= FAKE_MOD_COUNT ? (FakeModuleId)(fr->module - 1u) : FAKE_MOD_COUNT;
    if (m != FAKE_MOD_COUNT) {
        uint64_t abs = fake_modules[m].base + fr->offset - ((flags & AGG_RESOLVE_RETURN) ? 1u : 0u);
        FakeFuncId fn = fake_func_find(m, abs);
        if (m == FAKE_MOD_CACHE) {
            if (atomic_load_acquire_u64(&g_gen) < g_cache_gen)
                fn = FAKE_FUNC_COUNT; /* the cache is not read yet */
            FakeModuleId inside[3] = { FAKE_MOD_SYSTEM, FAKE_MOD_PTHREAD, FAKE_MOD_LIBM };
            for (int i = 0; i < 3 && fn == FAKE_FUNC_COUNT && atomic_load_acquire_u64(&g_gen) >= g_cache_gen; i++) {
                fn = fake_func_find(inside[i], abs);
                if (fn != FAKE_FUNC_COUNT)
                    m = inside[i];
            }
        }
        if (fn != FAKE_FUNC_COUNT) {
            out[0].module = m + 1u;
            out[0].start = fake_funcs[fn].offset;
            return 1;
        }
    }
    out[0].flags = AGG_FUNC_PROVISIONAL;
    out[0].module = fr->module;
    out[0].start = fr->offset;
    return 1;
}

static bool fw_is_system(void *ctx, SymModule m)
{
    (void)ctx;
    return m == FAKE_MOD_SYSTEM + 1u || m == FAKE_MOD_PTHREAD + 1u || m == FAKE_MOD_LIBM + 1u ||
           m == FAKE_MOD_CACHE + 1u;
}

static bool fw_name_matches(void *ctx, const AggFuncKey *k, const char *text, uint32_t len)
{
    (void)ctx;
    for (int i = 0; i < FAKE_FUNC_COUNT; i++)
        if (k->module == fake_funcs[i].module + 1u && k->start == fake_funcs[i].offset) {
            size_t nl = strlen(fake_funcs[i].name);
            for (size_t o = 0; o + len <= nl; o++)
                if (memcmp(fake_funcs[i].name + o, text, len) == 0)
                    return true;
            return false;
        }
    return false;
}

static uint64_t fw_generation(void *ctx) { (void)ctx; return atomic_load_acquire_u64(&g_gen); }

/* burn_sqrt is the frameless leaf (fake_backend.h) */
static bool fw_leaf_caller(void *ctx, const AggFrameRef *f)
{
    (void)ctx;
    const FakeFunc *fn = &fake_funcs[FAKE_FUNC_BURN_SQRT];
    return f->module == FAKE_MOD_TARGET + 1u && f->offset >= fn->offset && f->offset < fn->offset + fn->size;
}

/* A cache frame's offset inside the image it falls in, once the cache is read. */
static uint64_t fw_image_offset(void *ctx, const AggFrameRef *fr, uint32_t flags)
{
    (void)ctx;
    if (fr->module != FAKE_MOD_CACHE + 1u || atomic_load_acquire_u64(&g_gen) < g_cache_gen)
        return fr->offset;
    uint64_t abs = fake_modules[FAKE_MOD_CACHE].base + fr->offset;
    uint64_t q = abs - ((flags & AGG_RESOLVE_RETURN) ? 1u : 0u);
    FakeModuleId inside[3] = { FAKE_MOD_SYSTEM, FAKE_MOD_PTHREAD, FAKE_MOD_LIBM };
    for (int i = 0; i < 3; i++)
        if (q >= fake_modules[inside[i]].base && q - fake_modules[inside[i]].base < fake_modules[inside[i]].size)
            return abs - fake_modules[inside[i]].base;
    return fr->offset;
}

static const AggResolver fw_resolver = {
    NULL, fw_frames, fw_is_system, fw_name_matches, fw_generation, fw_leaf_caller, fw_image_offset
};

static uint32_t fw_process_name(void *user, uint32_t pid, char *buf, uint32_t cap)
{
    (void)user;
    if (pid != FAKE_PID_OTHER || cap < 5)
        return 0;
    memcpy(buf, "other", 5);
    return 5;
}

typedef struct {
    Session  s;
    Symbols  syms;
    Backend *b;
} Stream;

static bool stream_init(Stream *f, uint32_t rate_hz)
{
    memset(f, 0, sizeof *f);
    f->syms.ops = &fw_ops;
    SessionEnv env;
    memset(&env, 0, sizeof env);
    env.symbols = &f->syms;
    env.capture_id = 1;
    env.process_name = fw_process_name;
    if (!session_init(&f->s, (size_t)256 << 20, &env))
        return false;
    BackendStatus st;
    f->b = backend_create_fake(&st);
    if (!f->b)
        return false;
    static const char *argv[] = { "/fake/bin/target", NULL };
    static const char *envp[] = { NULL };
    CaptureConfig cfg = { rate_hz, CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN, NULL };
    LaunchSpec ls = { "/fake/bin/target", argv, envp, "/", &zero_user };
    uint32_t pid = 0;
    if (f->b->ops->launch(f->b, &cfg, &ls, &pid) != BACKEND_OK) {
        f->b->ops->destroy(f->b);
        f->b = NULL;
        return false;
    }
    return true;
}

/* One poll of 1 simulated ms: ingests it, publishing after every `every`
 * records (and at the end of the poll); after each publish calls fn. The
 * rate changes at 60 ms; a pause covers 120-130 ms. False at the end. */
typedef void (*PublishFn)(void *ctx);

static bool stream_step(Stream *f, int poll, unsigned every, PublishFn fn, void *ctx, unsigned char *buf)
{
    Backend *b = f->b;
    if (poll == 60)
        b->ops->set_rate(b, 4000);
    if (poll == 120)
        b->ops->pause(b);
    if (poll == 130)
        b->ops->resume(b);
    size_t n = 0;
    if (b->ops->poll(b, buf, RECORD_SIZE_MAX, &n, 1) != BACKEND_OK)
        return false;
    unsigned since = 0;
    for (size_t off = 0; off < n;) {
        const RecordHeader *h = (const RecordHeader *)(buf + off);
        if (!session_ingest(&f->s, h))
            return false;
        off += h->size;
        if (every && ++since >= every) {
            session_publish(&f->s);
            since = 0;
            if (fn)
                fn(ctx);
        }
    }
    session_publish(&f->s);
    if (fn)
        fn(ctx);
    return true;
}

static void stream_release(Stream *f)
{
    if (f->b)
        f->b->ops->destroy(f->b);
    session_release(&f->s);
}

/* ------------------------------------------------ AggSource checks */

static int hit_order(const void *pa, const void *pb)
{
    uint64_t a = ((const AggAddrHit *)pa)->offset, b = ((const AggAddrHit *)pb)->offset;
    return a < b ? -1 : a > b;
}

static AggAddrHit *hits_sorted(const AggSource *src, uint32_t *n)
{
    *n = seg_count(&src->hits);
    AggAddrHit *v = malloc(((size_t)*n + 1u) * sizeof *v);
    for (uint32_t i = 0; i < *n; i++)
        v[i] = *(const AggAddrHit *)seg_at(&src->hits, i);
    qsort(v, *n, sizeof *v, hit_order);
    return v;
}

/* Equal function, totals and hits (as sets). Returns the number of differences. */
static int source_cmp(const AggSource *a, const AggSource *b)
{
    int bad = memcmp(&a->func, &b->func, sizeof a->func) != 0;
    bad += a->self_ns != b->self_ns || a->total_ns != b->total_ns ||
           a->self_samples != b->self_samples || a->total_samples != b->total_samples;
    uint32_t na, nb;
    AggAddrHit *ha = hits_sorted(a, &na), *hb = hits_sorted(b, &nb);
    if (na != nb)
        bad++;
    else
        for (uint32_t i = 0; i < na; i++)
            bad += memcmp(&ha[i], &hb[i], sizeof ha[i]) != 0;
    free(ha);
    free(hb);
    return bad;
}

/* Against a profile of the same query at the same snapshot: the function's
 * totals are its AggFunction's; the hits' self sums to its self (less with
 * stub folding: a folded stub is not its code); every hit lies in
 * [start, start + size) when size is known (0: not checked). */
static int source_vs_profile(const AggSource *src, const AggProfile *p, uint64_t size)
{
    int bad = 0;
    const AggFunction *fn = NULL;
    for (uint32_t i = 0; i < seg_count(&p->functions) && !fn; i++)
        if (memcmp(&((const AggFunction *)seg_at(&p->functions, i))->key, &src->func, sizeof src->func) == 0)
            fn = seg_at(&p->functions, i);
    uint64_t sns = fn ? fn->self_ns : 0, tns = fn ? fn->total_ns : 0;
    uint32_t ss = fn ? fn->self_samples : 0, ts = fn ? fn->total_samples : 0;
    bad += src->self_ns != sns || src->total_ns != tns || src->self_samples != ss || src->total_samples != ts;
    uint64_t hself = 0;
    uint32_t hselfn = 0;
    for (uint32_t i = 0; i < seg_count(&src->hits); i++) {
        const AggAddrHit *h = seg_at(&src->hits, i);
        hself += h->self_ns;
        hselfn += h->self_samples;
        bad += h->total_samples == 0 || h->self_samples > h->total_samples || h->total_samples > src->total_samples ||
               h->self_ns > h->total_ns;
        if (size)
            bad += h->offset < src->func.start || h->offset >= src->func.start + size;
    }
    if (p->h.query.flags & QUERY_FOLD_STUBS)
        bad += hself > src->self_ns || hselfn > src->self_samples;
    else
        bad += hself != src->self_ns || hselfn != src->self_samples;
    return bad;
}

/* Folds inc to snap, builds the same from scratch, compares both and checks
 * them against the profile p (already at snap). */
static int source_check(AggSource *inc, const Session *s, const SessionSnapshot *snap, const AggResolver *r,
                        const AggProfile *p, uint64_t size)
{
    int bad = agg_source_fold(inc, s, snap, r, NULL) != AGG_DONE;
    AggSource *full = agg_source_create(&inc->h.query, 1, &inc->func);
    if (!full)
        return bad + 1;
    bad += agg_source_fold(full, s, snap, r, NULL) != AGG_DONE;
    int d = source_cmp(inc, full), v = source_vs_profile(inc, p, size);
    if (d || v)
        fprintf(stderr, "  source %u:%llx incremental != full (%d) or != profile (%d) at %llu\n",
                (unsigned)inc->func.module, (unsigned long long)inc->func.start, d, v,
                (unsigned long long)snap->time_ns);
    agg_source_release(full);
    return bad + d + v;
}

/* Functions selected in the stream tests. */
static const FakeFuncId k_src_funcs[] = {
    FAKE_FUNC_BURN_SIN, FAKE_FUNC_BURN_SQRT, FAKE_FUNC_CHILD_MAIN, FAKE_FUNC_PSYNCH_CVWAIT, FAKE_FUNC_THREAD_START
};
#define NSF ((int)(sizeof k_src_funcs / sizeof k_src_funcs[0]))

static AggFuncKey fake_key(FakeFuncId f)
{
    AggFuncKey k;
    memset(&k, 0, sizeof k);
    k.module = fake_funcs[f].module + 1u;
    k.start = fake_funcs[f].offset;
    return k;
}

/* ------------------------------------------------ 1. stream incremental */

#define NQ 8

typedef struct {
    Stream      *f;
    SessionQuery q[NQ];
    Inc          inc[NQ];
    AggSource   *src[NQ][NSF];
    int          bad;
    int          src_bad;
    uint32_t     checks;
    uint32_t     src_hits;
} StreamInc;

static void stream_inc_cb(void *ctx)
{
    StreamInc *x = ctx;
    SessionSnapshot snap;
    session_snapshot(&x->f->s, &snap);
    for (int i = 0; i < NQ; i++) {
        x->bad += inc_check(&x->inc[i], &x->f->s, &snap, &fw_resolver, &x->q[i]);
        if (x->checks % 4 == 0 || x->checks > 400) /* every fourth publish, all of them at the end */
            for (int j = 0; j < NSF; j++)
                x->src_bad += source_check(x->src[i][j], &x->f->s, &snap, &fw_resolver, x->inc[i].p,
                                           fake_funcs[k_src_funcs[j]].size);
    }
    x->checks++;
}

static SessionQuery base_query(uint32_t mode)
{
    SessionQuery q;
    memset(&q, 0, sizeof q);
    q.end_ns = SESSION_TIME_OPEN;
    q.mode = mode;
    return q;
}

static void test_stream_incremental(void)
{
    g_gen = 5;
    g_cache_gen = 1;
    Stream *f = malloc(sizeof *f);
    CHECK(f && stream_init(f, 10000));
    StreamInc *x = calloc(1, sizeof *x);
    x->f = f;
    static const uint32_t procs[] = { 0 };
    static const uint32_t threads[] = { 1, 2 };
    static const SymModule mods[] = { FAKE_MOD_SYSTEM + 1u };
    x->q[0] = base_query(QUERY_ON_CPU);
    x->q[1] = base_query(QUERY_WAITING);
    x->q[2] = base_query(QUERY_ON_CPU);
    x->q[2].start_ns = FAKE_T0_NS + MS(30);
    x->q[2].end_ns = FAKE_T0_NS + MS(90);
    x->q[3] = base_query(QUERY_WAITING);
    x->q[3].start_ns = FAKE_T0_NS + MS(40);
    x->q[3].end_ns = FAKE_T0_NS + MS(60);
    x->q[4] = base_query(QUERY_ON_CPU);
    x->q[4].flags = QUERY_HIDE_SYSTEM | QUERY_FOLD_STUBS;
    x->q[4].processes = procs;
    x->q[4].process_count = 1;
    x->q[5] = base_query(QUERY_ON_CPU);
    x->q[5].flags = QUERY_COLLAPSE_SYSTEM;
    x->q[5].search = "burn";
    x->q[5].search_len = 4;
    x->q[6] = base_query(QUERY_WAITING);
    x->q[6].modules = mods;
    x->q[6].module_count = 1;
    x->q[7] = base_query(QUERY_ON_CPU);
    x->q[7].threads = threads;
    x->q[7].thread_count = 2;
    x->q[7].flags = QUERY_INLINED;
    for (int i = 0; i < NQ; i++) {
        CHECK(inc_create(&x->inc[i], &x->q[i]));
        for (int j = 0; j < NSF; j++) {
            AggFuncKey k = fake_key(k_src_funcs[j]);
            x->src[i][j] = agg_source_create(&x->q[i], 1, &k);
            CHECK(x->src[i][j] != NULL);
        }
    }
    unsigned char *buf = malloc(RECORD_SIZE_MAX);
    for (int poll = 0; poll < 400 && stream_step(f, poll, 5, stream_inc_cb, x, buf); poll++)
        ;
    free(buf);
    CHECK(x->bad == 0);
    CHECK(x->checks > 400);
    SessionSnapshot snap;
    session_snapshot(&f->s, &snap);
    const AggTreeNode *root = seg_at(&x->inc[0].p->tree, 0);
    CHECK(root->total_samples == snap.cpu_samples && root->total_samples > 500);
    CHECK(seg_count(&x->inc[1].w->rows) >= 2);
    CHECK(x->src_bad == 0);
    /* every function has counts in the plain on-CPU or waiting query, the
     * frameless leaf (spliced lr) and the cache image (image_offset) included */
    uint32_t with_hits = 0;
    for (int j = 0; j < NSF; j++) {
        const AggSource *a = x->src[0][j], *b = x->src[1][j];
        bool has = (seg_count(&a->hits) && a->total_samples) || (seg_count(&b->hits) && b->total_samples);
        if (!has)
            fprintf(stderr, "  source: %s has no hits\n", fake_funcs[k_src_funcs[j]].name);
        with_hits += has;
    }
    CHECK(with_hits == (uint32_t)NSF);
    CHECK(x->src[0][1]->self_samples > 0); /* burn_sqrt is a sampled leaf */
    printf("agg_live stream: %u publishes, %u on-CPU and %u wait samples, %d differences, %d source differences\n",
           x->checks, snap.cpu_samples, snap.wait_samples, x->bad, x->src_bad);
    for (int i = 0; i < NQ; i++) {
        inc_release(&x->inc[i]);
        for (int j = 0; j < NSF; j++)
            agg_source_release(x->src[i][j]);
    }
    free(x);
    stream_release(f);
    free(f);
}

/* ------------------------------------------------- 2. random hand session */

/* Module A (sym 1) at 0x100000, user code; module B (sym 2) at 0x200000,
 * system. Function = offset & ~0xFF. A's functions [0x300, 0x400) are
 * frameless. A function whose start is a multiple of 0x300 is "named" for
 * the search. */
#define RA_BASE 0x100000ull
#define RB_BASE 0x200000ull

static uint32_t rnd_state;
static uint32_t rnd(uint32_t n)
{
    rnd_state = rnd_state * 1664525u + 1013904223u;
    return (rnd_state >> 8) % n;
}

static uint32_t r_frames(void *ctx, const AggFrameRef *fr, uint32_t flags, AggFuncKey *out, uint32_t max)
{
    (void)ctx; (void)max;
    memset(out, 0, sizeof *out);
    uint64_t off = fr->offset - ((flags & AGG_RESOLVE_RETURN) ? 1u : 0u);
    out->module = fr->module;
    out->start = off & ~(uint64_t)0xFF;
    if ((flags & AGG_RESOLVE_STUBS) && fr->module == 1 && out->start == 0x500) {
        out->module = 2; /* A's 0x500 is a stub of B's 0x100 */
        out->start = 0x100;
        return 1;
    }
    if (fr->module == 2 && off >= 0x2000 && atomic_load_acquire_u64(&g_gen) < g_cache_gen) {
        out->flags = AGG_FUNC_PROVISIONAL; /* part of B not read yet */
        out->start = fr->offset;
    }
    return 1;
}
static bool r_is_system(void *ctx, SymModule m) { (void)ctx; return m == 2; }
static bool r_name_matches(void *ctx, const AggFuncKey *k, const char *t, uint32_t len)
{
    (void)ctx; (void)t; (void)len;
    return k->start % 0x300 == 0;
}
static bool r_leaf_caller(void *ctx, const AggFrameRef *f)
{
    (void)ctx;
    return f->module == 1 && f->offset >= 0x300 && f->offset < 0x400;
}
static const AggResolver r_resolver = {
    NULL, r_frames, r_is_system, r_name_matches, fw_generation, r_leaf_caller, NULL
};

typedef struct {
    Session  s;
    uint64_t now;
    uint32_t root;
    uint64_t min_begin;   /* of the open wait block */
} Hand;

static void hand_init(Hand *h)
{
    Session *s = &h->s;
    memset(h, 0, sizeof *h);
    arena_init(&s->tables, (size_t)256 << 20);
    arena_init(&s->data, (size_t)256 << 20);
    seg_init(&s->strings, sizeof(SessionString), 2);
    seg_init(&s->processes, sizeof(SessionProcess), 2);
    seg_init(&s->threads, sizeof(SessionThread), 2);
    seg_init(&s->modules, sizeof(SessionModule), 2);
    seg_init(&s->nodes, sizeof(SessionNode), 8);
    seg_init(&s->messages, sizeof(SessionMessage), 2);
    seg_init(&s->wakeups, sizeof(SessionWakeup), 6);
    seg_init(&s->wait_samples, sizeof(SessionWaitSample), 8);
    seg_init(&s->wait_blocks, sizeof(SessionWaitBlock), 2);
    seg_init(&s->cpu_samples, sizeof(SessionCpuSample), 8);
    seg_init(&s->marks, sizeof(SessionMark), 2);
    seg_init(&s->lost, sizeof(SessionLost), 2);
    SessionProcess *p = seg_push(&s->processes, &s->tables);
    p->exited_ns = SESSION_TIME_OPEN;
    p->parent = SESSION_NONE;
    seg_init(&p->map_changes, sizeof(SessionMapChange), 2);
    ((SessionMapChange *)seg_push(&p->map_changes, &s->tables))->time_ns = 0;
    ((SessionMapChange *)seg_push(&p->map_changes, &s->tables))->time_ns = 0;
    for (int i = 0; i < 2; i++) {
        SessionModule *m = seg_push(&s->modules, &s->tables);
        m->base = i ? RB_BASE : RA_BASE;
        m->size = 0x10000;
        m->unload_ns = SESSION_TIME_OPEN;
        m->sym = (SymModule)(i + 1);
    }
    for (int i = 0; i < 5; i++) {
        SessionThread *t = seg_push(&s->threads, &s->tables);
        t->tid = 100u + (uint64_t)i;
        t->exited_ns = SESSION_TIME_OPEN;
        seg_init(&t->transitions, sizeof(SessionTransition), 2);
    }
    SessionNode *r = seg_push(&s->nodes, &s->tables);
    r->parent = SESSION_NONE;
    r->module = SESSION_NONE;
    r->flags = SESSION_NODE_ROOT;
    h->root = 0;
    SessionMark *mk = seg_push(&s->marks, &s->data);
    mk->time_ns = 0;
    mk->kind = SESSION_MARK_STARTED;
    mk->value = 1000;
    h->now = 1000;
    h->min_begin = UINT64_MAX;
}

static uint64_t rand_addr(void)
{
    /* few functions so stacks recurse and share */
    uint32_t mod = rnd(3) == 0;
    uint64_t f = (uint64_t)rnd(mod ? 0x30 : 0x08) << 8;
    return (mod ? RB_BASE : RA_BASE) + f + 0x10 + rnd(0x40);
}

/* A random stack; returns its leaf node. */
static uint32_t rand_stack(Hand *h)
{
    Session *s = &h->s;
    uint32_t parent = h->root, depth = 1 + rnd(rnd(8) == 0 ? 40 : 8);
    if (rnd(10) == 0 && s->nodes.pending > 1) { /* an existing stack again */
        uint32_t n = 1 + rnd(s->nodes.pending - 1u);
        if (((const SessionNode *)seg_at(&s->nodes, n))->flags == 0)
            return n;
    }
    for (uint32_t d = 0; d < depth; d++) {
        uint64_t a = rand_addr();
        bool leaf = d + 1 == depth;
        if (leaf && rnd(3) == 0) /* a frameless leaf of A */
            a = RA_BASE + 0x300 + rnd(0x100);
        SessionNode *n = seg_push(&s->nodes, &s->tables);
        n->addr = a;
        n->parent = parent;
        n->module = a >= RB_BASE ? 1u : 0u;
        n->process = 0;
        n->depth = (uint16_t)(d + 1);
        n->flags = leaf ? 0 : SESSION_NODE_RETURN;
        parent = s->nodes.pending - 1u;
    }
    return parent;
}

static uint64_t rand_lr(Hand *h, uint32_t leaf)
{
    const SessionNode *n = seg_at(&h->s.nodes, leaf);
    switch (rnd(4)) {
    case 0:  return 0;
    case 1:  return n->parent != h->root ? ((const SessionNode *)seg_at(&h->s.nodes, n->parent))->addr : 0;
    default: return rand_addr() + 4;
    }
}

/* events up to n more, strictly increasing in time */
static void hand_events(Hand *h, uint32_t n)
{
    Session *s = &h->s;
    for (uint32_t i = 0; i < n; i++) {
        h->now += 100000u + rnd(900000u);
        uint32_t kind = rnd(10);
        if (kind == 0 && rnd(20) == 0) {
            SessionMark *mk = seg_push(&s->marks, &s->data);
            mk->time_ns = h->now;
            mk->kind = SESSION_MARK_RATE;
            mk->value = 500u + rnd(4) * 500u;
        } else if (kind < 5) {
            uint32_t thread = rnd(5);
            uint32_t wk = SESSION_NONE;
            uint64_t len = rnd(8) == 0 ? (uint64_t)rnd(200) * 1000000ull : (uint64_t)rnd(3000000);
            if (len >= h->now)
                len = h->now - 1u;
            if (rnd(3)) { /* a wake-up just before */
                SessionWakeup *w = seg_push(&s->wakeups, &s->data);
                w->time_ns = h->now - 1u;
                w->woken = thread;
                w->waker = rnd(4) == 0 ? SESSION_NONE : rnd(5);
                w->waker_process = w->waker == SESSION_NONE ? SESSION_NONE : 0;
                w->flags = rnd(5) == 0 ? WAKEUP_IN_INTERRUPT : 0;
                wk = s->wakeups.pending - 1u;
            }
            uint32_t leaf = rand_stack(h);
            SessionWaitSample *w = seg_push(&s->wait_samples, &s->data);
            w->time_ns = h->now;
            w->wait_ns = len;
            w->node = leaf;
            w->lr = rand_lr(h, leaf);
            w->thread = thread;
            w->wakeup = wk;
            w->flags = rnd(30) == 0 ? SAMPLE_WAIT_UNKNOWN : 0;
            uint64_t b = (w->flags & SAMPLE_WAIT_UNKNOWN) ? w->time_ns : w->time_ns - w->wait_ns;
            if (b < h->min_begin)
                h->min_begin = b;
            if (s->wait_samples.pending % SESSION_WAIT_BLOCK == 0) {
                ((SessionWaitBlock *)seg_push(&s->wait_blocks, &s->data))->min_begin_ns = h->min_begin;
                h->min_begin = UINT64_MAX;
            }
        } else {
            uint32_t leaf = rand_stack(h);
            SessionCpuSample *c = seg_push(&s->cpu_samples, &s->data);
            c->time_ns = h->now;
            c->node = leaf;
            c->lr = rand_lr(h, leaf);
            c->thread = rnd(5);
        }
    }
}

static void hand_publish(Hand *h)
{
    Session *s = &h->s;
    seg_publish(&s->strings); seg_publish(&s->processes); seg_publish(&s->threads);
    seg_publish(&((SessionProcess *)seg_at(&s->processes, 0))->map_changes);
    seg_publish(&s->modules); seg_publish(&s->nodes); seg_publish(&s->messages);
    seg_publish(&s->wakeups); seg_publish(&s->wait_samples); seg_publish(&s->wait_blocks);
    seg_publish(&s->cpu_samples); seg_publish(&s->marks); seg_publish(&s->lost);
    atomic_store_release_u64(&s->published_ns, h->now + 1u);
}

static void hand_release(Hand *h)
{
    arena_release(&h->s.tables);
    arena_release(&h->s.data);
}

/* Functions selected in the random tests: a plain one, B's 0x100 (the target
 * of the stub A 0x500, folded with QUERY_FOLD_STUBS), the frameless A 0x300
 * (its caller spliced from lr), the stub itself, a B function that is
 * provisional while g_gen < g_cache_gen, and A 0x000. */
static const AggFuncKey k_rand_funcs[] = {
    { 0x200, NULL, NULL, 1, 0, 0, 0 }, { 0x100, NULL, NULL, 2, 0, 0, 0 }, { 0x300, NULL, NULL, 1, 0, 0, 0 },
    { 0x500, NULL, NULL, 1, 0, 0, 0 }, { 0x2100, NULL, NULL, 2, 0, 0, 0 }, { 0x000, NULL, NULL, 1, 0, 0, 0 },
};
#define NRF ((int)(sizeof k_rand_funcs / sizeof k_rand_funcs[0]))

static void hand_queries(SessionQuery *q, uint64_t mid)
{
    static const SymModule mods[] = { 1 };
    static const uint32_t threads[] = { 0, 3 };
    q[0] = base_query(QUERY_ON_CPU);
    q[1] = base_query(QUERY_WAITING);
    q[2] = base_query(QUERY_ON_CPU);
    q[2].start_ns = mid / 2;
    q[2].end_ns = mid;
    q[3] = base_query(QUERY_WAITING);
    q[3].start_ns = mid / 2;
    q[3].end_ns = mid;
    q[4] = base_query(QUERY_ON_CPU);
    q[4].flags = QUERY_HIDE_SYSTEM;
    q[4].search = "x";
    q[4].search_len = 1;
    q[5] = base_query(QUERY_WAITING);
    q[5].flags = QUERY_COLLAPSE_SYSTEM;
    q[5].modules = mods;
    q[5].module_count = 1;
    q[6] = base_query(QUERY_ON_CPU);
    q[6].flags = QUERY_COLLAPSE_SYSTEM | QUERY_FOLD_STUBS;
    q[6].threads = threads;
    q[6].thread_count = 2;
    q[7] = base_query(QUERY_WAITING);
    q[7].start_ns = mid / 3;
    q[7].end_ns = mid / 3 + MS(50);
}

static void test_random_incremental(void)
{
    g_gen = 5;
    g_cache_gen = 1;
    rnd_state = 12345;
    Hand *h = malloc(sizeof *h);
    hand_init(h);
    SessionQuery q[NQ];
    hand_queries(q, MS(1000)); /* about 2600 events of 0.55 ms on average */
    Inc inc[NQ];
    AggSource *src[NQ][NRF];
    for (int i = 0; i < NQ; i++) {
        CHECK(inc_create(&inc[i], &q[i]));
        for (int j = 0; j < NRF; j++)
            CHECK((src[i][j] = agg_source_create(&q[i], 1, &k_rand_funcs[j])) != NULL);
    }
    int bad = 0, sbad = 0;
    uint32_t batches = 0;
    while (h->s.cpu_samples.pending + h->s.wait_samples.pending < 2600) {
        hand_events(h, 1 + rnd(rnd(3) == 0 ? 300 : 60));
        hand_publish(h);
        SessionSnapshot snap;
        session_snapshot(&h->s, &snap);
        for (int i = 0; i < NQ; i++) {
            bad += inc_check(&inc[i], &h->s, &snap, &r_resolver, &q[i]);
            for (int j = 0; j < NRF; j++)
                sbad += source_check(src[i][j], &h->s, &snap, &r_resolver, inc[i].p, 0x100);
        }
        batches++;
    }
    CHECK(bad == 0);
    CHECK(sbad == 0);
    uint32_t stub_short = 0; /* the stub target with folding: self in the stub, no hit there */
    uint64_t hs = 0;
    for (uint32_t k = 0; k < seg_count(&src[6][1]->hits); k++)
        hs += ((const AggAddrHit *)seg_at(&src[6][1]->hits, k))->self_ns;
    stub_short = hs < src[6][1]->self_ns;
    CHECK(stub_short);
    CHECK(src[0][2]->self_samples > 0 && seg_count(&src[0][2]->hits) > 0); /* the frameless leaf */
    CHECK(h->s.wait_blocks.pending >= 1); /* block skipping across folds */
    const AggTreeNode *w = seg_at(&inc[3].w->tree, 0);
    CHECK(w->total_samples > 0);
    printf("agg_live random: %u batches, %u on-CPU, %u waits (%u blocks), %u nodes, %d differences, %d source\n",
           batches, h->s.cpu_samples.pending, h->s.wait_samples.pending, h->s.wait_blocks.pending,
           h->s.nodes.pending, bad, sbad);
    for (int i = 0; i < NQ; i++) {
        inc_release(&inc[i]);
        for (int j = 0; j < NRF; j++)
            agg_source_release(src[i][j]);
    }

    /* the same through AggLive: after every batch the frame's result equals a
     * full build at that snapshot */
    hand_release(h);
    rnd_state = 777;
    hand_init(h);
    AggLive *lp = agg_live_create(AGG_LIVE_PROFILE, &h->s, &r_resolver, NULL, NULL);
    AggLive *lw = agg_live_create(AGG_LIVE_WAITS, &h->s, &r_resolver, NULL, NULL);
    AggLive *lc = agg_live_create(AGG_LIVE_CHART, &h->s, &r_resolver, NULL, NULL);
    CHECK(lp && lw && lc);
    if (lp && lw && lc) {
        bad = 0;
        uint32_t compared = 0;
        for (int round = 0; round < 60; round++) {
            if (round % 15 == 0) { /* a new query now and then: a rebuild */
                agg_live_set_query(lp, &q[(round / 15) * 2 % NQ]);
                agg_live_set_query(lw, &q[1 + (round / 15) * 2 % NQ]);
                agg_live_set_query(lc, &q[(round / 15) % NQ]);
                agg_live_wait_idle(lp);
                agg_live_wait_idle(lw);
                agg_live_wait_idle(lc);
            }
            hand_events(h, 1 + rnd(60));
            hand_publish(h);
            SessionSnapshot snap;
            session_snapshot(&h->s, &snap);
            const AggProfile *p = agg_live_frame(lp, &snap, &r_resolver);
            const AggWaits *w2 = agg_live_frame(lw, &snap, &r_resolver);
            const AggChart *c = agg_live_frame(lc, &snap, &r_resolver);
            CHECK(p && w2 && c);
            if (!p || !w2 || !c)
                break;
            CHECK(p->h.serial == agg_live_serial(lp) && w2->h.serial == agg_live_serial(lw));
            Inc full;
            if (!inc_create(&full, &p->h.query))
                break;
            agg_profile_fold(full.p, &h->s, &snap, &r_resolver, NULL);
            bad += profile_cmp(p, full.p);
            inc_release(&full);
            AggWaits *fw = agg_waits_create(&w2->h.query, 1);
            agg_waits_fold(fw, &h->s, &snap, &r_resolver, NULL);
            bad += waits_cmp(w2, fw);
            agg_waits_release(fw);
            AggChart *fc = agg_chart_create(&c->h.query, 1);
            agg_chart_fold(fc, &h->s, &snap, &r_resolver, NULL);
            bad += chart_cmp(c, fc);
            agg_chart_release(fc);
            compared++;
        }
        CHECK(bad == 0);
        CHECK(compared == 60);
        CHECK(agg_live_builds(lp) == 4 && agg_live_builds(lw) == 4 && agg_live_builds(lc) == 4);
    }
    agg_live_destroy(lp);
    agg_live_destroy(lw);
    agg_live_destroy(lc);
    hand_release(h);
    free(h);
}

/* ------------------------------------------- 3. generation and controls */

static bool has_provisional(const AggProfile *p)
{
    for (uint32_t i = 0; i < seg_count(&p->functions); i++)
        if (((const AggFunction *)seg_at(&p->functions, i))->key.flags & AGG_FUNC_PROVISIONAL)
            return true;
    return false;
}

/* A frame, then wait for the worker, then another frame to take what it built. */
static const void *settle(AggLive *l, const SessionSnapshot *snap, const AggResolver *r)
{
    agg_live_frame(l, snap, r);
    agg_live_wait_idle(l);
    return agg_live_frame(l, snap, r);
}

/* leaf_caller says no because the leaf's module is pending, and the module is
 * published before the leaf's key is looked up (here: by the call itself), so
 * every key the build sees is resolved. */
static bool race_leaf_caller(void *ctx, const AggFrameRef *f)
{
    if (atomic_load_acquire_u64(&g_gen) < 2) {
        atomic_store_release_u64(&g_gen, 2);
        return false;
    }
    return r_leaf_caller(ctx, f);
}

static void test_leaf_race(void)
{
    g_gen = 1;
    g_cache_gen = 1;   /* every key resolves */
    rnd_state = 4242;
    Hand *h = malloc(sizeof *h);
    hand_init(h);
    hand_events(h, 800);
    hand_publish(h);
    SessionSnapshot snap;
    session_snapshot(&h->s, &snap);
    AggResolver race = r_resolver;
    race.leaf_caller = race_leaf_caller;
    SessionQuery q = base_query(QUERY_ON_CPU);
    AggLive *l = agg_live_create(AGG_LIVE_PROFILE, &h->s, &race, NULL, NULL);
    CHECK(l != NULL);
    if (l) {
        agg_live_set_query(l, &q);
        settle(l, &snap, &race);
        CHECK(atomic_load_acquire_u64(&g_gen) == 2); /* the race happened */
        const AggProfile *p = settle(l, &snap, &race);
        CHECK(agg_live_builds(l) == 2); /* the skipped splice made it rebuild */
        if (p) {
            AggProfile *full = agg_profile_create(&q, 1);
            agg_profile_fold(full, &h->s, &snap, &r_resolver, NULL);
            CHECK(profile_cmp(p, full) == 0);
            agg_profile_release(full);
        }
        CHECK(settle(l, &snap, &race) == p && agg_live_builds(l) == 2);
        agg_live_destroy(l);
    }
    hand_release(h);
    free(h);
}

static void test_generation(void)
{
    g_gen = 1;
    g_cache_gen = 2;   /* part of module B is provisional until generation 2 */
    rnd_state = 99;
    Hand *h = malloc(sizeof *h);
    hand_init(h);
    hand_events(h, 3000);
    hand_publish(h);
    SessionSnapshot snap;
    session_snapshot(&h->s, &snap);

    SessionQuery q = base_query(QUERY_ON_CPU);
    AggLive *l = agg_live_create(AGG_LIVE_PROFILE, &h->s, &r_resolver, NULL, NULL);
    CHECK(l != NULL);
    if (!l)
        return;
    CHECK(agg_live_frame(l, &snap, &r_resolver) == NULL); /* no query yet */
    agg_live_set_query(l, &q);
    const AggProfile *p1 = settle(l, &snap, &r_resolver);
    CHECK(p1 && has_provisional(p1) && agg_live_builds(l) == 1);
    /* nothing changed: no rebuild */
    CHECK(settle(l, &snap, &r_resolver) == p1 && agg_live_builds(l) == 1);
    /* the provisional part resolves: rebuilt, and now equal to a fresh build */
    atomic_store_release_u64(&g_gen, 2);
    const AggProfile *p2 = settle(l, &snap, &r_resolver);
    CHECK(p2 && p2 != p1 && !has_provisional(p2) && agg_live_builds(l) == 2);
    if (p2) {
        AggProfile *full = agg_profile_create(&q, 1);
        agg_profile_fold(full, &h->s, &snap, &r_resolver, NULL);
        CHECK(profile_cmp(p2, full) == 0);
        agg_profile_release(full);
        CHECK(p2->h.symbols_generation == 2);
    }
    /* no name dependency left: another generation does not rebuild */
    atomic_store_release_u64(&g_gen, 3);
    CHECK(settle(l, &snap, &r_resolver) == p2 && agg_live_builds(l) == 2);

    /* a name search depends on names: each generation rebuilds once */
    SessionQuery qs = q;
    qs.search = "f";
    qs.search_len = 1;
    agg_live_set_query(l, &qs);
    const AggProfile *p3 = settle(l, &snap, &r_resolver);
    CHECK(p3 && p3 != p2 && agg_live_builds(l) == 3 && p3->h.query.search_len == 1);
    CHECK(settle(l, &snap, &r_resolver) == p3 && agg_live_builds(l) == 3);
    atomic_store_release_u64(&g_gen, 4);
    const AggProfile *p4 = settle(l, &snap, &r_resolver);
    CHECK(p4 && p4 != p3 && agg_live_builds(l) == 4);

    /* inlined frames asked for: depends too */
    SessionQuery qi = q;
    qi.flags = QUERY_INLINED;
    agg_live_set_query(l, &qi);
    settle(l, &snap, &r_resolver);
    CHECK(agg_live_builds(l) == 5);
    atomic_store_release_u64(&g_gen, 5);
    settle(l, &snap, &r_resolver);
    CHECK(agg_live_builds(l) == 6);

    /* a query overtaking another: only the newest is shown */
    SessionQuery qa = q, qb = q;
    qa.end_ns = h->now / 2;
    qb.start_ns = h->now / 2;
    agg_live_set_query(l, &qa);
    agg_live_set_query(l, &qb);
    const AggProfile *pb = settle(l, &snap, &r_resolver);
    CHECK(pb && pb->h.serial == agg_live_serial(l) && pb->h.query.start_ns == h->now / 2);

    /* drop, then rebuild */
    agg_live_drop(l);
    CHECK(agg_live_current(l) == NULL && !agg_live_busy(l));
    CHECK(agg_live_frame(l, &snap, &r_resolver) == NULL);
    agg_live_rebuild(l);
    const AggProfile *pr = settle(l, &snap, &r_resolver);
    CHECK(pr && pr->h.query.start_ns == h->now / 2 && agg_live_status(l) == AGG_DONE);
    agg_live_destroy(l);

    /* the timeline: rebuilt for a new window or new data, never for names */
    AggLive *t = agg_live_create(AGG_LIVE_TIMELINE, &h->s, &r_resolver, NULL, NULL);
    CHECK(t != NULL);
    if (t) {
        agg_live_set_query(t, &q);
        CHECK(!agg_live_busy(t)); /* no window yet: nothing to build */
        agg_live_set_window(t, 0, h->now / 2, 200);
        const AggTimeline *t1 = settle(t, &snap, &r_resolver);
        CHECK(t1 && t1->width_px == 200 && t1->end_ns == h->now / 2 && agg_live_builds(t) == 1);
        atomic_store_release_u64(&g_gen, 6);
        CHECK(settle(t, &snap, &r_resolver) == t1 && agg_live_builds(t) == 1);
        agg_live_set_window(t, 0, h->now + MS(10), 300);
        const AggTimeline *t2 = settle(t, &snap, &r_resolver);
        CHECK(t2 && t2 != t1 && t2->width_px == 300 && agg_live_builds(t) == 2);
        /* new data inside the window: built again */
        hand_events(h, 5);
        hand_publish(h);
        session_snapshot(&h->s, &snap);
        const AggTimeline *t3 = settle(t, &snap, &r_resolver);
        CHECK(t3 && t3 != t2 && t3->h.folded.time_ns == snap.time_ns && agg_live_builds(t) == 3);
        agg_live_destroy(t);
    }
    hand_release(h);
    free(h);
}

/* -------------------------------------------------------- 4. threads */

typedef struct {
    Stream  *f;
    uint32_t done;    /* atomic */
    uint32_t gen_stop;/* atomic */
    int      ok;
} Threads;

static void ingest_yield(void *ctx) { (void)ctx; os_yield(); }

static void *ingest_main(void *arg)
{
    Threads *t = arg;
    unsigned char *buf = malloc(RECORD_SIZE_MAX);
    int poll = 0;
    /* real time per simulated ms: under ThreadSanitizer frames are slow, so
     * give the test thread more of them while the data grows */
    uint32_t pace_ms = g_threads_only ? 5u : 1u;
    while (poll < 400 && stream_step(t->f, poll, 3, ingest_yield, NULL, buf)) {
        poll++;
        os_sleep_ms(pace_ms);
    }
    free(buf);
    t->ok = poll > 190;
    atomic_store_release_u32(&t->done, 1u);
    return NULL;
}

static void *symbols_main(void *arg)
{
    Threads *t = arg;
    while (!atomic_load_acquire_u32(&t->gen_stop)) {
        atomic_store_release_u64(&g_gen, atomic_load_acquire_u64(&g_gen) + 1u);
        for (int i = 0; i < 50; i++)
            os_yield();
    }
    return NULL;
}

static void notify_cb(void *user)
{
    uint32_t *n = user;
    __atomic_fetch_add(n, 1u, __ATOMIC_RELAXED);
}

static int check_timeline(const AggTimeline *t)
{
    int bad = 0;
    for (uint32_t i = 0; i < seg_count(&t->lanes); i++) {
        const AggLane *ln = seg_at(&t->lanes, i);
        for (uint32_t k = 1; k < ln->span_count; k++) {
            const AggLaneSpan *a = seg_at(&t->spans, ln->first_span + k - 1u);
            const AggLaneSpan *b = seg_at(&t->spans, ln->first_span + k);
            bad += a->end_ns != b->start_ns || b->end_ns <= b->start_ns;
        }
    }
    return bad;
}

static void test_threads(void)
{
    g_gen = 1;
    g_cache_gen = 40;   /* the cache resolves while the test runs */
    Stream *f = malloc(sizeof *f);
    CHECK(f && stream_init(f, 10000));
    Threads th = { f, 0, 0, 0 };
    uint32_t notified = 0;
    AggLive *live[4];
    for (int k = 0; k < 4; k++) {
        live[k] = agg_live_create((AggLiveKind)k, &f->s, &fw_resolver, notify_cb, &notified);
        CHECK(live[k] != NULL);
    }
    static const uint32_t procs[] = { 0 };
    SessionQuery qs[6];
    qs[0] = base_query(QUERY_ON_CPU);
    qs[1] = base_query(QUERY_WAITING);
    qs[2] = base_query(QUERY_ON_CPU);
    qs[2].flags = QUERY_HIDE_SYSTEM | QUERY_FOLD_STUBS;
    qs[3] = base_query(QUERY_ON_CPU);
    qs[3].start_ns = FAKE_T0_NS + MS(20);
    qs[3].end_ns = FAKE_T0_NS + MS(80);
    qs[3].processes = procs;
    qs[3].process_count = 1;
    qs[4] = base_query(QUERY_WAITING);
    qs[4].flags = QUERY_COLLAPSE_SYSTEM;
    qs[4].search = "wait";
    qs[4].search_len = 4;
    qs[5] = base_query(QUERY_ON_CPU);
    qs[5].flags = QUERY_INLINED;

    OsThread ti, ts;
    CHECK(os_thread_start(&ti, ingest_main, &th));
    CHECK(os_thread_start(&ts, symbols_main, &th));
    uint32_t frames = 0, changes = 0, seen[4] = { 0, 0, 0, 0 };
    int bad = 0;
    for (;;) {
        bool last = atomic_load_acquire_u32(&th.done) != 0;
        if (frames % 3 == 0) {
            const SessionQuery *q = &qs[(frames / 3) % 6];
            for (int k = 0; k < 4; k++)
                agg_live_set_query(live[k], q);
            changes++;
        }
        SessionSnapshot snap;
        session_snapshot(&f->s, &snap);
        agg_live_set_window(live[3], FAKE_T0_NS, snap.time_ns > FAKE_T0_NS ? snap.time_ns : FAKE_T0_NS + 1u,
                            100u + frames % 50u);
        const AggProfile *p = agg_live_frame(live[0], &snap, &fw_resolver);
        const AggWaits *w = agg_live_frame(live[1], &snap, &fw_resolver);
        const AggChart *c = agg_live_frame(live[2], &snap, &fw_resolver);
        const AggTimeline *t = agg_live_frame(live[3], &snap, &fw_resolver);
        int b[4] = { 0, 0, 0, 0 };
        if (p) {
            seen[0]++;
            b[0] = tree_sums(&p->tree);
        }
        if (w) {
            seen[1]++;
            b[1] = tree_sums(&w->tree);
        }
        if (c) {
            seen[2]++;
            for (uint32_t i = 0; i < seg_count(&c->spans); i++)
                b[2] += ((const AggChartSpan *)seg_at(&c->spans, i))->end_ns <
                        ((const AggChartSpan *)seg_at(&c->spans, i))->start_ns;
        }
        if (t) {
            seen[3]++;
            b[3] = check_timeline(t);
        }
        if (b[0] + b[1] + b[2] + b[3]) {
            fprintf(stderr, "  frame %u: profile %d waits %d chart %d timeline %d\n", frames, b[0], b[1], b[2], b[3]);
            bad += b[0] + b[1] + b[2] + b[3];
        }
        frames++;
        if (last)
            break;
        os_yield();
    }
    os_thread_join(&ti);
    atomic_store_release_u32(&th.gen_stop, 1u);
    os_thread_join(&ts);
    CHECK(th.ok);
    CHECK(bad == 0);
    CHECK(seen[0] > 0 && seen[1] > 0 && seen[2] > 0 && seen[3] > 0);

    /* settle on one query: the result equals a full build */
    if (atomic_load_acquire_u64(&g_gen) < g_cache_gen)
        atomic_store_release_u64(&g_gen, g_cache_gen);
    SessionSnapshot snap;
    session_snapshot(&f->s, &snap);
    for (int k = 0; k < 4; k++)
        agg_live_set_query(live[k], &qs[0]);
    const AggProfile *p = NULL;
    for (int i = 0; i < 5; i++) /* the generation no longer moves: at most a rebuild or two */
        p = settle(live[0], &snap, &fw_resolver);
    CHECK(p && p->h.serial == agg_live_serial(live[0]));
    if (p) {
        AggProfile *full = agg_profile_create(&qs[0], 1);
        agg_profile_fold(full, &f->s, &snap, &fw_resolver, NULL);
        CHECK(profile_cmp(p, full) == 0);
        CHECK(!has_provisional(p));
        agg_profile_release(full);
    }
    CHECK(__atomic_load_n(&notified, __ATOMIC_RELAXED) > 0);
    printf("agg_live threads: %u frames, %u query changes, builds %llu/%llu/%llu/%llu, generation %llu\n",
           frames, changes, (unsigned long long)agg_live_builds(live[0]),
           (unsigned long long)agg_live_builds(live[1]), (unsigned long long)agg_live_builds(live[2]),
           (unsigned long long)agg_live_builds(live[3]), (unsigned long long)atomic_load_acquire_u64(&g_gen));
    /* after a drop (clear step 1) nothing may read the session: neither a new
     * window nor a frame starts a build */
    for (int k = 0; k < 4; k++)
        agg_live_drop(live[k]);
    agg_live_set_window(live[3], FAKE_T0_NS, snap.time_ns, 200);
    CHECK(!agg_live_busy(live[3]));
    for (int k = 0; k < 4; k++) {
        CHECK(agg_live_frame(live[k], &snap, &fw_resolver) == NULL);
        CHECK(!agg_live_busy(live[k]));
    }
    agg_live_rebuild(live[3]);
    CHECK(settle(live[3], &snap, &fw_resolver) != NULL);
    for (int k = 0; k < 4; k++)
        agg_live_destroy(live[k]);
    stream_release(f);
    free(f);
}

/* -------------------------------------------------------- 5. source */

/* The AggSource through an AggLive, on random stacks while part of B resolves
 * (g_cache_gen) and the selected function changes: after every batch the
 * frame's result, once the worker has caught up, equals a full build at that
 * snapshot with the symbols of that moment. */
static void test_source_live(void)
{
    g_gen = 1;
    g_cache_gen = 4;   /* B 0x2000.. is provisional for the first batches */
    rnd_state = 31337;
    Hand *h = malloc(sizeof *h);
    hand_init(h);
    SessionQuery q[NQ];
    hand_queries(q, MS(600));
    AggLive *l = agg_live_create(AGG_LIVE_SOURCE, &h->s, &r_resolver, NULL, NULL);
    AggLive *lp = agg_live_create(AGG_LIVE_PROFILE, &h->s, &r_resolver, NULL, NULL);
    CHECK(l && lp);
    if (!l || !lp) {
        agg_live_destroy(l);
        agg_live_destroy(lp);
        hand_release(h);
        free(h);
        return;
    }
    SessionSnapshot snap;
    session_snapshot(&h->s, &snap);
    agg_live_set_query(l, &q[0]);
    agg_live_set_query(lp, &q[0]);
    CHECK(settle(l, &snap, &r_resolver) == NULL && !agg_live_busy(l)); /* no function: nothing built */
    CHECK(agg_live_builds(l) == 0);
    /* not a source live: ignored */
    agg_live_set_func(lp, &k_rand_funcs[0]);

    int bad = 0;
    uint32_t compared = 0, func = 4, qi = 0;
    agg_live_set_func(l, &k_rand_funcs[func]);
    for (int round = 0; round < 48; round++) {
        if (round % 6 == 5) /* symbols arrive now and then: the provisional part resolves at 4 */
            atomic_store_release_u64(&g_gen, atomic_load_acquire_u64(&g_gen) + 1u);
        if (round % 8 == 7) { /* another function; sometimes twice in a frame, or the same again */
            func = (func + 1u) % NRF;
            agg_live_set_func(l, &k_rand_funcs[(func + 2u) % NRF]);
            agg_live_set_func(l, &k_rand_funcs[func]);
            agg_live_set_func(l, &k_rand_funcs[func]);
        }
        if (round % 12 == 11) {
            qi = (qi + 1u) % NQ;
            agg_live_set_query(l, &q[qi]);
            agg_live_set_query(lp, &q[qi]);
        }
        hand_events(h, 1 + rnd(80));
        hand_publish(h);
        session_snapshot(&h->s, &snap);
        const AggSource *src = NULL;
        const AggProfile *p = NULL;
        for (int i = 0; i < 4; i++) { /* a frame folds; a rebuild needs another frame or two */
            src = settle(l, &snap, &r_resolver);
            p = settle(lp, &snap, &r_resolver);
        }
        CHECK(src && p);
        if (!src || !p)
            break;
        CHECK(src->h.serial == agg_live_serial(l));
        CHECK(memcmp(&src->func, &k_rand_funcs[func], sizeof src->func) == 0);
        AggSource *full = agg_source_create(&src->h.query, 1, &src->func);
        agg_source_fold(full, &h->s, &snap, &r_resolver, NULL);
        int d = source_cmp(src, full) + source_vs_profile(src, p, 0x100);
        if (d)
            fprintf(stderr, "  source live round %d: %d differences\n", round, d);
        bad += d;
        agg_source_release(full);
        compared++;
    }
    CHECK(bad == 0 && compared == 48);
    CHECK(atomic_load_acquire_u64(&g_gen) >= g_cache_gen);

    /* clearing the function: the result goes and nothing is built */
    uint64_t b0 = agg_live_builds(l);
    agg_live_set_func(l, NULL);
    CHECK(agg_live_current(l) == NULL);
    CHECK(settle(l, &snap, &r_resolver) == NULL && agg_live_builds(l) == b0);
    /* while dropped a new function is kept but not built; rebuild builds it */
    agg_live_set_func(l, &k_rand_funcs[0]);
    settle(l, &snap, &r_resolver);
    agg_live_drop(l);
    b0 = agg_live_builds(l);
    agg_live_set_func(l, &k_rand_funcs[2]);
    CHECK(!agg_live_busy(l) && agg_live_frame(l, &snap, &r_resolver) == NULL && agg_live_builds(l) == b0);
    agg_live_rebuild(l);
    const AggSource *src = settle(l, &snap, &r_resolver);
    CHECK(src && memcmp(&src->func, &k_rand_funcs[2], sizeof src->func) == 0 && agg_live_builds(l) == b0 + 1u);
    printf("agg_live source: %u rounds compared, %llu builds, %d differences\n", compared,
           (unsigned long long)agg_live_builds(l), bad);
    agg_live_destroy(l);
    agg_live_destroy(lp);
    hand_release(h);
    free(h);
}

/* The selected function changes every frame (and the query now and then)
 * while the stream is ingested and the symbol generation moves: run under
 * ThreadSanitizer by agg_live_tsan. Results must always be for the function
 * set, internally consistent, and at the end equal a full build. */
static void test_source_threads(void)
{
    g_gen = 1;
    g_cache_gen = 40;
    Stream *f = malloc(sizeof *f);
    CHECK(f && stream_init(f, 10000));
    Threads th = { f, 0, 0, 0 };
    uint32_t notified = 0;
    AggLive *l = agg_live_create(AGG_LIVE_SOURCE, &f->s, &fw_resolver, notify_cb, &notified);
    CHECK(l != NULL);
    if (!l) {
        stream_release(f);
        free(f);
        return;
    }
    SessionQuery qs[3];
    qs[0] = base_query(QUERY_ON_CPU);
    qs[1] = base_query(QUERY_WAITING);
    qs[2] = base_query(QUERY_ON_CPU);
    qs[2].flags = QUERY_HIDE_SYSTEM | QUERY_FOLD_STUBS | QUERY_INLINED;
    agg_live_set_query(l, &qs[0]);
    OsThread ti, ts;
    CHECK(os_thread_start(&ti, ingest_main, &th));
    CHECK(os_thread_start(&ts, symbols_main, &th));
    uint32_t frames = 0, seen = 0, changes = 0;
    int bad = 0;
    AggFuncKey cur;
    bool have = false;
    for (;;) {
        bool last = atomic_load_acquire_u32(&th.done) != 0;
        uint32_t pick = frames % (uint32_t)(NSF + 1);
        if (pick == (uint32_t)NSF) {
            agg_live_set_func(l, NULL);
            have = false;
        } else {
            cur = fake_key(k_src_funcs[pick]);
            agg_live_set_func(l, &cur);
            have = true;
        }
        changes++;
        if (frames % 7 == 0)
            agg_live_set_query(l, &qs[(frames / 7) % 3]);
        SessionSnapshot snap;
        session_snapshot(&f->s, &snap);
        const AggSource *src = agg_live_frame(l, &snap, &fw_resolver);
        if (src) {
            seen++;
            bad += !have || memcmp(&src->func, &cur, sizeof cur) != 0;
            uint64_t hs = 0;
            for (uint32_t i = 0; i < seg_count(&src->hits); i++) {
                const AggAddrHit *h = seg_at(&src->hits, i);
                hs += h->self_ns;
                bad += h->self_samples > h->total_samples || h->total_samples > src->total_samples;
            }
            bad += hs > src->self_ns || src->self_samples > src->total_samples;
        }
        /* hold a function for a few frames sometimes, so builds can finish */
        if (frames % 16 < 4)
            for (int i = 0; i < 3 && !last; i++) {
                os_yield();
                session_snapshot(&f->s, &snap);
                src = agg_live_frame(l, &snap, &fw_resolver);
                if (src) {
                    seen++;
                    bad += !have || memcmp(&src->func, &cur, sizeof cur) != 0;
                }
            }
        frames++;
        if (last)
            break;
        os_yield();
    }
    os_thread_join(&ti);
    atomic_store_release_u32(&th.gen_stop, 1u);
    os_thread_join(&ts);
    CHECK(th.ok);
    CHECK(bad == 0);

    if (atomic_load_acquire_u64(&g_gen) < g_cache_gen)
        atomic_store_release_u64(&g_gen, g_cache_gen);
    SessionSnapshot snap;
    session_snapshot(&f->s, &snap);
    agg_live_set_query(l, &qs[0]);
    cur = fake_key(FAKE_FUNC_PSYNCH_CVWAIT);
    agg_live_set_func(l, &cur);
    agg_live_set_query(l, &qs[1]);
    const AggSource *src = NULL;
    for (int i = 0; i < 5; i++)
        src = settle(l, &snap, &fw_resolver);
    CHECK(src && src->h.serial == agg_live_serial(l) && seg_count(&src->hits) > 0);
    if (src) {
        AggSource *full = agg_source_create(&qs[1], 1, &cur);
        agg_source_fold(full, &f->s, &snap, &fw_resolver, NULL);
        CHECK(source_cmp(src, full) == 0);
        agg_source_release(full);
    }
    printf("agg_live source threads: %u frames, %u function changes, %u results seen, %llu builds\n", frames,
           changes, seen, (unsigned long long)agg_live_builds(l));
    agg_live_drop(l);
    agg_live_destroy(l);
    stream_release(f);
    free(f);
}

int test_agg_live(void)
{
    failures = 0;
    if (!g_threads_only) { /* single-threaded; slow under ThreadSanitizer (arena unmaps) */
        test_stream_incremental();
        test_random_incremental();
    }
    test_generation();
    test_leaf_race();
    test_threads();
    if (!g_threads_only)
        test_source_live();
    test_source_threads();
    g_gen = 1;
    g_cache_gen = 1;
    return failures;
}

#ifdef AGG_LIVE_TEST_MAIN
int main(void)
{
#ifdef _WIN32
    _putenv_s("PROFILER_FAKE_TOP_RATE", ""); /* the goldens assume no clamp */
#else
    unsetenv("PROFILER_FAKE_TOP_RATE");
#endif
    g_threads_only = getenv("AGL_ALL") == NULL;
    int f = test_agg_live();
    if (f) fprintf(stderr, "%d check(s) failed\n", f);
    else printf("agg_live: all checks passed\n");
    return f != 0;
}
#endif
