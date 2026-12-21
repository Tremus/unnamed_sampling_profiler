/* Filters of AggProfile (T2f): hide and collapse system libraries, fold import
 * stubs, name search, on a hand-built session and a table resolver. */
#include <stdio.h>
#include <string.h>

#include "session/session.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define MS(n) ((uint64_t)(n) * 1000000ull)

/* modules: 1 user (a.out), 2 and 3 system libraries */
#define M_USER 1u
#define M_SYSA 2u
#define M_SYSB 3u

typedef struct { uint32_t module; uint64_t start; const char *name; } FFunc;

static const FFunc ff_funcs[] = {
    { M_USER, 0x100, "main" },
    { M_USER, 0x200, "work" },
    { M_USER, 0x300, "cb" },
    { M_USER, 0x900, "DYLD-STUB$$sin" },
    { M_SYSA, 0x1000, "sysA" },
    { M_SYSB, 0x2000, "sysB" },
    { M_SYSA, 0x1100, "sysC" },
    { M_SYSA, 0x5000, "sin" },
};
#define NFUNCS (sizeof ff_funcs / sizeof ff_funcs[0])

static uint32_t ff_frames(void *ctx, const AggFrameRef *fr, uint32_t flags, AggFuncKey *out, uint32_t max)
{
    (void)ctx; (void)max;
    memset(out, 0, sizeof *out);
    out[0].module = fr->module;
    out[0].start = fr->offset;
    if ((flags & AGG_RESOLVE_STUBS) && fr->module == M_USER && fr->offset == 0x900) {
        out[0].module = M_SYSA;
        out[0].start = 0x5000;
    }
    return 1;
}

static bool ff_is_system(void *ctx, SymModule m) { (void)ctx; return m == M_SYSA || m == M_SYSB; }
static uint64_t ff_generation(void *ctx) { (void)ctx; return 1; }

static bool ff_name_matches(void *ctx, const AggFuncKey *k, const char *text, uint32_t len)
{
    (void)ctx;
    for (size_t i = 0; i < NFUNCS; i++) {
        if (ff_funcs[i].module != k->module || ff_funcs[i].start != k->start)
            continue;
        size_t nl = strlen(ff_funcs[i].name);
        for (size_t o = 0; o + len <= nl; o++)
            if (memcmp(ff_funcs[i].name + o, text, len) == 0)
                return true;
    }
    return false;
}

static SessionNode *ff_node(Session *s, uint64_t addr, uint32_t parent, uint16_t depth, uint32_t module,
                            uint16_t flags)
{
    SessionNode *n = seg_push(&s->nodes, &s->tables);
    n->addr = addr;
    n->parent = parent;
    n->module = module;
    n->process = 0;
    n->depth = depth;
    n->flags = flags;
    return n;
}

static void ff_sample(Session *s, uint32_t node, uint64_t t)
{
    SessionCpuSample *c = seg_push(&s->cpu_samples, &s->data);
    c->time_ns = t;
    c->node = node;
    c->thread = 0;
}

static const AggTreeNode *tn(const AggProfile *p, uint32_t i) { return seg_at(&p->tree, i); }

/* The child of tree node `parent` whose function is (module, start). */
static uint32_t child_of(const AggProfile *p, uint32_t parent, uint32_t module, uint64_t start)
{
    for (uint32_t c = tn(p, parent)->first_child; c != SESSION_NONE; c = tn(p, c)->next_sibling) {
        const AggFunction *f = seg_at(&p->functions, tn(p, c)->func);
        if (f->key.module == module && f->key.start == start && !(f->key.flags & AGG_FUNC_PROCESS))
            return c;
    }
    return SESSION_NONE;
}

static uint32_t process_node(const AggProfile *p)
{
    return tn(p, 0)->first_child;
}

