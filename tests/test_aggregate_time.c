/* AggWaits, AggChart and AggTimeline (src/session/aggregate_time.c).
 *
 * 1. A hand-built session with a table resolver and a link-register splice:
 *    chart spans and their gaps, wait rows with wakers (thread, interrupt,
 *    unknown, none), the overlap rule, spliced stacks, and a timeline with
 *    merged and mixed spans and the CPU series.
 * 2. The fake backend's stream: the waiter's top stack and its waker, lane
 *    spans against the thread transitions, lane count bounded by the pixel
 *    width, chart span ordering and nesting. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "capture/backend.h"
#include "capture/fake/fake_backend.h"
#include "capture/fake/fake_modules.h"
#include "session/agg_stack.h"
#include "session/ingest.h"

/* The fake backend only checks that LaunchSpec.user is set. */
static const OsUser zero_user;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define MS(n) ((uint64_t)(n) * 1000000ull)

static int failures;

static SessionQuery base_query(uint32_t mode)
{
    SessionQuery q;
    memset(&q, 0, sizeof q);
    q.end_ns = SESSION_TIME_OPEN;
    q.mode = mode;
    return q;
}

static const AggFunction *leaf_func(const SegArray *tree, const SegArray *fns, uint32_t node)
{
    const AggTreeNode *n = seg_at(tree, node);
    return n->func == SESSION_NONE ? NULL : seg_at(fns, n->func);
}

/* ------------------------------------------------------ hand-built */

/* module 1 (exe at 0x10000): main [0x100, 0x200), caller [0x200, 0x300),
 * leaf_fl [0x300, 0x400) frameless, leaf_fr [0x400, 0x500) framed. */
static uint32_t t_frames(void *ctx, const AggFrameRef *f, uint32_t flags, AggFuncKey *out, uint32_t max)
{
    (void)ctx; (void)max;
    memset(out, 0, sizeof *out);
    uint64_t q = f->offset - ((flags & AGG_RESOLVE_RETURN) ? 1u : 0u);
    out->module = f->module;
    if (f->module == 1 && q >= 0x100 && q < 0x500) {
        out->start = q & ~(uint64_t)0xFF;
    } else {
        out->start = f->offset;
        out->reserved = 1;
    }
    return 1;
}
static bool t_leaf_caller(void *ctx, const AggFrameRef *f)
{
    (void)ctx;
    return f->module == 1 && f->offset >= 0x300 && f->offset < 0x400;
}
static uint64_t t_generation(void *ctx) { (void)ctx; return 1; }

