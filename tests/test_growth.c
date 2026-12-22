/* Arena growth, clean stop and clear (src/session/ingest.c): chaining
 * during ingest, a reservation failure ending the capture with the data kept,
 * clear followed by more ingest, pause gaps, and a reader thread across a
 * clear (run under ThreadSanitizer). Hand-built streams, tiny reserve. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_thread.h"
#include "session/ingest.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define GR_RESERVE ((size_t)2 << 20)
#define GR_PID 100u
#define GR_TID 7u
#define GR_T0  1000000u

static SymModule gr_add_module(Symbols *s, const SymModuleDesc *d)
{ (void)s; (void)d; return 1; }
static const SymbolsOps gr_ops = { .add_module = gr_add_module };

typedef struct {
    Session s;
    Symbols syms;
    uint64_t now;
} Gr;

static bool gr_init(Gr *g)
{
    memset(g, 0, sizeof *g);
    g->syms.ops = &gr_ops;
    SessionEnv env;
    memset(&env, 0, sizeof env);
    env.symbols = &g->syms;
    env.capture_id = 1;
    g->now = GR_T0;
    return session_init(&g->s, GR_RESERVE, &env);
}

static bool gr_started(Gr *g)
{
    EventCaptureStarted e;
    memset(&e, 0, sizeof e);
    e.h.size = sizeof e;
    e.h.type = EVENT_CAPTURE_STARTED;
    e.time_ns = g->now;
    e.pid = GR_PID;
    e.rate_hz = 1000;
    e.mode = CAPTURE_LAUNCHED;
    return session_ingest(&g->s, &e.h);
}

/* One on-CPU sample; every addr gives a distinct node. */
static bool gr_sample(Gr *g, uint64_t addr)
{
    union { EventSample e; uint64_t raw[16]; } r;
    uint64_t *f = r.raw + sizeof(EventSample) / 8;
    memset(&r, 0, sizeof r);
    r.e.h.size = sizeof(EventSample) + 8u;
    r.e.h.type = EVENT_SAMPLE;
    r.e.time_ns = g->now += 1000;
    r.e.tid = GR_TID;
    r.e.pid = GR_PID;
    r.e.kind = SAMPLE_ON_CPU;
    r.e.frame_count = 1;
    f[0] = addr;
    return session_ingest(&g->s, &r.e.h);
}

static bool gr_wait_sample(Gr *g, uint64_t wait_ns)
{
    union { EventSample e; uint64_t raw[16]; } r;
    uint64_t *f = r.raw + sizeof(EventSample) / 8;
    memset(&r, 0, sizeof r);
    r.e.h.size = sizeof(EventSample) + 8u;
    r.e.h.type = EVENT_SAMPLE;
    r.e.time_ns = g->now += 1000;
    r.e.tid = GR_TID;
    r.e.pid = GR_PID;
    r.e.wait_ns = wait_ns;
    r.e.kind = SAMPLE_WAIT;
    r.e.frame_count = 1;
    f[0] = 0x4000;
    return session_ingest(&g->s, &r.e.h);
}

static bool gr_switch_in(Gr *g)
{
    EventContextSwitch e;
    memset(&e, 0, sizeof e);
    e.h.size = sizeof e;
    e.h.type = EVENT_CONTEXT_SWITCH;
    e.time_ns = g->now += 1000;
    e.in_tid = GR_TID;
    e.cpu = 2;
    return session_ingest(&g->s, &e.h);
}

static bool gr_state(Gr *g, uint32_t state)
{
    EventCaptureState e;
    memset(&e, 0, sizeof e);
    e.h.size = sizeof e;
    e.h.type = EVENT_CAPTURE_STATE;
    e.time_ns = g->now += 1000;
    e.state = state;
    e.rate_hz = 1000;
    return session_ingest(&g->s, &e.h);
}

static int test_chaining(void)
{
    int failures = 0;
    Gr *g = malloc(sizeof *g);
    CHECK(gr_init(g));
    Session *s = &g->s;
    CHECK(gr_started(g));
    const unsigned N = 90000;
    const SessionCpuSample *first = NULL;
    for (unsigned i = 0; i < N; i++) {
        CHECK(gr_sample(g, 0x10000u + 16u * i));
        if (i % 256 == 255)
            session_publish(s);
        if (i == 0) {
            session_publish(s);
            first = session_cpu_sample(s, 0);
        }
    }
    session_publish(s);
    CHECK(s->data.blocks > 1 && s->tables.blocks > 1);
    CHECK(atomic_load_acquire_u32(&s->stop_reason) == 0);
    CHECK(seg_count(&s->cpu_samples) == N);
    CHECK(session_cpu_sample(s, 0) == first && first->node != SESSION_NONE); /* nothing moved */
    CHECK(session_cpu_sample(s, N - 1)->time_ns == GR_T0 + 1000u * N);
    session_release(s);
    free(g);
    return failures;
}

