/* AggProfile (src/session/aggregate_tree.c): call tree, functions, edges and
 * the inverted tree, on the fake backend's stream and on a hand-built session
 * with recursion. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "capture/backend.h"
#include "capture/fake/fake_backend.h"
#include "capture/fake/fake_modules.h"
#include "session/ingest.h"

/* The fake backend only checks that LaunchSpec.user is set. */
static const OsUser zero_user;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define MS(n) ((uint64_t)(n) * 1000000ull)

/* ------------------------------------------------------ fake symbols */

typedef struct {
    Symbols  base;
    char     keys[32][64];
    uint32_t count;
} AtSyms;

static SymModule at_add_module(Symbols *s, const SymModuleDesc *d)
{
    AtSyms *f = (AtSyms *)s;
    char key[64];
    snprintf(key, sizeof key, "%.*s", (int)d->path_len, d->path);
    for (uint32_t i = 0; i < f->count; i++)
        if (strcmp(f->keys[i], key) == 0)
            return i + 1u;
    if (f->count >= 32)
        return 0;
    strcpy(f->keys[f->count], key);
    return ++f->count;
}

static const SymbolsOps at_ops = { .add_module = at_add_module };

/* Function keys: module = FakeModuleId + 1 of the image, start = offset. */
static uint32_t at_frames(void *ctx, const AggFrameRef *fr, uint32_t flags, AggFuncKey *out, uint32_t max)
{
    const AtSyms *f = ctx;
    (void)max;
    memset(out, 0, sizeof *out);
    FakeModuleId m = FAKE_MOD_COUNT;
    if (fr->module >= 1 && fr->module <= f->count)
        m = fake_module_by_path(f->keys[fr->module - 1], strlen(f->keys[fr->module - 1]));
    if (m != FAKE_MOD_COUNT) {
        uint64_t abs = fake_modules[m].base + fr->offset - ((flags & AGG_RESOLVE_RETURN) ? 1u : 0u);
        FakeFuncId fn = fake_func_find(m, abs);
        if (m == FAKE_MOD_CACHE) {
            FakeModuleId inside[3] = { FAKE_MOD_SYSTEM, FAKE_MOD_PTHREAD, FAKE_MOD_LIBM };
            for (int i = 0; i < 3 && fn == FAKE_FUNC_COUNT; i++) {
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

static bool at_is_system(void *ctx, SymModule m) { (void)ctx; (void)m; return false; }
static uint64_t at_generation(void *ctx) { (void)ctx; return 1; }

static bool at_name_matches(void *ctx, const AggFuncKey *k, const char *text, uint32_t len)
{
    (void)ctx;
    for (int i = 0; i < FAKE_FUNC_COUNT; i++)
        if (k->module == fake_funcs[i].module + 1u && k->start == fake_funcs[i].offset)
        {
            size_t nl = strlen(fake_funcs[i].name);
            for (size_t o = 0; o + len <= nl; o++)
                if (memcmp(fake_funcs[i].name + o, text, len) == 0)
                    return true;
            return false;
        }
    return false;
}

/* ------------------------------------------------------ stream fixture */

typedef struct {
    Session s;
    AtSyms  syms;
} Fixture;

static uint32_t at_process_name(void *user, uint32_t pid, char *buf, uint32_t cap)
{
    (void)user;
    if (pid != FAKE_PID_OTHER || cap < 5)
        return 0;
    memcpy(buf, "other", 5);
    return 5;
}

static bool load_stream(Fixture *f)
{
    memset(f, 0, sizeof *f);
    f->syms.base.ops = &at_ops;
    SessionEnv env;
    memset(&env, 0, sizeof env);
    env.symbols = &f->syms.base;
    env.capture_id = 1;
    env.process_name = at_process_name;
    if (!session_init(&f->s, (size_t)256 << 20, &env))
        return false;
    BackendStatus st;
    Backend *b = backend_create_fake(&st);
    if (!b)
        return false;
    static const char *argv[] = { "/fake/bin/target", NULL };
    static const char *envp[] = { NULL };
    CaptureConfig cfg = { 1000, CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN, NULL };
    LaunchSpec ls = { "/fake/bin/target", argv, envp, "/", &zero_user };
    uint32_t pid = 0;
    if (b->ops->launch(b, &cfg, &ls, &pid) != BACKEND_OK) {
        b->ops->destroy(b);
        return false;
    }
    unsigned char *buf = malloc(RECORD_SIZE_MAX);
    bool ok = true;
    for (int i = 0; i < 5000 && ok; i++) {
        size_t n = 0;
        if (b->ops->poll(b, buf, RECORD_SIZE_MAX, &n, 10) != BACKEND_OK)
            break;
        for (size_t off = 0; off < n;) {
            const RecordHeader *h = (const RecordHeader *)(buf + off);
            if (!session_ingest(&f->s, h)) { ok = false; break; }
            off += h->size;
        }
        session_publish(&f->s);
    }
    free(buf);
    b->ops->destroy(b);
    return ok;
}

static uint32_t find_thread(const Session *s, uint64_t tid)
{
    for (uint32_t i = 0; i < s->threads.pending; i++)
        if (session_thread(s, i)->tid == tid)
            return i;
    return SESSION_NONE;
}

static uint32_t find_process(const Session *s, uint32_t pid)
{
    for (uint32_t i = 0; i < s->processes.pending; i++)
        if (session_process(s, i)->pid == pid)
            return i;
    return SESSION_NONE;
}

/* ------------------------------------------------------------ helpers */

typedef struct {
    AggProfile *p;
    AggStatus   status;
} Built;

static Built build(const Session *s, const AggResolver *r, const SessionQuery *q)
{
    Built b;
    SessionSnapshot snap;
    session_snapshot(s, &snap);
    b.p = agg_profile_create(q, 1);
    b.status = AGG_NO_SPACE;
    if (b.p)
        b.status = agg_profile_fold(b.p, s, &snap, r, NULL);
    return b;
}

static uint32_t find_func(const AggProfile *p, FakeFuncId f)
{
    for (uint32_t i = 0; i < seg_count(&p->functions); i++) {
        const AggFunction *fn = seg_at(&p->functions, i);
        if (fn->key.module == fake_funcs[f].module + 1u && fn->key.start == fake_funcs[f].offset &&
            !(fn->key.flags & AGG_FUNC_PROCESS))
            return i;
    }
    return SESSION_NONE;
}

/* total == self + children at every node, children's depth, sibling order */
static int check_tree(const SegArray *tree, uint32_t count)
{
    int failures = 0;
    for (uint32_t i = 0; i < count; i++) {
        const AggTreeNode *n = seg_at(tree, i);
        uint64_t ns = n->self_ns;
        uint32_t cnt = n->self_samples;
        for (uint32_t c = n->first_child; c != SESSION_NONE; c = ((const AggTreeNode *)seg_at(tree, c))->next_sibling) {
            const AggTreeNode *ch = seg_at(tree, c);
            CHECK(ch->parent == i && ch->depth == n->depth + 1u);
            ns += ch->total_ns;
            cnt += ch->total_samples;
        }
        CHECK(n->total_ns == ns && n->total_samples == cnt);
    }
    return failures;
}

static uint64_t rate_ns(void) { return MS(1); } /* the fake stream runs at 1 kHz */

static SessionQuery base_query(uint32_t mode)
{
    SessionQuery q;
    memset(&q, 0, sizeof q);
    q.start_ns = 0;
    q.end_ns = SESSION_TIME_OPEN;
    q.mode = mode;
    return q;
}

static const AggEdge *edge_between(const AggProfile *p, uint32_t caller, uint32_t callee)
{
    const AggFunction *f = seg_at(&p->functions, callee);
    for (uint32_t e = f->first_caller; e != SESSION_NONE; e = ((const AggEdge *)seg_at(&p->edges, e))->next_same_callee) {
        const AggEdge *ed = seg_at(&p->edges, e);
        if (ed->caller == caller)
            return ed;
    }
    return NULL;
}

static void dump(const AggProfile *p)
{
    for (uint32_t i = 0; i < seg_count(&p->tree); i++) {
        const AggTreeNode *n = seg_at(&p->tree, i);
        const char *nm = "?";
        if (n->func != SESSION_NONE) {
            const AggFunction *fn = seg_at(&p->functions, n->func);
            for (int k = 0; k < FAKE_FUNC_COUNT; k++)
                if (fn->key.module == fake_funcs[k].module + 1u && fn->key.start == fake_funcs[k].offset) nm = fake_funcs[k].name;
        }
        fprintf(stderr, "%*s#%u f%d %s total %u self %u\n", (int)n->depth * 2, "", i, (int)n->func, nm, n->total_samples, n->self_samples);
    }
}

/* ------------------------------------------------------ the fake stream */

static int test_stream(void)
{
    int failures = 0;
    Fixture *f = malloc(sizeof *f);
    CHECK(f && load_stream(f));
    if (!f)
        return failures + 1;
    const Session *s = &f->s;
    SessionSnapshot snap;
    session_snapshot(s, &snap);
    AggResolver r = { &f->syms, at_frames, at_is_system, at_name_matches, at_generation, NULL, NULL };

    /* full on-CPU query */
    SessionQuery q = base_query(QUERY_ON_CPU);
    Built b = build(s, &r, &q);
    CHECK(b.p && b.status == AGG_DONE);
    AggProfile *p = b.p;
    uint32_t total = snap.cpu_samples;
    CHECK(total == 190);
    const AggTreeNode *root = seg_at(&p->tree, 0);
    CHECK(root->total_samples == total && root->total_ns == total * rate_ns());
    CHECK(root->self_samples == 0 && root->func == SESSION_NONE && root->parent == SESSION_NONE);
    CHECK(check_tree(&p->tree, seg_count(&p->tree)) == 0);
    if (getenv("AT_DUMP")) dump(p);
    CHECK(((const AggTreeNode *)seg_at(&p->inverted, 0))->total_samples == total);

    /* process level: target and child */
    uint32_t nproc = 0, sum = 0;
    for (uint32_t c = root->first_child; c != SESSION_NONE; c = ((const AggTreeNode *)seg_at(&p->tree, c))->next_sibling) {
        const AggTreeNode *pn = seg_at(&p->tree, c);
        const AggFunction *pf = seg_at(&p->functions, pn->func);
        CHECK(pf->key.flags & AGG_FUNC_PROCESS);
        nproc++;
        sum += pn->total_samples;
    }
    CHECK(nproc == 2 && sum == total);

    /* the 3:1 self-time ratio */
    uint32_t fs = find_func(p, FAKE_FUNC_BURN_SIN), fq = find_func(p, FAKE_FUNC_BURN_SQRT);
    CHECK(fs != SESSION_NONE && fq != SESSION_NONE);
    if (fs != SESSION_NONE && fq != SESSION_NONE) {
        const AggFunction *a = seg_at(&p->functions, fs), *c = seg_at(&p->functions, fq);
        CHECK(a->self_samples == 108 && c->self_samples == 36);
        CHECK(a->self_ns == 3 * c->self_ns && a->self_ns == 108 * rate_ns());
        CHECK(a->total_samples == 108 && a->total_ns == a->self_ns);
        CHECK(a->inverted_node != SESSION_NONE && c->inverted_node != SESSION_NONE);
        const AggTreeNode *in = seg_at(&p->inverted, a->inverted_node);
        CHECK(in->self_samples == 108 && in->total_samples == 108 && in->depth == 1);
        /* callers: one caller carrying all 108 samples; callee side of it */
        uint32_t ncallers = 0;
        uint32_t caller = SESSION_NONE;
        for (uint32_t e = a->first_caller; e != SESSION_NONE; e = ((const AggEdge *)seg_at(&p->edges, e))->next_same_callee) {
            const AggEdge *ed = seg_at(&p->edges, e);
            CHECK(ed->callee == fs && ed->samples == 108 && ed->ns == 108 * rate_ns());
            caller = ed->caller;
            ncallers++;
        }
        CHECK(ncallers == 1 && caller != SESSION_NONE);
        if (caller != SESSION_NONE) {
            const AggFunction *cf = seg_at(&p->functions, caller);
            CHECK(cf->total_samples == 108);
            uint32_t ps = find_func(p, FAKE_FUNC_PTHREAD_START);
            CHECK(ps != SESSION_NONE && edge_between(p, ps, fq) != NULL && edge_between(p, ps, fq)->samples == 36);
            CHECK(ps != SESSION_NONE && edge_between(p, ps, caller) != NULL && edge_between(p, ps, caller)->samples == 108);
            uint32_t ncallee = 0;
            for (uint32_t e = cf->first_callee; e != SESSION_NONE; e = ((const AggEdge *)seg_at(&p->edges, e))->next_same_caller) {
                CHECK(((const AggEdge *)seg_at(&p->edges, e))->caller == caller);
                ncallee++;
            }
            CHECK(ncallee == 1);
        }
    }
    /* every function: total >= self; edges into a function never exceed its total */
    for (uint32_t i = 0; i < seg_count(&p->functions); i++) {
        const AggFunction *fn = seg_at(&p->functions, i);
        CHECK(fn->total_samples >= fn->self_samples && fn->total_ns >= fn->self_ns);
        for (uint32_t e = fn->first_caller; e != SESSION_NONE; e = ((const AggEdge *)seg_at(&p->edges, e))->next_same_callee)
            CHECK(((const AggEdge *)seg_at(&p->edges, e))->samples <= fn->total_samples);
    }
    agg_profile_release(b.p);

    /* a time range: [T0+50 ms, T0+120 ms) */
    SessionQuery qr = base_query(QUERY_ON_CPU);
    qr.start_ns = FAKE_T0_NS + MS(50);
    qr.end_ns = FAKE_T0_NS + MS(120);
    uint32_t expect = 0;
    for (uint32_t i = 0; i < snap.cpu_samples; i++) {
        uint64_t t = session_cpu_sample(s, i)->time_ns;
        if (t >= qr.start_ns && t < qr.end_ns)
            expect++;
    }
    CHECK(expect > 0 && expect < total);
    b = build(s, &r, &qr);
    CHECK(b.p && b.status == AGG_DONE);
    if (b.p) {
        root = seg_at(&b.p->tree, 0);
        CHECK(root->total_samples == expect && root->total_ns == expect * rate_ns());
        CHECK(check_tree(&b.p->tree, seg_count(&b.p->tree)) == 0);
    }
    agg_profile_release(b.p);

    /* a thread filter: the callback thread */
    uint32_t cb = find_thread(s, FAKE_TID_CALLBACK);
    CHECK(cb != SESSION_NONE);
    SessionQuery qt = base_query(QUERY_ON_CPU);
    qt.threads = &cb;
    qt.thread_count = 1;
    b = build(s, &r, &qt);
    CHECK(b.p && b.status == AGG_DONE);
    if (b.p) {
        root = seg_at(&b.p->tree, 0);
        CHECK(root->total_samples == 144);
        CHECK(((const AggTreeNode *)seg_at(&b.p->tree, root->first_child))->next_sibling == SESSION_NONE);
        uint32_t k = find_func(b.p, FAKE_FUNC_BURN_SIN);
        CHECK(k != SESSION_NONE && ((const AggFunction *)seg_at(&b.p->functions, k))->self_samples == 108);
        CHECK(find_func(b.p, FAKE_FUNC_CHILD_WORK) == SESSION_NONE);
    }
    agg_profile_release(b.p);

    /* a process filter: the child */
    uint32_t pc = find_process(s, FAKE_PID_CHILD);
    SessionQuery qp = base_query(QUERY_ON_CPU);
    qp.processes = &pc;
    qp.process_count = 1;
    b = build(s, &r, &qp);
    CHECK(b.p && b.status == AGG_DONE);
    if (b.p) {
        root = seg_at(&b.p->tree, 0);
        CHECK(root->total_samples == FAKE_N_CHILD_SAMPLES);
        CHECK(find_func(b.p, FAKE_FUNC_BURN_SIN) == SESSION_NONE);
    }
    agg_profile_release(b.p);

    /* a module filter (libm is never in a stack) and a name search */
    SymModule mods[1] = { FAKE_MOD_LIBM + 1u };
    SessionQuery qm = base_query(QUERY_ON_CPU);
    qm.modules = mods;
    qm.module_count = 1;
    b = build(s, &r, &qm);
    CHECK(b.p && b.status == AGG_DONE && seg_count(&b.p->tree) == 1);
    agg_profile_release(b.p);
    SessionQuery qn = base_query(QUERY_ON_CPU);
    qn.search = "burn_sq";
    qn.search_len = 7;
    b = build(s, &r, &qn);
    CHECK(b.p && b.status == AGG_DONE);
    if (b.p) {
        CHECK(((const AggTreeNode *)seg_at(&b.p->tree, 0))->total_samples == 36);
        CHECK(find_func(b.p, FAKE_FUNC_BURN_SIN) == SESSION_NONE);
    }
    agg_profile_release(b.p);

    /* waiting: each wait counts once, weighted by its overlap */
    SessionQuery qw = base_query(QUERY_WAITING);
    uint32_t nw = 0;
    uint64_t sumw = 0;
    for (uint32_t i = 0; i < snap.wait_samples; i++) {
        const SessionWaitSample *w = session_wait_sample(s, i);
        nw++;
        if (!(w->flags & SAMPLE_WAIT_UNKNOWN))
            sumw += w->wait_ns;
    }
    CHECK(nw == FAKE_N_WAIT_SAMPLES);
    b = build(s, &r, &qw);
    CHECK(b.p && b.status == AGG_DONE);
    if (b.p) {
        root = seg_at(&b.p->tree, 0);
        CHECK(root->total_samples == nw && root->total_ns == sumw && sumw > 0);
        CHECK(check_tree(&b.p->tree, seg_count(&b.p->tree)) == 0);
        uint32_t k = find_func(b.p, FAKE_FUNC_PSYNCH_CVWAIT);
        CHECK(k != SESSION_NONE && ((const AggFunction *)seg_at(&b.p->functions, k))->self_samples == 36);
        k = find_func(b.p, FAKE_FUNC_NANOSLEEP_WAIT);
        CHECK(k != SESSION_NONE && ((const AggFunction *)seg_at(&b.p->functions, k))->self_samples == 35);
    }
    agg_profile_release(b.p);

    qw.start_ns = FAKE_T0_NS + MS(60);
    qw.end_ns = FAKE_T0_NS + MS(90);
    uint32_t cnt = 0;
    uint64_t ov = 0;
    for (uint32_t i = 0; i < snap.wait_samples; i++) {
        const SessionWaitSample *w = session_wait_sample(s, i);
        if (w->flags & SAMPLE_WAIT_UNKNOWN) {
            if (w->time_ns >= qw.start_ns && w->time_ns < qw.end_ns)
                cnt++;
            continue;
        }
        uint64_t bg = w->time_ns - w->wait_ns, e = w->time_ns;
        if (bg < qw.start_ns) bg = qw.start_ns;
        if (e > qw.end_ns) e = qw.end_ns;
        if (e > bg) {
            cnt++;
            ov += e - bg;
        }
    }
    CHECK(cnt > 0);
    b = build(s, &r, &qw);
    CHECK(b.p && b.status == AGG_DONE);
    if (b.p) {
        root = seg_at(&b.p->tree, 0);
        CHECK(root->total_samples == cnt && root->total_ns == ov);
    }
    agg_profile_release(b.p);

    /* a second fold with nothing new changes nothing; cancel is honoured */
    b = build(s, &r, &q);
    CHECK(b.p && b.status == AGG_DONE);
    if (b.p) {
        uint32_t nf = seg_count(&b.p->functions);
        CHECK(agg_profile_fold(b.p, s, &snap, &r, NULL) == AGG_DONE);
        CHECK(seg_count(&b.p->functions) == nf);
        CHECK(((const AggTreeNode *)seg_at(&b.p->tree, 0))->total_samples == total);
    }
    agg_profile_release(b.p);
    uint64_t latest = 2;
    AggCancel cancel = { &latest, 1 };
    AggProfile *pc2 = agg_profile_create(&q, 1);
    CHECK(pc2 && agg_profile_fold(pc2, s, &snap, &r, &cancel) == AGG_CANCELLED);
    agg_profile_release(pc2);

    session_release(&f->s);
    free(f);
    return failures;
}

/* ------------------------------------------------- recursion, by hand */

static SessionNode *push_node(Session *s, uint64_t addr, uint32_t parent, uint16_t depth, uint16_t flags)
{
    SessionNode *n = seg_push(&s->nodes, &s->tables);
    n->addr = addr;
    n->parent = parent;
    n->module = SESSION_NONE;
    n->process = 0;
    n->depth = depth;
    n->flags = flags;
    return n;
}

static uint32_t frames_unused(void *ctx, const AggFrameRef *fr, uint32_t flags, AggFuncKey *out, uint32_t max)
{
    (void)ctx; (void)fr; (void)flags; (void)out; (void)max;
    return 0;
}

static void push_sample(Session *s, uint32_t node, uint64_t t)
{
    SessionCpuSample *c = seg_push(&s->cpu_samples, &s->data);
    c->time_ns = t;
    c->node = node;
    c->thread = 0;
}

static int test_recursion(void)
{
    int failures = 0;
    Session s;
    memset(&s, 0, sizeof s);
    arena_init(&s.tables, (size_t)64 << 20);
    arena_init(&s.data, (size_t)64 << 20);
    seg_init(&s.processes, sizeof(SessionProcess), 2);
    seg_init(&s.threads, sizeof(SessionThread), 2);
    seg_init(&s.nodes, sizeof(SessionNode), 4);
    seg_init(&s.cpu_samples, sizeof(SessionCpuSample), 4);
    seg_init(&s.marks, sizeof(SessionMark), 2);
    SessionProcess *pr = seg_push(&s.processes, &s.tables);
    pr->pid = 7;
    seg_init(&pr->map_changes, sizeof(SessionMapChange), 2);
    SessionThread *th = seg_push(&s.threads, &s.tables);
    th->tid = 70;
    seg_init(&th->transitions, sizeof(SessionTransition), 2);
    SessionMark *mk = seg_push(&s.marks, &s.data);
    mk->time_ns = 1;
    mk->kind = SESSION_MARK_STARTED;
    mk->value = 1000;

    /* stack: process, A, B, A, A  (A is recursive; a sample ends in the last A) */
    push_node(&s, 0, SESSION_NONE, 0, SESSION_NODE_ROOT);
    push_node(&s, 0x1000, 0, 1, SESSION_NODE_RETURN);
    push_node(&s, 0x2000, 1, 2, SESSION_NODE_RETURN);
    push_node(&s, 0x1000, 2, 3, SESSION_NODE_RETURN);
    push_node(&s, 0x1000, 3, 4, 0);
    for (int i = 0; i < 3; i++)
        push_sample(&s, 4, 1000 + (uint64_t)i * 1000);   /* leaf A, under A, B, A */
    push_sample(&s, 2, 5000);                           /* leaf B */
    push_sample(&s, 0, 6000);                           /* no frames: the process root */
    seg_publish(&s.processes);
    seg_publish(&s.threads);
    seg_publish(&s.nodes);
    seg_publish(&s.cpu_samples);
    seg_publish(&s.marks);
    atomic_store_release_u64(&s.published_ns, 100000);

    AggResolver r = { NULL, frames_unused, NULL, NULL, NULL, NULL, NULL };
    SessionQuery q = base_query(QUERY_ON_CPU);
    Built b = build(&s, &r, &q);
    CHECK(b.p && b.status == AGG_DONE);
    if (b.p) {
        AggProfile *p = b.p;
        const AggTreeNode *root = seg_at(&p->tree, 0);
        CHECK(root->total_samples == 5 && root->total_ns == 5 * MS(1));
        CHECK(check_tree(&p->tree, seg_count(&p->tree)) == 0);
        /* tree: root, process, A, B, A, A, so the recursion has its own nodes */
        CHECK(seg_count(&p->tree) == 6);
        /* functions: process, A, B */
        CHECK(seg_count(&p->functions) == 3);
        uint32_t fa = SESSION_NONE, fb = SESSION_NONE, fp = SESSION_NONE;
        for (uint32_t i = 0; i < 3; i++) {
            const AggFunction *fn = seg_at(&p->functions, i);
            if (fn->key.flags & AGG_FUNC_PROCESS) fp = i;
            else if (fn->key.start == 0x1000) fa = i;
            else if (fn->key.start == 0x2000) fb = i;
        }
        CHECK(fa != SESSION_NONE && fb != SESSION_NONE && fp != SESSION_NONE);
        if (fa != SESSION_NONE && fb != SESSION_NONE && fp != SESSION_NONE) {
            const AggFunction *a = seg_at(&p->functions, fa), *bf = seg_at(&p->functions, fb);
            const AggFunction *pf = seg_at(&p->functions, fp);
            /* A is on the stack of 4 samples, three times deep in 3 of them: counted once each */
            CHECK(a->total_samples == 4 && a->total_ns == 4 * MS(1));
            CHECK(a->self_samples == 3);
            CHECK(bf->total_samples == 4 && bf->self_samples == 1);
            CHECK(pf->total_samples == 5 && pf->self_samples == 1);
            CHECK(edge_between(p, fa, fa) && edge_between(p, fa, fa)->samples == 3);
            CHECK(edge_between(p, fa, fb) && edge_between(p, fa, fb)->samples == 4);
            CHECK(edge_between(p, fb, fa) && edge_between(p, fb, fa)->samples == 3);
            CHECK(edge_between(p, fp, fa) && edge_between(p, fp, fa)->samples == 4);
            CHECK(edge_between(p, fb, fb) == NULL);
            /* inverted: leaf A (3) -> caller A (3) -> B (3) -> A (3) -> process (3) */
            const AggTreeNode *in = seg_at(&p->inverted, a->inverted_node);
            CHECK(in->self_samples == 3 && in->total_samples == 3 && in->func == fa);
            CHECK(((const AggTreeNode *)seg_at(&p->inverted, 0))->total_samples == 5);
        }
    }
    agg_profile_release(b.p);
    arena_release(&s.tables);
    arena_release(&s.data);
    return failures;
}

int test_aggregate_tree(void)
{
    int failures = 0;
    failures += test_stream();
    failures += test_recursion();
    return failures;
}