static int check_tree(const AggProfile *p)
{
    int failures = 0;
    for (uint32_t i = 0; i < seg_count(&p->tree); i++) {
        const AggTreeNode *n = tn(p, i);
        uint64_t ns = n->self_ns;
        uint32_t cnt = n->self_samples;
        for (uint32_t c = n->first_child; c != SESSION_NONE; c = tn(p, c)->next_sibling) {
            ns += tn(p, c)->total_ns;
            cnt += tn(p, c)->total_samples;
        }
        CHECK(n->total_ns == ns && n->total_samples == cnt);
    }
    return failures;
}

static AggProfile *build(const Session *s, const AggResolver *r, uint32_t flags, const char *search,
                         const SymModule *mods, uint32_t nmods, int *failures_out)
{
    int failures = 0;
    SessionQuery q;
    memset(&q, 0, sizeof q);
    q.end_ns = SESSION_TIME_OPEN;
    q.mode = QUERY_ON_CPU;
    q.flags = flags;
    q.search = search;
    q.search_len = search ? (uint32_t)strlen(search) : 0;
    q.modules = mods;
    q.module_count = nmods;
    SessionSnapshot snap;
    session_snapshot(s, &snap);
    AggProfile *p = agg_profile_create(&q, 1);
    CHECK(p && agg_profile_fold(p, s, &snap, r, NULL) == AGG_DONE);
    if (p) {
        failures += check_tree(p);
    }
    *failures_out += failures;
    return p;
}

static void ff_setup(Session *sp, bool shallow_first)
{
    Session s;
    memset(&s, 0, sizeof s);
    arena_init(&s.tables, (size_t)64 << 20);
    arena_init(&s.data, (size_t)64 << 20);
    seg_init(&s.processes, sizeof(SessionProcess), 2);
    seg_init(&s.threads, sizeof(SessionThread), 2);
    seg_init(&s.modules, sizeof(SessionModule), 2);
    seg_init(&s.nodes, sizeof(SessionNode), 4);
    seg_init(&s.cpu_samples, sizeof(SessionCpuSample), 4);
    seg_init(&s.marks, sizeof(SessionMark), 2);
    seg_init(&s.wait_samples, sizeof(SessionWaitSample), 2);
    seg_init(&s.wait_blocks, sizeof(SessionWaitBlock), 2);
    SessionProcess *pr = seg_push(&s.processes, &s.tables);
    pr->pid = 7;
    seg_init(&pr->map_changes, sizeof(SessionMapChange), 2);
    SessionThread *th = seg_push(&s.threads, &s.tables);
    th->tid = 70;
    seg_init(&th->transitions, sizeof(SessionTransition), 2);
    for (uint32_t m = 1; m <= 3; m++) {
        SessionModule *sm = seg_push(&s.modules, &s.tables);
        memset(sm, 0, sizeof *sm);
        sm->unload_ns = SESSION_TIME_OPEN;
        sm->sym = m;
    }
    SessionMark *mk = seg_push(&s.marks, &s.data);
    mk->time_ns = 1;
    mk->kind = SESSION_MARK_STARTED;
    mk->value = 1000;

    /* process > main > work > sysA > sysB > cb > sysC, and work > stub */
    ff_node(&s, 0, SESSION_NONE, 0, SESSION_NONE, SESSION_NODE_ROOT);                    /* 0 */
    ff_node(&s, 0x100, 0, 1, 0, SESSION_NODE_RETURN);                                     /* 1 main */
    ff_node(&s, 0x200, 1, 2, 0, SESSION_NODE_RETURN);                                     /* 2 work */
    ff_node(&s, 0x1000, 2, 3, 1, SESSION_NODE_RETURN);                                    /* 3 sysA */
    ff_node(&s, 0x2000, 3, 4, 2, SESSION_NODE_RETURN);                                    /* 4 sysB */
    ff_node(&s, 0x300, 4, 5, 0, SESSION_NODE_RETURN);                                     /* 5 cb */
    ff_node(&s, 0x1100, 5, 6, 1, 0);                                                      /* 6 sysC */
    ff_node(&s, 0x900, 2, 3, 0, 0);                                                       /* 7 stub */
    if (shallow_first) {
        /* leaf sysA first, so its cached node state is what sysB and deeper nodes build on */
        for (int i = 0; i < 2; i++) ff_sample(&s, 3, 1000 + (uint64_t)i * 1000);
        for (int i = 0; i < 4; i++) ff_sample(&s, 6, 5000 + (uint64_t)i * 1000);
    } else {
        for (int i = 0; i < 4; i++) ff_sample(&s, 6, 1000 + (uint64_t)i * 1000);
        for (int i = 0; i < 2; i++) ff_sample(&s, 3, 5000 + (uint64_t)i * 1000);
    }
    for (int i = 0; i < 3; i++) ff_sample(&s, 7, 8000 + (uint64_t)i * 1000);
    ff_sample(&s, 2, 12000);
    /* waits: 2 ms at sysC (node 6) and 3 ms at the stub (node 7), ending in time order */
    SessionWaitSample *w1 = seg_push(&s.wait_samples, &s.data);
    memset(w1, 0, sizeof *w1);
    w1->time_ns = 20000000; w1->wait_ns = MS(2); w1->node = 6; w1->wakeup = SESSION_NONE;
    SessionWaitSample *w2 = seg_push(&s.wait_samples, &s.data);
    memset(w2, 0, sizeof *w2);
    w2->time_ns = 30000000; w2->wait_ns = MS(3); w2->node = 7; w2->wakeup = SESSION_NONE;
    seg_publish(&s.processes);
    seg_publish(&s.threads);
    seg_publish(&s.modules);
    seg_publish(&s.nodes);
    seg_publish(&s.cpu_samples);
    seg_publish(&s.wait_samples);
    seg_publish(&s.wait_blocks);
    seg_publish(&s.marks);
    atomic_store_release_u64(&s.published_ns, 100000000);
    *sp = s;
}