static int test_no_space(void)
{
    int failures = 0;
    Gr *g = malloc(sizeof *g);
    CHECK(gr_init(g));
    Session *s = &g->s;
    CHECK(gr_started(g));
    for (unsigned i = 0; i < 1000; i++)
        CHECK(gr_sample(g, 0x10000u + 16u * i));
    session_publish(s);
    CHECK(seg_count(&s->cpu_samples) == 1000);

    /* No further reservation can succeed from here. */
    s->data.reserve = SIZE_MAX;
    s->tables.reserve = SIZE_MAX;
    unsigned n = 1000;
    for (; n < 200000 && atomic_load_acquire_u32(&s->stop_reason) == 0; n++) {
        if (!gr_sample(g, 0x10000u + 16u * n))
            break;
        if (n % 64 == 0)
            session_publish(s);
    }
    session_publish(s);
    CHECK(atomic_load_acquire_u32(&s->stop_reason) == STOP_NO_SPACE);
    uint32_t kept = seg_count(&s->cpu_samples);
    CHECK(kept >= 1000 && kept <= n);
    SessionSnapshot snap;
    session_snapshot(s, &snap);
    CHECK(snap.time_ns == s->ingest->stop_ns + 1u);
    CHECK(snap.messages == 1);
    const SessionMessage *m = seg_at(&s->messages, 0);
    CHECK(m->severity == SEVERITY_ERROR && session_string(s, m->text)->len > 10);
    const SessionMark *mk = seg_at(&s->marks, snap.marks - 1u);
    CHECK(mk->kind == SESSION_MARK_STOPPED && mk->value == STOP_NO_SPACE);
    /* data intact */
    for (uint32_t i = 0; i < kept; i += 97) {
        const SessionCpuSample *c = session_cpu_sample(s, i);
        CHECK(c->time_ns == GR_T0 + 1000u * (i + 1u) && c->node != SESSION_NONE &&
              session_node(s, c->node)->addr == 0x10000u + 16u * i);
    }
    /* everything after is dropped, as after a normal stop */
    CHECK(gr_sample(g, 0x99999));
    session_publish(s);
    CHECK(seg_count(&s->cpu_samples) == kept);
    session_release(s);
    free(g);
    return failures;
}

/* session_ingest returns false: the owner stops the session itself. */
static int test_ingest_fails(void)
{
    int failures = 0;
    Gr *g = malloc(sizeof *g);
    CHECK(gr_init(g));
    Session *s = &g->s;
    CHECK(gr_started(g));
    for (unsigned i = 0; i < 100; i++)
        CHECK(gr_sample(g, 0x10000u + 16u * i));
    session_publish(s);
    s->data.reserve = SIZE_MAX;
    s->tables.reserve = SIZE_MAX;
    unsigned n = 100;
    bool failed = false;
    for (; n < 400000; n++)
        if (!gr_sample(g, 0x10000u + 16u * n)) { failed = true; break; }
    CHECK(failed);
    CHECK(atomic_load_acquire_u32(&s->stop_reason) == 0); /* no publish ran yet */
    session_stop_no_space(s);
    session_publish(s);
    CHECK(atomic_load_acquire_u32(&s->stop_reason) == STOP_NO_SPACE);
    uint32_t kept = seg_count(&s->cpu_samples);
    CHECK(kept >= 100 && kept <= n);
    CHECK(session_node(s, session_cpu_sample(s, 50)->node)->addr == 0x10000u + 16u * 50u);
    session_stop_no_space(s); /* idempotent */
    CHECK(seg_count(&s->messages) <= 1);
    session_release(s);
    free(g);
    return failures;
}