static SessionNode *hnode(Session *s, uint64_t addr, uint32_t parent, uint16_t depth, uint32_t module,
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

static void hcpu(Session *s, uint32_t thread, uint32_t node, uint64_t lr, uint64_t t)
{
    SessionCpuSample *c = seg_push(&s->cpu_samples, &s->data);
    c->time_ns = t;
    c->node = node;
    c->lr = lr;
    c->thread = thread;
}

static void hwait(Session *s, uint32_t thread, uint32_t node, uint64_t lr, uint64_t t, uint64_t wait,
                  uint32_t wakeup, uint16_t flags)
{
    SessionWaitSample *w = seg_push(&s->wait_samples, &s->data);
    w->time_ns = t;
    w->wait_ns = wait;
    w->node = node;
    w->lr = lr;
    w->thread = thread;
    w->wakeup = wakeup;
    w->flags = flags;
}

static void htrans(SessionThread *th, Session *s, uint64_t t, uint16_t state)
{
    SessionTransition *x = seg_push(&th->transitions, &s->data);
    x->time_ns = t;
    x->state = state;
    x->cpu = state == SESSION_STATE_RUNNING ? 0u : UINT32_MAX;
}

static void hand_init(Session *s)
{
    memset(s, 0, sizeof *s);
    arena_init(&s->tables, (size_t)64 << 20);
    arena_init(&s->data, (size_t)64 << 20);
    seg_init(&s->strings, sizeof(SessionString), 2);
    seg_init(&s->processes, sizeof(SessionProcess), 2);
    seg_init(&s->threads, sizeof(SessionThread), 2);
    seg_init(&s->modules, sizeof(SessionModule), 2);
    seg_init(&s->nodes, sizeof(SessionNode), 4);
    seg_init(&s->messages, sizeof(SessionMessage), 2);
    seg_init(&s->wakeups, sizeof(SessionWakeup), 2);
    seg_init(&s->wait_samples, sizeof(SessionWaitSample), 4);
    seg_init(&s->wait_blocks, sizeof(SessionWaitBlock), 2);
    seg_init(&s->cpu_samples, sizeof(SessionCpuSample), 4);
    seg_init(&s->marks, sizeof(SessionMark), 2);
    seg_init(&s->lost, sizeof(SessionLost), 2);
}

static void hand_publish(Session *s)
{
    seg_publish(&s->strings); seg_publish(&s->processes); seg_publish(&s->threads);
    seg_publish(&s->modules); seg_publish(&s->nodes); seg_publish(&s->messages);
    seg_publish(&s->wakeups); seg_publish(&s->wait_samples); seg_publish(&s->wait_blocks);
    seg_publish(&s->cpu_samples); seg_publish(&s->marks); seg_publish(&s->lost);
    for (uint32_t i = 0; i < s->threads.pending; i++)
        seg_publish(&((SessionThread *)seg_at(&s->threads, i))->transitions);
    seg_publish(&((SessionProcess *)seg_at(&s->processes, 0))->map_changes);
}

static const AggChartSpan *span_at(const AggChart *c, uint32_t i) { return seg_at(&c->spans, i); }

static void test_chart_hand(const Session *s, const AggResolver *r)
{
    SessionSnapshot snap;
    session_snapshot(s, &snap);
    SessionQuery q = base_query(QUERY_ON_CPU);
    AggChart *ch = agg_chart_create(&q, 1);
    CHECK(ch && agg_chart_fold(ch, s, &snap, r, NULL) == AGG_DONE);
    if (!ch)
        return;
    /* th0: main/caller/leaf_fl (spliced) 1-3 ms, leaf_fr 3 ms, a gap, then main/leaf_fl at 10 ms */
    uint32_t n = seg_count(&ch->spans);
    CHECK(n == 6);
    if (n == 6) {
        const AggChartSpan *m = span_at(ch, 0), *c = span_at(ch, 1), *fl = span_at(ch, 2);
        const AggChartSpan *fr = span_at(ch, 3), *m2 = span_at(ch, 4), *fl2 = span_at(ch, 5);
        CHECK(m->depth == 0 && m->key.start == 0x100 && m->start_ns == MS(1) && m->end_ns == MS(4));
        CHECK(c->depth == 1 && c->key.start == 0x200 && c->start_ns == MS(1) && c->end_ns == MS(4));
        CHECK(fl->depth == 2 && fl->key.start == 0x300 && fl->start_ns == MS(1) && fl->end_ns == MS(3));
        CHECK(fr->depth == 2 && fr->key.start == 0x400 && fr->start_ns == MS(3) && fr->end_ns == MS(4));
        CHECK(m2->depth == 0 && m2->key.start == 0x100 && m2->start_ns == MS(10) && m2->end_ns == MS(11));
        CHECK(fl2->depth == 1 && fl2->key.start == 0x300 && fl2->start_ns == MS(10) && fl2->end_ns == MS(11));
        CHECK(m->thread == 0 && fl2->thread == 0);
    }
    /* a second fold with nothing new changes nothing */
    CHECK(agg_chart_fold(ch, s, &snap, r, NULL) == AGG_DONE && seg_count(&ch->spans) == 6);
    agg_chart_release(ch);

    /* a range that ends inside the first run: the open spans are clipped */
    q.end_ns = MS(2) + MS(1) / 2;
    ch = agg_chart_create(&q, 1);
    CHECK(ch && agg_chart_fold(ch, s, &snap, r, NULL) == AGG_DONE);
    if (ch) {
        CHECK(seg_count(&ch->spans) == 3);
        for (uint32_t i = 0; i < seg_count(&ch->spans); i++)
            CHECK(span_at(ch, i)->end_ns == q.end_ns);
    }
    agg_chart_release(ch);

    /* waiting: each wait of th1 is an interval; unknown duration has none */
    q = base_query(QUERY_WAITING);
    ch = agg_chart_create(&q, 1);
    CHECK(ch && agg_chart_fold(ch, s, &snap, r, NULL) == AGG_DONE);
    if (ch) {
        CHECK(seg_count(&ch->spans) == 12);
        const AggChartSpan *a = span_at(ch, 0);
        CHECK(a->thread == 1 && a->start_ns == MS(15) && a->end_ns == MS(20) && a->depth == 0);
        const AggChartSpan *d = span_at(ch, 11);
        CHECK(d->start_ns == MS(50) && d->end_ns == MS(60) && d->depth == 2 && d->key.start == 0x300);
    }
    agg_chart_release(ch);
    q.start_ns = MS(52);
    q.end_ns = MS(58);
    ch = agg_chart_create(&q, 1);
    CHECK(ch && agg_chart_fold(ch, s, &snap, r, NULL) == AGG_DONE);
    if (ch) {
        CHECK(seg_count(&ch->spans) == 3);
        for (uint32_t i = 0; i < seg_count(&ch->spans); i++)
            CHECK(span_at(ch, i)->start_ns == MS(52) && span_at(ch, i)->end_ns == MS(58));
    }
    agg_chart_release(ch);
}

static const AggWaitRow *row_for(const AggWaits *w, uint32_t leaf_start)
{
    for (uint32_t i = 0; i < seg_count(&w->rows); i++) {
        const AggWaitRow *row = seg_at(&w->rows, i);
        const AggFunction *f = leaf_func(&w->tree, &w->functions, row->node);
        if (f && f->key.start == leaf_start)
            return row;
    }
    return NULL;
}

static void test_waits_hand(const Session *s, const AggResolver *r)
{
    SessionSnapshot snap;
    session_snapshot(s, &snap);
    SessionQuery q = base_query(QUERY_WAITING);
    AggWaits *w = agg_waits_create(&q, 1);
    CHECK(w && agg_waits_fold(w, s, &snap, r, NULL) == AGG_DONE);
    if (!w)
        return;
    CHECK(w->h.query.mode == QUERY_WAITING);
    CHECK(seg_count(&w->rows) == 2);
    const AggWaitRow *a = row_for(w, 0x300), *b = row_for(w, 0x400);
    CHECK(a && b);
    if (a && b) {
        /* a: main, caller, leaf_fl: the splice put caller there */
        CHECK(a->count == 4 && a->unknown_duration == 1 && a->total_ns == MS(19) && a->max_ns == MS(10));
        CHECK(a->interrupt_wakeups == 1 && a->no_wakeup == 0);
        CHECK(((const AggTreeNode *)seg_at(&w->tree, a->node))->depth == 4);
        uint32_t thread_waker = 0, unknown_waker = 0;
        for (uint32_t i = a->first_waker; i != SESSION_NONE; i = ((const AggWaker *)seg_at(&w->wakers, i))->next) {
            const AggWaker *k = seg_at(&w->wakers, i);
            if (k->thread == 0 && k->process == 0) {
                thread_waker++;
                CHECK(k->count == 2 && k->total_ns == MS(15));
            } else if (k->thread == SESSION_NONE && k->process == SESSION_NONE) {
                unknown_waker++;
                CHECK(k->count == 1 && k->total_ns == 0);
            }
        }
        CHECK(thread_waker == 1 && unknown_waker == 1);
        CHECK(b->count == 1 && b->total_ns == MS(2) && b->no_wakeup == 1 && b->first_waker == SESSION_NONE);
        const AggTreeNode *root = seg_at(&w->tree, 0);
        CHECK(root->total_samples == 5 && root->total_ns == MS(21));
        CHECK(((const AggTreeNode *)seg_at(&w->tree, a->node))->self_samples == 4);
    }
    agg_waits_release(w);

    /* [20, 55) ms: w0 ends at the range start (out), w4 counts its 5 ms overlap once */
    q.start_ns = MS(20);
    q.end_ns = MS(55);
    w = agg_waits_create(&q, 1);
    CHECK(w && agg_waits_fold(w, s, &snap, r, NULL) == AGG_DONE);
    if (w) {
        a = row_for(w, 0x300);
        b = row_for(w, 0x400);
        CHECK(a && b && a->count == 3 && a->total_ns == MS(9) && a->max_ns == MS(5) && a->unknown_duration == 1);
        CHECK(b && b->count == 1 && b->total_ns == MS(2));
    }
    agg_waits_release(w);

    /* a range inside w4 only */
    q.start_ns = MS(52);
    q.end_ns = MS(58);
    w = agg_waits_create(&q, 1);
    CHECK(w && agg_waits_fold(w, s, &snap, r, NULL) == AGG_DONE);
    if (w) {
        CHECK(seg_count(&w->rows) == 1);
        a = row_for(w, 0x300);
        CHECK(a && a->count == 1 && a->total_ns == MS(6) && a->max_ns == MS(6));
    }
    agg_waits_release(w);

    /* a thread filter that excludes th1: nothing */
    uint32_t t0 = 0;
    q = base_query(QUERY_WAITING);
    q.threads = &t0;
    q.thread_count = 1;
    w = agg_waits_create(&q, 1);
    CHECK(w && agg_waits_fold(w, s, &snap, r, NULL) == AGG_DONE && seg_count(&w->rows) == 0);
    agg_waits_release(w);

    /* a search that matches the caller spliced in from lr, not the walk */
    AggResolver rs = *r;
    rs.name_matches = NULL;
    q = base_query(QUERY_WAITING);
    q.search = "x";
    q.search_len = 1;
    w = agg_waits_create(&q, 1);
    CHECK(w && agg_waits_fold(w, s, &snap, &rs, NULL) == AGG_DONE && seg_count(&w->rows) == 2);
    agg_waits_release(w);
}

static void test_timeline_hand(const Session *s)
{
    SessionSnapshot snap;
    session_snapshot(s, &snap);
    SessionQuery q = base_query(QUERY_ON_CPU);
    AggStatus st;
    AggTimeline *t = agg_timeline_build(s, &snap, &q, 1, 0, MS(40), 4, NULL, &st);
    CHECK(t && st == AGG_DONE);
    if (!t)
        return;
    CHECK(seg_count(&t->lanes) == 2);
    if (seg_count(&t->lanes) == 2) {
        const AggLane *l0 = seg_at(&t->lanes, 0), *l1 = seg_at(&t->lanes, 1);
        CHECK(l0->thread == 0 && l1->thread == 1);
        CHECK(l0->running_ns == MS(10) && l0->waiting_ns == MS(6) && l0->preempted_ns == MS(3));
        CHECK(l1->running_ns == MS(10) && l1->waiting_ns == MS(25) && l1->preempted_ns == 0);
        CHECK(l0->span_count == 2 && l1->span_count == 3);
        const AggLaneSpan *a = seg_at(&t->spans, l0->first_span);
        CHECK(a->state == AGG_LANE_MIXED && a->start_ns == 0 && a->end_ns == MS(10));
        CHECK(a->running > 19000 && a->running < 20000 && a->waiting > 39000 && a->waiting < 40000);
        const AggLaneSpan *b = seg_at(&t->spans, l1->first_span);
        CHECK(b->state == SESSION_STATE_RUNNING && b->start_ns == MS(5) && b->end_ns == MS(10));
        const AggLaneSpan *c = seg_at(&t->spans, l1->first_span + 1u);
        CHECK(c->state == AGG_LANE_MIXED && c->start_ns == MS(10) && c->end_ns == MS(20));
        const AggLaneSpan *d = seg_at(&t->spans, l1->first_span + 2u);
        CHECK(d->state == SESSION_STATE_WAITING && d->start_ns == MS(20) && d->end_ns == MS(40));
        /* the invisible transition at 100 ms changed nothing */
        uint64_t sum = 0;
        for (uint32_t i = 0; i < l1->span_count; i++) {
            const AggLaneSpan *x = seg_at(&t->spans, l1->first_span + i);
            sum += x->end_ns - x->start_ns;
        }
        CHECK(sum == MS(35));
    }
    CHECK(t->cpu.count == 4 && t->cpu.bucket_ns == MS(10));
    if (t->cpu.count == 4) {
        float e[4] = { 0.8f, 1.2f, 0.0f, 0.0f };
        for (int i = 0; i < 4; i++)
            CHECK(t->cpu.cores[i] > e[i] - 0.001f && t->cpu.cores[i] < e[i] + 0.001f);
    }
    agg_timeline_release(t);

    /* a window that reaches past the published time: only th1, to 70 ms */
    t = agg_timeline_build(s, &snap, &q, 1, MS(60), MS(100), 4, NULL, &st);
    CHECK(t && st == AGG_DONE && seg_count(&t->lanes) == 1);
    if (t && seg_count(&t->lanes) == 1) {
        const AggLane *l = seg_at(&t->lanes, 0);
        CHECK(l->thread == 1 && l->waiting_ns == MS(10) && l->span_count == 1);
        const AggLaneSpan *x = seg_at(&t->spans, l->first_span);
        CHECK(x->start_ns == MS(60) && x->end_ns == MS(70) && x->state == SESSION_STATE_WAITING);
    }
    agg_timeline_release(t);

    /* a thread filter, a cancelled build, an empty window */
    uint32_t one = 1;
    q.threads = &one;
    q.thread_count = 1;
    t = agg_timeline_build(s, &snap, &q, 1, 0, MS(40), 4, NULL, &st);
    CHECK(t && st == AGG_DONE && seg_count(&t->lanes) == 1);
    agg_timeline_release(t);
    uint64_t latest = 2;
    AggCancel cancel = { &latest, 1 };
    t = agg_timeline_build(s, &snap, &q, 1, 0, MS(40), 4, &cancel, &st);
    CHECK(t && st == AGG_CANCELLED);
    agg_timeline_release(t);
    t = agg_timeline_build(s, &snap, &q, 1, MS(5), MS(5), 4, NULL, &st);
    CHECK(t && st == AGG_DONE && seg_count(&t->lanes) == 0);
    agg_timeline_release(t);
}

/* One process, two threads (no transitions, created at 0, never exited), one module, a rate mark
 * of 1 kHz and the node set root, main, caller, leaf_fl (under main), spare, leaf_fr (under caller). */
static void hand_base(Session *s, SessionThread **t0, SessionThread **t1)
{
    hand_init(s);
    SessionProcess *pr = seg_push(&s->processes, &s->tables);
    pr->pid = 7;
    pr->exited_ns = SESSION_TIME_OPEN;
    seg_init(&pr->map_changes, sizeof(SessionMapChange), 2);
    for (int i = 0; i < 2; i++)
        ((SessionMapChange *)seg_push(&pr->map_changes, &s->tables))->time_ns = 0;
    for (int i = 0; i < 2; i++) {
        SessionThread *t = seg_push(&s->threads, &s->tables);
        t->tid = 70 + (uint64_t)i;
        t->exited_ns = SESSION_TIME_OPEN;
        seg_init(&t->transitions, sizeof(SessionTransition), 2);
    }
    *t0 = seg_at(&s->threads, 0);
    *t1 = seg_at(&s->threads, 1);
    SessionMark *mk = seg_push(&s->marks, &s->data);
    mk->time_ns = 1;
    mk->kind = SESSION_MARK_STARTED;
    mk->value = 1000;
    SessionModule *m = seg_push(&s->modules, &s->tables);
    m->base = 0x10000;
    m->size = 0x1000;
    m->unload_ns = SESSION_TIME_OPEN;
    m->sym = 1;
    hnode(s, 0, SESSION_NONE, 0, SESSION_NONE, SESSION_NODE_ROOT); /* 0 */
    hnode(s, 0x10150, 0, 1, 0, SESSION_NODE_RETURN);                /* 1 main */
    hnode(s, 0x10250, 1, 2, 0, SESSION_NODE_RETURN);                /* 2 caller */
    hnode(s, 0x10310, 1, 2, 0, 0);                                  /* 3 leaf_fl under main */
    hnode(s, 0, 0, 1, SESSION_NONE, 0);                             /* 4 spare */
    hnode(s, 0x10410, 2, 3, 0, 0);                                  /* 5 leaf_fr under caller */
}


/* The snapshot cut-off: samples at published_ns (70 ms) and after are left for a later fold. */
static void test_advance_hand(Session *s, const AggResolver *r)
{
    SessionSnapshot a, b;
    session_snapshot(s, &a);
    CHECK(a.cpu_samples == 6 && a.wait_samples == 7 && a.time_ns == MS(70));
    SessionQuery qc = base_query(QUERY_ON_CPU), qw = base_query(QUERY_WAITING);
    AggChart *ch = agg_chart_create(&qc, 1);
    AggWaits *w = agg_waits_create(&qw, 1);
    CHECK(ch && w);
    if (!ch || !w)
        return;
    CHECK(agg_chart_fold(ch, s, &a, r, NULL) == AGG_DONE);
    CHECK(agg_waits_fold(w, s, &a, r, NULL) == AGG_DONE);
    CHECK(ch->h.folded.cpu_samples == 4 && seg_count(&ch->spans) == 6);
    CHECK(w->h.folded.wait_samples == 5 && ((const AggTreeNode *)seg_at(&w->tree, 0))->total_samples == 5);
    atomic_store_release_u64(&s->published_ns, MS(90));
    session_snapshot(s, &b);
    CHECK(agg_chart_fold(ch, s, &b, r, NULL) == AGG_DONE);
    CHECK(agg_waits_fold(w, s, &b, r, NULL) == AGG_DONE);
    CHECK(ch->h.folded.cpu_samples == 6 && seg_count(&ch->spans) == 10);
    CHECK(w->h.folded.wait_samples == 7 && ((const AggTreeNode *)seg_at(&w->tree, 0))->total_samples == 7);
    CHECK(((const AggTreeNode *)seg_at(&w->tree, 0))->total_ns == MS(21) + MS(6));
    agg_chart_release(ch);
    agg_waits_release(w);
    atomic_store_release_u64(&s->published_ns, MS(70));
}

/* Block skipping in the wait scan: 4200 short waits that end 0.1 ms apart (four full blocks), the
 * range [5 ms, 6 ms) in block 0, and a long wait in block 2 that began at 5.5 ms. Blocks 1 and 3
 * begin after the range and are skipped; block 2 is not. */
static void test_scan_blocks(void)
{
    Session s;
    SessionThread *t0, *t1;
    hand_base(&s, &t0, &t1);
    const uint32_t N = 4200, LONG = 2100;
    uint64_t min_begin = UINT64_MAX;
    for (uint32_t i = 0; i < N; i++) {
        uint64_t end = (uint64_t)(i + 1u) * 100000u, len = i == LONG ? end - 5500000u : 50000u;
        hwait(&s, 1, 3, 0, end, len, SESSION_NONE, 0);
        if (end - len < min_begin)
            min_begin = end - len;
        if ((i + 1u) % SESSION_WAIT_BLOCK == 0) {
            SessionWaitBlock *wb = seg_push(&s.wait_blocks, &s.data);
            wb->min_begin_ns = min_begin;
            min_begin = UINT64_MAX;
        }
    }
    hand_publish(&s);
    atomic_store_release_u64(&s.published_ns, MS(1000));
    SessionSnapshot snap;
    session_snapshot(&s, &snap);
    CHECK(snap.wait_blocks == 4 && snap.wait_samples == N);
    AggResolver r = { NULL, t_frames, NULL, NULL, t_generation, t_leaf_caller, NULL };
    SessionQuery q = base_query(QUERY_WAITING);
    q.start_ns = MS(5);
    q.end_ns = MS(6);
    uint32_t cnt = 0;
    uint64_t ov = 0;
    for (uint32_t i = 0; i < N; i++) {
        uint64_t b, e;
        if (agg_wait_clip(session_wait_sample(&s, i), &q, &b, &e)) {
            cnt++;
            ov += e - b;
        }
    }
    CHECK(cnt > 10 && ov > 0);
    AggWaits *w = agg_waits_create(&q, 1);
    CHECK(w && agg_waits_fold(w, &s, &snap, &r, NULL) == AGG_DONE);
    if (w) {
        CHECK(seg_count(&w->rows) == 1);
        const AggWaitRow *row = seg_at(&w->rows, 0);
        CHECK(row->count == cnt && row->total_ns == ov);
        CHECK(row->max_ns == 500000u); /* the long wait, 5.5 to 6 ms */
        CHECK(w->h.folded.wait_samples == N);
    }
    agg_waits_release(w);
    arena_release(&s.tables);
    arena_release(&s.data);
}

/* A wait search that starts mid-table, and an UNKNOWN wait exactly at the range start. */
static void test_scan_start(void)
{
    Session s;
    SessionThread *t0, *t1;
    hand_base(&s, &t0, &t1);
    hwait(&s, 1, 3, 0, MS(10), MS(2), SESSION_NONE, 0);
    hwait(&s, 1, 3, 0, MS(20), 0, SESSION_NONE, SAMPLE_WAIT_UNKNOWN);
    hwait(&s, 1, 3, 0, MS(30), MS(5), SESSION_NONE, 0);
    hand_publish(&s);
    atomic_store_release_u64(&s.published_ns, MS(70));
    SessionSnapshot snap;
    session_snapshot(&s, &snap);
    AggResolver r = { NULL, t_frames, NULL, NULL, t_generation, t_leaf_caller, NULL };
    SessionQuery q = base_query(QUERY_WAITING);
    q.start_ns = MS(20);
    q.end_ns = MS(40);
    AggWaits *w = agg_waits_create(&q, 1);
    CHECK(w && agg_waits_fold(w, &s, &snap, &r, NULL) == AGG_DONE);
    if (w) {
        CHECK(seg_count(&w->rows) == 1);
        const AggWaitRow *row = seg_at(&w->rows, 0);
        CHECK(row->count == 2 && row->unknown_duration == 1 && row->total_ns == MS(5));
    }
    agg_waits_release(w);
    /* a known wait of length 0 is in no query */
    arena_release(&s.tables);
    arena_release(&s.data);

    hand_base(&s, &t0, &t1);
    hwait(&s, 1, 3, 0, MS(10), 0, SESSION_NONE, 0);
    hand_publish(&s);
    atomic_store_release_u64(&s.published_ns, MS(70));
    session_snapshot(&s, &snap);
    q.start_ns = 0;
    q.end_ns = SESSION_TIME_OPEN;
    w = agg_waits_create(&q, 1);
    CHECK(w && agg_waits_fold(w, &s, &snap, &r, NULL) == AGG_DONE && seg_count(&w->rows) == 0);
    agg_waits_release(w);
    arena_release(&s.tables);
    arena_release(&s.data);
}

/* Chart continuation: touching waits of one thread are one span; a rate change makes the
 * next sample start before the previous one's end, which then closes at that start. */
static void test_chart_continue(void)
{
    Session s;
    SessionThread *t0, *t1;
    hand_base(&s, &t0, &t1);
    AggResolver r = { NULL, t_frames, NULL, NULL, t_generation, t_leaf_caller, NULL };
    SessionSnapshot snap;
    SessionQuery q = base_query(QUERY_WAITING);
    hwait(&s, 1, 3, 0, MS(15), MS(5), SESSION_NONE, 0);   /* [10, 15) */
    hwait(&s, 1, 3, 0, MS(20), MS(5), SESSION_NONE, 0);   /* [15, 20) touches */
    hwait(&s, 1, 3, 0, MS(30), MS(5), SESSION_NONE, 0);   /* [25, 30) does not */
    hwait(&s, 1, 0, 0, MS(40), MS(5), SESSION_NONE, 0);   /* no frames: nothing drawn */
    hwait(&s, 1, 3, 0, MS(50), MS(5), SESSION_NONE, 0);   /* [45, 50) */
    hand_publish(&s);
    atomic_store_release_u64(&s.published_ns, MS(70));
    session_snapshot(&s, &snap);
    AggChart *ch = agg_chart_create(&q, 1);
    CHECK(ch && agg_chart_fold(ch, &s, &snap, &r, NULL) == AGG_DONE);
    if (ch) {
        CHECK(seg_count(&ch->spans) == 6);
        if (seg_count(&ch->spans) == 6) {
            CHECK(span_at(ch, 0)->start_ns == MS(10) && span_at(ch, 0)->end_ns == MS(20));
            CHECK(span_at(ch, 1)->start_ns == MS(10) && span_at(ch, 1)->end_ns == MS(20));
            CHECK(span_at(ch, 2)->start_ns == MS(25) && span_at(ch, 2)->end_ns == MS(30));
            CHECK(span_at(ch, 4)->start_ns == MS(45) && span_at(ch, 4)->end_ns == MS(50));
        }
    }
    agg_chart_release(ch);
    arena_release(&s.tables);
    arena_release(&s.data);

    /* on-CPU: 100 Hz from 9 ms, 1 kHz from 12 ms */
    hand_base(&s, &t0, &t1);
    SessionMark *mk = seg_push(&s.marks, &s.data);
    mk->time_ns = MS(9); mk->kind = SESSION_MARK_RATE; mk->value = 100;
    mk = seg_push(&s.marks, &s.data);
    mk->time_ns = MS(12); mk->kind = SESSION_MARK_RATE; mk->value = 1000;
    hcpu(&s, 0, 3, 0, MS(10));   /* [10, 20) */
    hcpu(&s, 0, 5, 0, MS(15));   /* [15, 16): starts before the previous end */
    hand_publish(&s);
    atomic_store_release_u64(&s.published_ns, MS(70));
    session_snapshot(&s, &snap);
    q = base_query(QUERY_ON_CPU);
    ch = agg_chart_create(&q, 1);
    CHECK(ch && agg_chart_fold(ch, &s, &snap, &r, NULL) == AGG_DONE);
    if (ch) {
        CHECK(seg_count(&ch->spans) == 4);
        if (seg_count(&ch->spans) == 4) {
            const AggChartSpan *m = span_at(ch, 0), *fl = span_at(ch, 1);
            CHECK(m->key.start == 0x100 && m->start_ns == MS(10) && m->end_ns == MS(16));
            CHECK(fl->key.start == 0x300 && fl->start_ns == MS(10) && fl->end_ns == MS(15));
            CHECK(span_at(ch, 2)->key.start == 0x200 && span_at(ch, 2)->start_ns == MS(15));
            CHECK(span_at(ch, 3)->key.start == 0x400 && span_at(ch, 3)->end_ns == MS(16));
        }
    }
    agg_chart_release(ch);
    arena_release(&s.tables);
    arena_release(&s.data);
}

/* Timeline details: merging a partial column with whole ones, columns of a window that the width
 * does not divide, and a lane that starts at a transition before the thread's creation time. */
static void test_timeline_edges(void)
{
    Session s;
    SessionThread *t0, *t1;
    hand_base(&s, &t0, &t1);
    t0->created_ns = MS(10);
    htrans(t0, &s, MS(5), SESSION_STATE_RUNNING);
    t1->created_ns = 0;
    htrans(t1, &s, 0, SESSION_STATE_RUNNING);
    htrans(t1, &s, 4, SESSION_STATE_WAITING);
    htrans(t1, &s, 7, SESSION_STATE_PREEMPTED);
    hand_publish(&s);
    atomic_store_release_u64(&s.published_ns, MS(70));
    SessionSnapshot snap;
    session_snapshot(&s, &snap);
    SessionQuery q = base_query(QUERY_ON_CPU);
    AggStatus st;
    uint32_t th0 = 0, th1 = 1;
    q.threads = &th0;
    q.thread_count = 1;
    AggTimeline *t = agg_timeline_build(&s, &snap, &q, 1, 0, MS(40), 4, NULL, &st);
    CHECK(t && st == AGG_DONE && seg_count(&t->lanes) == 1);
    if (t && seg_count(&t->lanes) == 1) {
        const AggLane *l = seg_at(&t->lanes, 0);
        /* from the first transition (5 ms), not from created_ns (10 ms); the partial first
         * column and the whole ones after it are one span */
        CHECK(l->running_ns == MS(35) && l->span_count == 1);
        const AggLaneSpan *x = seg_at(&t->spans, l->first_span);
        CHECK(x->start_ns == MS(5) && x->end_ns == MS(40) && x->state == SESSION_STATE_RUNNING);
    }
    agg_timeline_release(t);

    /* [0, 10) ns in 3 columns: they start at 0, 4, 7 (ceiling), so each state fills one */
    q.threads = &th1;
    t = agg_timeline_build(&s, &snap, &q, 1, 0, 10, 3, NULL, &st);
    CHECK(t && st == AGG_DONE && seg_count(&t->lanes) == 1);
    if (t && seg_count(&t->lanes) == 1) {
        const AggLane *l = seg_at(&t->lanes, 0);
        CHECK(l->span_count == 3);
        if (l->span_count == 3) {
            const AggLaneSpan *a = seg_at(&t->spans, l->first_span);
            CHECK(a[0].state == SESSION_STATE_RUNNING && a[0].start_ns == 0 && a[0].end_ns == 4);
            CHECK(a[1].state == SESSION_STATE_WAITING && a[1].start_ns == 4 && a[1].end_ns == 7);
            CHECK(a[2].state == SESSION_STATE_PREEMPTED && a[2].start_ns == 7 && a[2].end_ns == 10);
        }
        CHECK(t->cpu.count == 3);
        if (t->cpu.count == 3) {
            CHECK(t->cpu.cores[0] > 0.999f && t->cpu.cores[0] < 1.001f);
            CHECK(t->cpu.cores[1] == 0.0f && t->cpu.cores[2] == 0.0f);
        }
    }
    agg_timeline_release(t);
    arena_release(&s.tables);
    arena_release(&s.data);
}

static void test_hand(void)
{
    Session s;
    SessionThread *t0, *t1;
    hand_base(&s, &t0, &t1);
    t0->exited_ns = MS(20);
    t1->created_ns = MS(5);
    hcpu(&s, 0, 3, 0x10250, MS(1));
    hcpu(&s, 0, 3, 0x10250, MS(2));
    hcpu(&s, 0, 5, 0, MS(3));
    hcpu(&s, 0, 3, 0, MS(10));
    hcpu(&s, 0, 3, 0, MS(70));   /* at published_ns and after it: not in any result at 70 ms */
    hcpu(&s, 0, 3, 0, MS(80));

    SessionWakeup *wk = seg_push(&s.wakeups, &s.data);
    wk->time_ns = MS(20); wk->woken = 1; wk->waker = 0; wk->waker_process = 0;
    wk = seg_push(&s.wakeups, &s.data);
    wk->time_ns = MS(30); wk->woken = 1; wk->waker = 0; wk->waker_process = 0; wk->flags = WAKEUP_IN_INTERRUPT;
    wk = seg_push(&s.wakeups, &s.data);
    wk->time_ns = MS(50); wk->woken = 1; wk->waker = SESSION_NONE; wk->waker_process = SESSION_NONE;
    hwait(&s, 1, 3, 0x10250, MS(20), MS(5), 0, 0);
    hwait(&s, 1, 3, 0x10250, MS(30), MS(4), 1, 0);
    hwait(&s, 1, 5, 0, MS(40), MS(2), SESSION_NONE, 0);
    hwait(&s, 1, 3, 0x10250, MS(50), 0, 2, SAMPLE_WAIT_UNKNOWN);
    hwait(&s, 1, 3, 0x10250, MS(60), MS(10), 0, 0);
    hwait(&s, 1, 3, 0, MS(70), MS(3), SESSION_NONE, 0);
    hwait(&s, 1, 3, 0, MS(80), MS(3), SESSION_NONE, 0);

    htrans(t0, &s, MS(1), SESSION_STATE_RUNNING);
    htrans(t0, &s, MS(4), SESSION_STATE_WAITING);
    htrans(t0, &s, MS(10), SESSION_STATE_RUNNING);
    htrans(t0, &s, MS(11), SESSION_STATE_PREEMPTED);
    htrans(t0, &s, MS(14), SESSION_STATE_RUNNING);
    htrans(t1, &s, MS(5), SESSION_STATE_RUNNING);
    htrans(t1, &s, MS(15), SESSION_STATE_WAITING);
    htrans(t1, &s, MS(100), SESSION_STATE_RUNNING);   /* not yet published */
    hand_publish(&s);
    atomic_store_release_u64(&s.published_ns, MS(70));

    AggResolver r = { NULL, t_frames, NULL, NULL, t_generation, t_leaf_caller, NULL };
    test_chart_hand(&s, &r);
    test_waits_hand(&s, &r);
    test_timeline_hand(&s);
    test_advance_hand(&s, &r);
    arena_release(&s.tables);
    arena_release(&s.data);
}

/* ------------------------------------------------------ the fake stream */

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

static bool is_func(const AggFuncKey *k, FakeFuncId f)
{
    return k->module == fake_funcs[f].module + 1u && k->start == fake_funcs[f].offset &&
           !(k->flags & (AGG_FUNC_PROCESS | AGG_FUNC_PROVISIONAL));
}

static const AggWaitRow *wait_row(const AggWaits *w, FakeFuncId leaf)
{
    for (uint32_t i = 0; i < seg_count(&w->rows); i++) {
        const AggWaitRow *row = seg_at(&w->rows, i);
        const AggFunction *f = leaf_func(&w->tree, &w->functions, row->node);
        if (f && is_func(&f->key, leaf))
            return row;
    }
    return NULL;
}

static void stream_waits(const Fixture *f, const AggResolver *r)
{
    const Session *s = &f->s;
    SessionSnapshot snap;
    session_snapshot(s, &snap);
    SessionQuery q = base_query(QUERY_WAITING);
    AggWaits *w = agg_waits_create(&q, 1);
    CHECK(w && agg_waits_fold(w, s, &snap, r, NULL) == AGG_DONE);
    if (!w)
        return;
    uint32_t cb = find_thread(s, FAKE_TID_CALLBACK);
    CHECK(cb != SESSION_NONE);
    CHECK(seg_count(&w->rows) == 2);
    const AggWaitRow *cv = wait_row(w, FAKE_FUNC_PSYNCH_CVWAIT), *ns = wait_row(w, FAKE_FUNC_NANOSLEEP_WAIT);
    CHECK(cv && ns);
    if (cv && ns) {
        /* the waiter's stack: 36 waits, 35 ended by the callback thread */
        /* the waiter's first wait has no wake-up (ingest note: a thread's first wait is unattributed) */
        CHECK(cv->count == FAKE_N_WAITER_SAMPLES && cv->interrupt_wakeups == 0 && cv->no_wakeup == 1);
        CHECK(cv->first_waker != SESSION_NONE);
        const AggWaker *k = seg_at(&w->wakers, cv->first_waker);
        CHECK(k->next == SESSION_NONE && k->thread == cb && k->count == 35 && k->total_ns == cv->total_ns);
        CHECK(cv->unknown_duration == 1); /* that first wait has no known length: counted, weight 0 */
        CHECK(cv->total_ns > 0 && cv->max_ns > 0 && cv->max_ns <= cv->total_ns);
        /* the callback's sleeps end in an interrupt: counted apart, nobody blamed */
        CHECK(ns->count == 35 && ns->interrupt_wakeups == 35 && ns->first_waker == SESSION_NONE);
        const AggTreeNode *root = seg_at(&w->tree, 0);
        CHECK(root->total_samples == FAKE_N_WAIT_SAMPLES);
        CHECK(root->total_ns == cv->total_ns + ns->total_ns);
        /* the waiter's stack waits longest (141 ms against the callback's short sleeps); rows are in
         * order of first appearance, not ranked: the Waits view sorts by total_ns */
        CHECK(cv->total_ns > ns->total_ns);
        CHECK(((const AggTreeNode *)seg_at(&w->tree, cv->node))->self_samples == 36);
    }
    agg_waits_release(w);

    /* a range: rows follow the overlap rule */
    q.start_ns = FAKE_T0_NS + MS(60);
    q.end_ns = FAKE_T0_NS + MS(90);
    uint32_t cnt = 0;
    uint64_t ov = 0;
    for (uint32_t i = 0; i < snap.wait_samples; i++) {
        const SessionWaitSample *x = session_wait_sample(s, i);
        if (x->flags & SAMPLE_WAIT_UNKNOWN) {
            if (x->time_ns >= q.start_ns && x->time_ns < q.end_ns)
                cnt++;
            continue;
        }
        uint64_t bg = x->time_ns - x->wait_ns, e = x->time_ns;
        if (bg < q.start_ns) bg = q.start_ns;
        if (e > q.end_ns) e = q.end_ns;
        if (e > bg) {
            cnt++;
            ov += e - bg;
        }
    }
    CHECK(cnt > 0);
    w = agg_waits_create(&q, 1);
    CHECK(w && agg_waits_fold(w, s, &snap, r, NULL) == AGG_DONE);
    if (w) {
        uint32_t rc = 0;
        uint64_t rt = 0;
        for (uint32_t i = 0; i < seg_count(&w->rows); i++) {
            rc += ((const AggWaitRow *)seg_at(&w->rows, i))->count;
            rt += ((const AggWaitRow *)seg_at(&w->rows, i))->total_ns;
        }
        CHECK(rc == cnt && rt == ov);
    }
    agg_waits_release(w);
}

/* spans of one thread, in order of opening: starts never go back; a span of
 * depth d > 0 lies inside one of depth d-1; spans of one depth never overlap */
static void check_chart(const AggChart *ch)
{
    uint32_t n = seg_count(&ch->spans);
    uint64_t last_start[64];
    memset(last_start, 0, sizeof last_start);
    for (uint32_t i = 0; i < n; i++) {
        const AggChartSpan *a = seg_at(&ch->spans, i);
        CHECK(a->end_ns > a->start_ns || a->end_ns == a->start_ns);
        if (a->thread < 64) {
            CHECK(a->start_ns >= last_start[a->thread]);
            last_start[a->thread] = a->start_ns;
        }
        bool parent = a->depth == 0;
        for (uint32_t j = 0; j < n; j++) {
            if (j == i)
                continue;
            const AggChartSpan *b = seg_at(&ch->spans, j);
            if (b->thread != a->thread)
                continue;
            if (b->depth == a->depth && a->start_ns < b->end_ns && b->start_ns < a->end_ns)
                CHECK(0 && "spans of one depth overlap");
            if (a->depth > 0 && b->depth + 1u == a->depth && b->start_ns <= a->start_ns && a->end_ns <= b->end_ns)
                parent = true;
        }
        CHECK(parent);
    }
}

static uint64_t span_sum(const AggChart *ch, int depth, const FakeFuncId *func)
{
    uint64_t sum = 0;
    for (uint32_t i = 0; i < seg_count(&ch->spans); i++) {
        const AggChartSpan *a = seg_at(&ch->spans, i);
        if (depth >= 0 && a->depth != depth)
            continue;
        if (func && !is_func(&a->key, *func))
            continue;
        sum += a->end_ns - a->start_ns;
    }
    return sum;
}

static void stream_chart(const Fixture *f, const AggResolver *r)
{
    const Session *s = &f->s;
    SessionSnapshot snap;
    session_snapshot(s, &snap);
    SessionQuery q = base_query(QUERY_ON_CPU);
    AggChart *ch = agg_chart_create(&q, 1);
    CHECK(ch && agg_chart_fold(ch, s, &snap, r, NULL) == AGG_DONE);
    if (ch) {
        check_chart(ch);
        FakeFuncId sin_ = FAKE_FUNC_BURN_SIN, sq = FAKE_FUNC_BURN_SQRT;
        CHECK(span_sum(ch, -1, &sin_) == 108 * MS(1));
        CHECK(span_sum(ch, -1, &sq) == 36 * MS(1));
        /* every sample has an outermost frame and samples are one period apart, so
         * the depth-0 spans cover every sample's period exactly once */
        CHECK(span_sum(ch, 0, NULL) == (uint64_t)snap.cpu_samples * MS(1));
        /* folding the same snapshot again adds nothing */
        uint32_t n = seg_count(&ch->spans);
        CHECK(agg_chart_fold(ch, s, &snap, r, NULL) == AGG_DONE && seg_count(&ch->spans) == n);
    }
    agg_chart_release(ch);

    /* waiting: depth-0 spans add up to the wait time, clipped to a range */
    q = base_query(QUERY_WAITING);
    ch = agg_chart_create(&q, 1);
    CHECK(ch && agg_chart_fold(ch, s, &snap, r, NULL) == AGG_DONE);
    if (ch) {
        check_chart(ch);
        uint64_t sumw = 0;
        for (uint32_t i = 0; i < snap.wait_samples; i++) {
            const SessionWaitSample *x = session_wait_sample(s, i);
            if (!(x->flags & SAMPLE_WAIT_UNKNOWN))
                sumw += x->wait_ns;
        }
        CHECK(sumw > 0 && span_sum(ch, 0, NULL) == sumw);
        FakeFuncId cv = FAKE_FUNC_PSYNCH_CVWAIT;
        CHECK(span_sum(ch, -1, &cv) > 0 && span_sum(ch, -1, &cv) < sumw);
    }
    agg_chart_release(ch);
    q.start_ns = FAKE_T0_NS + MS(60);
    q.end_ns = FAKE_T0_NS + MS(90);
    ch = agg_chart_create(&q, 1);
    CHECK(ch && agg_chart_fold(ch, s, &snap, r, NULL) == AGG_DONE);
    if (ch) {
        check_chart(ch);
        uint64_t ov = 0;
        for (uint32_t i = 0; i < snap.wait_samples; i++) {
            const SessionWaitSample *x = session_wait_sample(s, i);
            uint64_t b, e;
            if (agg_wait_clip(x, &q, &b, &e))
                ov += e - b;
        }
        CHECK(ov > 0 && span_sum(ch, 0, NULL) == ov);
        for (uint32_t i = 0; i < seg_count(&ch->spans); i++) {
            const AggChartSpan *a = seg_at(&ch->spans, i);
            CHECK(a->start_ns >= q.start_ns && a->end_ns <= q.end_ns);
        }
    }
    agg_chart_release(ch);
}

/* what the lane must hold, from the transitions alone */
static void brute_lane(const Session *s, const SessionSnapshot *at, uint32_t ti, uint64_t start,
                       uint64_t end, uint64_t *run, uint64_t *wait, uint64_t *pre, uint64_t *life)
{
    const SessionThread *th = session_thread(s, ti);
    uint32_t cnt = seg_count(&th->transitions);
    uint64_t lb = th->created_ns;
    if (cnt && ((const SessionTransition *)seg_at(&th->transitions, 0))->time_ns < lb)
        lb = ((const SessionTransition *)seg_at(&th->transitions, 0))->time_ns;
    uint64_t le = atomic_load_acquire_u64(&th->exited_ns);
    if (le > at->time_ns) le = at->time_ns;
    uint64_t lo = lb > start ? lb : start, hi = le < end ? le : end;
    *run = *wait = *pre = *life = 0;
    if (hi <= lo)
        return;
    *life = hi - lo;
    for (uint32_t i = 0; i < cnt; i++) {
        const SessionTransition *x = seg_at(&th->transitions, i);
        if (x->time_ns >= at->time_ns)
            break;
        uint64_t b = x->time_ns;
        uint64_t e = hi;
        if (i + 1u < cnt) {
            uint64_t nx = ((const SessionTransition *)seg_at(&th->transitions, i + 1u))->time_ns;
            if (nx < at->time_ns && nx < hi)
                e = nx;
        }
        if (b < lo) b = lo;
        if (e <= b)
            continue;
        if (x->state == SESSION_STATE_RUNNING) *run += e - b;
        else if (x->state == SESSION_STATE_WAITING) *wait += e - b;
        else if (x->state == SESSION_STATE_PREEMPTED) *pre += e - b;
    }
}

static void stream_timeline(const Fixture *f)
{
    const Session *s = &f->s;
    SessionSnapshot snap;
    session_snapshot(s, &snap);
    SessionQuery q = base_query(QUERY_ON_CPU);
    uint64_t start = FAKE_T0_NS, end = snap.time_ns;
    uint32_t widths[3] = { 50, 2000, 100000 }, spans_cb[3] = { 0, 0, 0 };
    uint32_t cb = find_thread(s, FAKE_TID_CALLBACK);
    for (int wi = 0; wi < 3; wi++) {
        uint32_t W = widths[wi];
        AggStatus st;
        AggTimeline *t = agg_timeline_build(s, &snap, &q, 1, start, end, W, NULL, &st);
        CHECK(t && st == AGG_DONE);
        if (!t)
            continue;
        uint32_t Wc = W > 16384u ? 16384u : W;
        uint32_t nl = seg_count(&t->lanes);
        CHECK(nl >= 4);
        uint64_t sum_run = 0;
        uint32_t prev_process = 0;
        for (uint32_t i = 0; i < nl; i++) {
            const AggLane *l = seg_at(&t->lanes, i);
            CHECK(i == 0 || l->process >= prev_process);
            prev_process = l->process;
            uint64_t run, wait, pre, life;
            brute_lane(s, &snap, l->thread, start, end, &run, &wait, &pre, &life);
            CHECK(l->running_ns == run && l->waiting_ns == wait && l->preempted_ns == pre);
            sum_run += l->running_ns;
            CHECK(l->span_count <= 2u * Wc);
            uint64_t sum = 0;
            for (uint32_t k = 0; k < l->span_count; k++) {
                const AggLaneSpan *x = seg_at(&t->spans, l->first_span + k);
                CHECK(x->end_ns > x->start_ns);
                CHECK(k == 0 || x->start_ns == ((const AggLaneSpan *)seg_at(&t->spans, l->first_span + k - 1u))->end_ns);
                sum += x->end_ns - x->start_ns;
            }
            CHECK(sum == life);
            if (l->thread == cb) {
                spans_cb[wi] = l->span_count;
                CHECK(l->running_ns > 0 && l->waiting_ns > 0);
            }
        }
        /* CPUs in use integrate to the running time of the lanes */
        double integ = 0;
        for (uint32_t c = 0; c < t->cpu.count; c++) {
            uint64_t a = start + (uint64_t)(((double)(end - start) * c) / Wc);
            uint64_t b = start + (uint64_t)(((double)(end - start) * (c + 1u)) / Wc);
            integ += (double)t->cpu.cores[c] * (double)(b - a);
        }
        CHECK(t->cpu.count == Wc);
        CHECK(integ > 0.99 * (double)sum_run && integ < 1.01 * (double)sum_run);
        agg_timeline_release(t);
    }
    /* zoomed out the lane has fewer spans than zoomed in, and no more than 2 per pixel */
    CHECK(spans_cb[0] > 0 && spans_cb[0] <= 100 && spans_cb[0] < spans_cb[1]);
}

static void test_stream(void)
{
    Fixture *f = malloc(sizeof *f);
    CHECK(f && load_stream(f));
    if (!f)
        return;
    AggResolver r = { &f->syms, at_frames, NULL, NULL, t_generation, NULL, NULL };
    stream_waits(f, &r);
    stream_chart(f, &r);
    stream_timeline(f);
    session_release(&f->s);
    free(f);
}

int test_aggregate_time(void)
{
    failures = 0;
    test_hand();
    test_scan_blocks();
    test_scan_start();
    test_chart_continue();
    test_timeline_edges();
    test_stream();
    return failures;
}