static AggProfile *build_wait(const Session *s, const AggResolver *r, uint32_t flags, const char *search,
                              int *failures_out)
{
    int failures = 0;
    SessionQuery q;
    memset(&q, 0, sizeof q);
    q.end_ns = SESSION_TIME_OPEN;
    q.mode = QUERY_WAITING;
    q.flags = flags;
    q.search = search;
    q.search_len = search ? (uint32_t)strlen(search) : 0;
    SessionSnapshot snap;
    session_snapshot(s, &snap);
    AggProfile *p = agg_profile_create(&q, 1);
    CHECK(p && agg_profile_fold(p, s, &snap, r, NULL) == AGG_DONE);
    if (p)
        failures += check_tree(p);
    *failures_out += failures;
    return p;
}

/* hide+collapse, waiting mode, a second fold, a NULL resolver hook */
static int ff_more(const Session *s, const AggResolver *r)
{
    int failures = 0;
    AggProfile *p, *p2;
    uint32_t pn, w, c;

    /* both flags: hide wins, so the tree equals the hide-only tree */
    p = build(s, r, QUERY_HIDE_SYSTEM, NULL, NULL, 0, &failures);
    p2 = build(s, r, QUERY_HIDE_SYSTEM | QUERY_COLLAPSE_SYSTEM, NULL, NULL, 0, &failures);
    CHECK(p && p2 && seg_count(&p->tree) == seg_count(&p2->tree));
    if (p && p2 && seg_count(&p->tree) == seg_count(&p2->tree))
        for (uint32_t i = 0; i < seg_count(&p->tree); i++) {
            CHECK(tn(p, i)->self_samples == tn(p2, i)->self_samples);
            CHECK(tn(p, i)->total_samples == tn(p2, i)->total_samples);
        }
    agg_profile_release(p);
    agg_profile_release(p2);

    /* waiting mode: sysC wait (2 ms) and the stub wait (3 ms) */
    p = build_wait(s, r, 0, NULL, &failures);
    CHECK(p && tn(p, 0)->total_samples == 2 && tn(p, 0)->total_ns == MS(5));
    agg_profile_release(p);
    p = build_wait(s, r, QUERY_HIDE_SYSTEM | QUERY_FOLD_STUBS, NULL, &failures);
    if (p) {
        CHECK(tn(p, 0)->total_samples == 2 && tn(p, 0)->total_ns == MS(5));
        pn = process_node(p);
        w = child_of(p, child_of(p, pn, M_USER, 0x100), M_USER, 0x200);
        c = w != SESSION_NONE ? child_of(p, w, M_USER, 0x300) : SESSION_NONE;
        CHECK(c != SESSION_NONE && tn(p, c)->self_ns == MS(2));
        CHECK(w != SESSION_NONE && tn(p, w)->self_ns == MS(3));
    }
    agg_profile_release(p);
    p = build_wait(s, r, QUERY_COLLAPSE_SYSTEM | QUERY_FOLD_STUBS, "sin", &failures);
    CHECK(p && tn(p, 0)->total_samples == 1 && tn(p, 0)->total_ns == MS(3));
    agg_profile_release(p);
    p = build_wait(s, r, QUERY_HIDE_SYSTEM, "sysC", &failures);
    CHECK(p && tn(p, 0)->total_samples == 0);
    agg_profile_release(p);

    /* a second fold over the same profile changes nothing */
    SessionQuery q;
    memset(&q, 0, sizeof q);
    q.end_ns = SESSION_TIME_OPEN;
    q.mode = QUERY_ON_CPU;
    q.flags = QUERY_COLLAPSE_SYSTEM;
    SessionSnapshot snap;
    session_snapshot(s, &snap);
    p = agg_profile_create(&q, 1);
    CHECK(p && agg_profile_fold(p, s, &snap, r, NULL) == AGG_DONE);
    if (p) {
        uint32_t nt = seg_count(&p->tree), nf = seg_count(&p->functions);
        CHECK(agg_profile_fold(p, s, &snap, r, NULL) == AGG_DONE);
        CHECK(seg_count(&p->tree) == nt && seg_count(&p->functions) == nf);
        CHECK(tn(p, 0)->total_samples == 10);
        failures += check_tree(p);
    }
    agg_profile_release(p);

    /* no name source: a search matches every sample; no is_system: hide and collapse do nothing */
    AggResolver bare = *r;
    bare.name_matches = NULL;
    p = build(s, &bare, 0, "zzz", NULL, 0, &failures);
    CHECK(p && tn(p, 0)->total_samples == 10);
    agg_profile_release(p);
    bare = *r;
    bare.is_system = NULL;
    p = build(s, &bare, QUERY_HIDE_SYSTEM | QUERY_COLLAPSE_SYSTEM, NULL, NULL, 0, &failures);
    CHECK(p && seg_count(&p->tree) == 9);
    agg_profile_release(p);
    return failures;
}