static int test_clear(void)
{
    int failures = 0;
    Gr *g = malloc(sizeof *g);
    CHECK(gr_init(g));
    Session *s = &g->s;
    CHECK(gr_started(g));
    CHECK(gr_sample(g, 0x1000));
    CHECK(gr_switch_in(g));
    CHECK(gr_wait_sample(g, 500));
    for (unsigned i = 0; i < 70000; i++)
        CHECK(gr_sample(g, 0x20000u + 16u * i));
    session_publish(s);
    uint32_t nodes = seg_count(&s->nodes), threads = seg_count(&s->threads);
    CHECK(s->data.blocks > 1);
    uint64_t t_before = s->ingest->last_ns;

    CHECK(session_epoch(s) == 0);
    CHECK(session_request_clear(s) == 1u);
    session_publish(s);
    CHECK(session_epoch(s) == 1u);
    SessionSnapshot snap;
    session_snapshot(s, &snap);
    CHECK(snap.cpu_samples == 0 && snap.wait_samples == 0 && snap.wakeups == 0 && snap.lost == 0);
    CHECK(snap.marks == 1 && ((const SessionMark *)seg_at(&s->marks, 0))->kind == SESSION_MARK_CLEARED);
    CHECK(((const SessionMark *)seg_at(&s->marks, 0))->time_ns == t_before - 1u);
    CHECK(snap.nodes == nodes && snap.threads == threads); /* tables survive */
    CHECK(s->data.blocks == 1);
    uint32_t th = 0;
    while (session_thread(s, th)->tid != GR_TID)
        th++;
    const SessionThread *t = session_thread(s, th);
    CHECK(seg_count(&t->transitions) == 1);
    const SessionTransition *tr = seg_at(&t->transitions, 0);
    CHECK(tr->state == SESSION_STATE_RUNNING && tr->cpu == 2 && tr->time_ns == t_before - 1u);

    /* ingest goes on; a wait that began before the clear counts from it */
    CHECK(gr_sample(g, 0x1000)); /* an old stack: the node is shared */
    CHECK(gr_wait_sample(g, 1000000));
    for (unsigned i = 0; i < 70000; i++)
        CHECK(gr_sample(g, 0x20000u + 16u * i));
    session_publish(s);
    CHECK(seg_count(&s->cpu_samples) == 70001u);
    CHECK(seg_count(&s->nodes) == nodes); /* nothing new */
    const SessionWaitSample *w = seg_at(&s->wait_samples, 0);
    CHECK(w->time_ns - w->wait_ns == t_before);
    CHECK(s->data.blocks > 1);

    /* a second clear while paused, then stopped */
    CHECK(gr_state(g, CAPTURE_PAUSED));
    session_request_clear(s);
    session_publish(s);
    CHECK(session_epoch(s) == 2u);
    CHECK(seg_count(&s->marks) == 2);
    CHECK(((const SessionMark *)seg_at(&s->marks, 1))->kind == SESSION_MARK_PAUSED);
    CHECK(((const SessionTransition *)seg_at(&t->transitions, 0))->state == SESSION_STATE_UNKNOWN);
    session_stop_no_space(s);
    session_request_clear(s);
    session_publish(s);
    CHECK(session_epoch(s) == 3u);
    CHECK(((const SessionMark *)seg_at(&s->marks, seg_count(&s->marks) - 1u))->kind == SESSION_MARK_STOPPED);
    session_release(s);
    free(g);
    return failures;
}

static int test_pause_gap(void)
{
    int failures = 0;
    Gr *g = malloc(sizeof *g);
    CHECK(gr_init(g));
    Session *s = &g->s;
    CHECK(gr_started(g));
    CHECK(gr_sample(g, 0x1000));
    CHECK(gr_switch_in(g));
    uint64_t t_pause = g->now + 1000;
    CHECK(gr_state(g, CAPTURE_PAUSED));
    g->now += 5000000;
    CHECK(gr_state(g, CAPTURE_RUNNING));
    uint64_t t_resume = g->now;
    CHECK(gr_wait_sample(g, g->now + 1000 - GR_T0)); /* claims it waited since the very start */
    session_publish(s);
    const SessionWaitSample *w = seg_at(&s->wait_samples, 0);
    CHECK(w->time_ns - w->wait_ns == t_resume);
    const SessionThread *t = session_thread(s, 0);
    CHECK(t->tid == GR_TID && seg_count(&t->transitions) == 2);
    CHECK(((const SessionTransition *)seg_at(&t->transitions, 1))->state == SESSION_STATE_UNKNOWN);
    CHECK(((const SessionTransition *)seg_at(&t->transitions, 1))->time_ns == t_pause);
    session_release(s);
    free(g);
    return failures;
}