static int ff_checks(const Session *s)
{
    int failures = 0;
    AggResolver r = { NULL, ff_frames, ff_is_system, ff_name_matches, ff_generation, NULL, NULL };
    AggProfile *p;
    uint32_t pn, a, b, w, c;

    /* no filter: every frame has a level */
    p = build(s, &r, 0, NULL, NULL, 0, &failures);
    if (p) {
        CHECK(tn(p, 0)->total_samples == 10 && seg_count(&p->tree) == 9);
        pn = process_node(p);
        w = child_of(p, child_of(p, pn, M_USER, 0x100), M_USER, 0x200);
        a = child_of(p, w, M_SYSA, 0x1000);
        b = a != SESSION_NONE ? child_of(p, a, M_SYSB, 0x2000) : SESSION_NONE;
        CHECK(w != SESSION_NONE && a != SESSION_NONE && b != SESSION_NONE);
        CHECK(child_of(p, w, M_USER, 0x900) != SESSION_NONE);
        agg_profile_release(p);
    }

    /* hide: system frames vanish, their time lands on the user caller */
    p = build(s, &r, QUERY_HIDE_SYSTEM, NULL, NULL, 0, &failures);
    if (p) {
        CHECK(tn(p, 0)->total_samples == 10 && tn(p, 0)->total_ns == 10 * MS(1));
        pn = process_node(p);
        w = child_of(p, child_of(p, pn, M_USER, 0x100), M_USER, 0x200);
        c = w != SESSION_NONE ? child_of(p, w, M_USER, 0x300) : SESSION_NONE;
        CHECK(w != SESSION_NONE && c != SESSION_NONE);
        if (w != SESSION_NONE && c != SESSION_NONE) {
            CHECK(child_of(p, w, M_SYSA, 0x1000) == SESSION_NONE);
            CHECK(tn(p, c)->self_samples == 4 && tn(p, c)->first_child == SESSION_NONE);
            /* sysA leaf (2) + work (1); the stub is a user frame without stub folding (3) */
            CHECK(tn(p, w)->self_samples == 3 && tn(p, w)->total_samples == 10);
            CHECK(child_of(p, w, M_USER, 0x900) != SESSION_NONE);
        }
        for (uint32_t i = 0; i < seg_count(&p->functions); i++) {
            const AggFunction *f = seg_at(&p->functions, i);
            CHECK(!(f->key.module == M_SYSA || f->key.module == M_SYSB));
        }
        agg_profile_release(p);
    }

    /* hide with stub folding: the stub's target (libsystem) is hidden too */
    p = build(s, &r, QUERY_HIDE_SYSTEM | QUERY_FOLD_STUBS, NULL, NULL, 0, &failures);
    if (p) {
        pn = process_node(p);
        w = child_of(p, child_of(p, pn, M_USER, 0x100), M_USER, 0x200);
        CHECK(w != SESSION_NONE && tn(p, w)->self_samples == 6 && tn(p, w)->total_samples == 10);
        CHECK(w != SESSION_NONE && child_of(p, w, M_USER, 0x900) == SESSION_NONE);
        agg_profile_release(p);
    }

    /* collapse: the outermost system frame of each run stays */
    p = build(s, &r, QUERY_COLLAPSE_SYSTEM, NULL, NULL, 0, &failures);
    if (p) {
        CHECK(tn(p, 0)->total_samples == 10);
        pn = process_node(p);
        w = child_of(p, child_of(p, pn, M_USER, 0x100), M_USER, 0x200);
        a = w != SESSION_NONE ? child_of(p, w, M_SYSA, 0x1000) : SESSION_NONE;
        CHECK(a != SESSION_NONE);
        if (a != SESSION_NONE) {
            CHECK(tn(p, a)->self_samples == 2 && tn(p, a)->total_samples == 6);
            CHECK(child_of(p, a, M_SYSB, 0x2000) == SESSION_NONE);
            c = child_of(p, a, M_USER, 0x300);
            CHECK(c != SESSION_NONE && tn(p, c)->total_samples == 4);
            /* sysC follows a user frame, so it starts a new run */
            uint32_t sc = c != SESSION_NONE ? child_of(p, c, M_SYSA, 0x1100) : SESSION_NONE;
            CHECK(sc != SESSION_NONE && tn(p, sc)->self_samples == 4);
        }
        agg_profile_release(p);
    }

    /* collapse state survives cached nodes, whatever order samples came in: sysB
     * (under sysA, same run) gets no level, its time is sysA's total, and a search
     * for sysC under collapse still finds the stack through cb */
    p = build(s, &r, QUERY_COLLAPSE_SYSTEM, "sysC", NULL, 0, &failures);
    CHECK(p && tn(p, 0)->total_samples == 4);
    if (p) {
        uint32_t wk = child_of(p, child_of(p, process_node(p), M_USER, 0x100), M_USER, 0x200);
        uint32_t sa = wk != SESSION_NONE ? child_of(p, wk, M_SYSA, 0x1000) : SESSION_NONE;
        CHECK(sa != SESSION_NONE && child_of(p, sa, M_SYSB, 0x2000) == SESSION_NONE);
        CHECK(sa != SESSION_NONE && tn(p, sa)->total_samples == 4 && tn(p, sa)->self_samples == 0);
    }
    agg_profile_release(p);
    p = build(s, &r, QUERY_COLLAPSE_SYSTEM, "sysB", NULL, 0, &failures);
    CHECK(p && tn(p, 0)->total_samples == 0);
    agg_profile_release(p);

    /* stub folding alone: the stub leaf becomes its target */
    p = build(s, &r, QUERY_FOLD_STUBS, NULL, NULL, 0, &failures);
    if (p) {
        pn = process_node(p);
        w = child_of(p, child_of(p, pn, M_USER, 0x100), M_USER, 0x200);
        uint32_t sin = w != SESSION_NONE ? child_of(p, w, M_SYSA, 0x5000) : SESSION_NONE;
        CHECK(sin != SESSION_NONE && tn(p, sin)->self_samples == 3);
        CHECK(w != SESSION_NONE && child_of(p, w, M_USER, 0x900) == SESSION_NONE);
        CHECK(tn(p, 0)->total_samples == 10);
        agg_profile_release(p);
    }

    /* name search: whole samples whose stack has a matching frame */
    p = build(s, &r, 0, "sysB", NULL, 0, &failures);
    CHECK(p && tn(p, 0)->total_samples == 4);
    agg_profile_release(p);
    /* the search sees only frames the tree shows: hidden sysB matches nothing,
     * a collapsed-away sysB neither, but cb does */
    p = build(s, &r, QUERY_HIDE_SYSTEM, "sysB", NULL, 0, &failures);
    CHECK(p && tn(p, 0)->total_samples == 0);
    agg_profile_release(p);
    p = build(s, &r, QUERY_COLLAPSE_SYSTEM, "sysB", NULL, 0, &failures);
    CHECK(p && tn(p, 0)->total_samples == 0);
    agg_profile_release(p);
    p = build(s, &r, QUERY_COLLAPSE_SYSTEM, "sysA", NULL, 0, &failures);
    CHECK(p && tn(p, 0)->total_samples == 6);
    agg_profile_release(p);
    p = build(s, &r, QUERY_HIDE_SYSTEM, "cb", NULL, 0, &failures);
    CHECK(p && tn(p, 0)->total_samples == 4);
    agg_profile_release(p);
    /* a stub is searched by its target when folding, by its own name otherwise */
    p = build(s, &r, QUERY_FOLD_STUBS, "sin", NULL, 0, &failures);
    CHECK(p && tn(p, 0)->total_samples == 3);
    agg_profile_release(p);
    p = build(s, &r, 0, "STUB", NULL, 0, &failures);
    CHECK(p && tn(p, 0)->total_samples == 3);
    agg_profile_release(p);

    /* the module filter looks at the real stack even where the tree hides it */
    SymModule mods[1] = { M_SYSB };
    p = build(s, &r, QUERY_HIDE_SYSTEM, NULL, mods, 1, &failures);
    CHECK(p && tn(p, 0)->total_samples == 4);
    agg_profile_release(p);

    failures += ff_more(s, &r);
    return failures;
}

int test_agg_filters(void)
{
    int failures = 0;
    for (int order = 0; order < 2; order++) {
        Session s;
        ff_setup(&s, order != 0);
        failures += ff_checks(&s);
        arena_release(&s.tables);
        arena_release(&s.data);
    }
    return failures;
}