/* ------------------------------------------------ reader across a clear */

typedef struct {
    Gr       *g;
    uint32_t  done;      /* writer: stop */
    uint32_t  hold;      /* UI: reader must not touch the session */
    uint32_t  held;      /* reader: parked */
    uint32_t  rquit;
    uint64_t  scanned;
} Shared;

static void *writer_main(void *arg)
{
    Shared *sh = arg;
    Gr *g = sh->g;
    unsigned i = 0;
    while (!atomic_load_acquire_u32(&sh->done)) {
        for (int k = 0; k < 64; k++, i++) {
            (void)gr_sample(g, 0x10000u + 16u * (i % 20000u));
            if (i % 50 == 0)
                (void)gr_switch_in(g);
        }
        session_publish(&g->s);
        if (i % 4096 < 64)
            os_yield();
    }
    session_publish(&g->s);
    return NULL;
}

static void *reader_main(void *arg)
{
    Shared *sh = arg;
    Session *s = &sh->g->s;
    while (!atomic_load_acquire_u32(&sh->rquit)) {
        if (atomic_load_acquire_u32(&sh->hold)) {
            atomic_store_release_u32(&sh->held, 1u);
            os_yield();
            continue;
        }
        atomic_store_release_u32(&sh->held, 0u);
        SessionSnapshot snap;
        session_snapshot(s, &snap);
        for (uint32_t i = 0; i < snap.cpu_samples; i++) {
            const SessionCpuSample *c = session_cpu_sample(s, i);
            if (c->time_ns >= snap.time_ns)
                break;
            (void)session_node(s, c->node)->addr;
            atomic_store_release_u64(&sh->scanned, sh->scanned + 1);
        }
        for (uint32_t m = 0; m < snap.marks; m++)
            (void)((const SessionMark *)seg_at(&s->marks, m))->kind;
        for (uint32_t t = 0; t < snap.threads; t++) {
            const SessionThread *th = session_thread(s, t);
            uint32_t n = seg_count(&th->transitions);
            for (uint32_t i = 0; i < n; i++)
                (void)((const SessionTransition *)seg_at(&th->transitions, i))->state;
        }
    }
    return NULL;
}

static int test_reader_across_clear(void)
{
    int failures = 0;
    Gr *g = malloc(sizeof *g);
    CHECK(gr_init(g));
    CHECK(gr_started(g));
    CHECK(gr_sample(g, 0x1000));
    CHECK(gr_switch_in(g));
    session_publish(&g->s);
    Shared sh;
    memset(&sh, 0, sizeof sh);
    sh.g = g;
    OsThread w, r;
    CHECK(os_thread_start(&w, writer_main, &sh));
    CHECK(os_thread_start(&r, reader_main, &sh));
    /* the reader has scanned something before the first clear (os_yield may return at once) */
    for (int i = 0; i < 5000 && atomic_load_acquire_u64(&sh.scanned) == 0; i++)
        os_sleep_ms(1); /* bounded: a few seconds, then the CHECK below fails */
    CHECK(atomic_load_acquire_u64(&sh.scanned) > 0);
    for (uint32_t round = 1; round <= 6; round++) {
        for (int k = 0; k < 200; k++)
            os_yield();
        /* UI thread: park the reader, ask, wait for the epoch, let it go on */
        atomic_store_release_u32(&sh.hold, 1u);
        while (!atomic_load_acquire_u32(&sh.held))
            os_yield();
        uint32_t want = session_request_clear(&g->s);
        CHECK(want == round);
        while (session_epoch(&g->s) != want)
            os_yield();
        atomic_store_release_u32(&sh.hold, 0u);
    }
    atomic_store_release_u32(&sh.done, 1u);
    os_thread_join(&w);
    atomic_store_release_u32(&sh.rquit, 1u);
    os_thread_join(&r);
    CHECK(session_epoch(&g->s) == 6u);
    CHECK(atomic_load_acquire_u64(&sh.scanned) > 0);
    session_release(&g->s);
    free(g);
    return failures;
}

int test_growth(void)
{
    int failures = 0;
    failures += test_chaining();
    failures += test_no_space();
    failures += test_ingest_fails();
    failures += test_clear();
    failures += test_pause_gap();
    failures += test_reader_across_clear();
    return failures;
}
