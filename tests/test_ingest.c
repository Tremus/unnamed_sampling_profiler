/* Ingest (src/session/ingest.c): the fake backend's stream into the store,
 * checked for counts, node sharing, interval totals and waker attribution;
 * and a reader thread working during ingest (run under ThreadSanitizer). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_thread.h"
#include "capture/backend.h"
#include "capture/fake/fake_backend.h"
#include "capture/fake/fake_modules.h"
#include "session/ingest.h"

/* The fake backend only checks that LaunchSpec.user is set. */
static const OsUser zero_user;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define MS(n) ((uint64_t)(n) * 1000000ull)

/* A Symbols stand-in: one id per distinct path. */
typedef struct {
    Symbols  base;
    char     keys[32][64];
    uint32_t count;
} IngSyms;

static SymModule ing_add_module(Symbols *s, const SymModuleDesc *d)
{
    IngSyms *f = (IngSyms *)s;
    char key[64];
    snprintf(key, sizeof key, "%.*s", (int)d->path_len, d->path);
    for (uint32_t i = 0; i < f->count; i++)
        if (strcmp(f->keys[i], key) == 0)
            return i + 1u;
    if (f->count >= 32)
        return 0;
    snprintf(f->keys[f->count], sizeof f->keys[f->count], "%s", key);
    return ++f->count;
}

static const SymbolsOps ing_ops = { .add_module = ing_add_module };

static uint32_t ing_process_name(void *user, uint32_t pid, char *buf, uint32_t cap)
{
    (void)user;
    if (pid != FAKE_PID_OTHER || cap < 5)
        return 0;
    memcpy(buf, "other", 5);
    return 5;
}

typedef struct {
    Session  s;
    IngSyms  syms;
} Fixture;

static bool fixture_init(Fixture *f)
{
    memset(f, 0, sizeof *f);
    f->syms.base.ops = &ing_ops;
    SessionEnv env;
    memset(&env, 0, sizeof env);
    env.symbols = &f->syms.base;
    env.capture_id = 1;
    env.process_name = ing_process_name;
    return session_init(&f->s, (size_t)256 << 20, &env);
}

static Backend *start_fake(void)
{
    BackendStatus st;
    Backend *b = backend_create_fake(&st);
    if (!b)
        return NULL;
    static const char *argv[] = { "/fake/bin/target", NULL };
    static const char *envp[] = { NULL };
    CaptureConfig cfg = { 1000, CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN, NULL };
    LaunchSpec ls = { "/fake/bin/target", argv, envp, "/", &zero_user };
    uint32_t pid = 0;
    if (b->ops->launch(b, &cfg, &ls, &pid) != BACKEND_OK) {
        b->ops->destroy(b);
        return NULL;
    }
    return b;
}

/* Poll the backend to the end, ingesting every record. publish_every: records
 * between publishes (0: once per poll). yield: give a reader thread room. */
static bool pump(Session *s, Backend *b, unsigned publish_every, bool yield)
{
    unsigned char *buf = malloc(RECORD_SIZE_MAX);
    unsigned since = 0;
    bool ok = true;
    for (int i = 0; i < 5000 && ok; i++) {
        size_t n = 0;
        BackendStatus st = b->ops->poll(b, buf, RECORD_SIZE_MAX, &n, 10);
        if (st != BACKEND_OK)
            break;
        for (size_t off = 0; off < n;) {
            const RecordHeader *h = (const RecordHeader *)(buf + off);
            if (!session_ingest(s, h)) { ok = false; break; }
            off += h->size;
            if (publish_every && ++since >= publish_every) {
                session_publish(s);
                since = 0;
                if (yield)
                    os_yield();
            }
        }
        session_publish(s);
    }
    free(buf);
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

/* Time in each state, by the rule of session.h: a state lasts to the next
 * transition; the last to the thread's exit if before the snapshot, else the
 * snapshot time. */
static void interval_totals(const Session *s, const SessionSnapshot *snap, uint32_t thread,
                            uint64_t out[4])
{
    const SessionThread *th = session_thread(s, thread);
    uint32_t n = seg_count(&th->transitions);
    uint64_t exit_ns = atomic_load_acquire_u64(&th->exited_ns);
    uint64_t end = exit_ns < snap->time_ns ? exit_ns : snap->time_ns;
    memset(out, 0, 4 * sizeof out[0]);
    for (uint32_t i = 0; i < n; i++) {
        const SessionTransition *t = seg_at(&th->transitions, i);
        if (t->time_ns >= snap->time_ns)
            break;
        uint64_t to = end;
        if (i + 1 < n) {
            const SessionTransition *u = seg_at(&th->transitions, i + 1);
            if (u->time_ns < to)
                to = u->time_ns;
        }
        if (to < t->time_ns)
            to = t->time_ns;
        out[t->state & 3u] += to - t->time_ns;
    }
}

/* ------------------------------------------------------------ main test */

static int test_stream(void)
{
    int failures = 0;
    Fixture *f = malloc(sizeof *f);
    Backend *b = start_fake();
    CHECK(b && fixture_init(f));
    if (!b)
        return failures + 1;
    Session *s = &f->s;
    CHECK(pump(s, b, 0, false));
    b->ops->destroy(b);

    SessionSnapshot snap;
    session_snapshot(s, &snap);
    CHECK(snap.time_ns == FAKE_T0_NS + FAKE_DURATION_NS + 1u);
    CHECK(s->stop_reason == STOP_TARGET_EXITED);
    CHECK(s->capture.target_pid == FAKE_PID_TARGET && s->capture.start_ns == FAKE_T0_NS);
    CHECK(s->capture.mode == CAPTURE_LAUNCHED);

    /* counts */
    CHECK(snap.cpu_samples == FAKE_N_CALLBACK_SAMPLES + FAKE_N_WAITER_SAMPLES + FAKE_N_CHILD_SAMPLES);
    CHECK(snap.wait_samples == FAKE_N_WAIT_SAMPLES);
    CHECK(snap.wakeups == FAKE_N_WAKEUPS);
    CHECK(snap.wait_blocks == 0);
    CHECK(snap.threads == 7); /* 6 target and child threads, FAKE_TID_OTHER outside */
    CHECK(snap.processes == 3); /* target, child, outside process */
    CHECK(snap.lost == 1 && ((const SessionLost *)seg_at(&s->lost, 0))->count == 7);
    CHECK(snap.marks == 2); /* started, stopped */
    CHECK(snap.modules == 16 + 0);

    uint32_t pt = find_process(s, FAKE_PID_TARGET), pc = find_process(s, FAKE_PID_CHILD);
    uint32_t po = find_process(s, FAKE_PID_OTHER);
    CHECK(pt != SESSION_NONE && pc != SESSION_NONE && po != SESSION_NONE);
    CHECK(session_process(s, pt)->flags == SESSION_PROC_TARGET);
    CHECK(session_process(s, pc)->flags == SESSION_PROC_CHILD && session_process(s, pc)->parent == pt);
    CHECK(session_process(s, po)->flags == SESSION_PROC_EXTERNAL);
    CHECK(session_process(s, pt)->exited_ns == FAKE_T0_NS + MS(196));
    CHECK(session_process(s, pc)->exited_ns == FAKE_T0_NS + MS(34));
    const SessionString *nm = session_string(s, session_process(s, po)->name);
    CHECK(nm->len == 5 && memcmp(nm->ptr, "other", 5) == 0);
    nm = session_string(s, session_process(s, pt)->name);
    CHECK(nm->len == strlen("/fake/bin/target") || nm->len > 0);

    uint32_t tcb = find_thread(s, FAKE_TID_CALLBACK), twt = find_thread(s, FAKE_TID_WAITER);
    uint32_t tot = find_thread(s, FAKE_TID_OTHER), tc0 = find_thread(s, FAKE_TID_CHILD0);
    uint32_t tc3 = find_thread(s, FAKE_TID_CHILD);
    CHECK(tcb != SESSION_NONE && twt != SESSION_NONE && tot != SESSION_NONE);
    CHECK(tc0 != SESSION_NONE && tc3 != SESSION_NONE);
    CHECK(session_thread(s, tot)->flags == SESSION_THREAD_EXTERNAL);
    CHECK(session_thread(s, tot)->process == po);
    CHECK(session_thread(s, tcb)->process == pt && session_thread(s, tc3)->process == pc);
    CHECK(session_thread(s, tc0)->exited_ns == FAKE_T0_NS + MS(21));
    CHECK(session_thread(s, tc3)->created_ns >= FAKE_T0_NS + MS(21));
    CHECK(seg_count(&session_thread(s, tot)->transitions) == 0);
    CHECK(session_thread(s, tcb)->name != 0);

    /* identical stacks share one node */
    uint32_t leaf_a = SESSION_NONE, leaf_b = SESSION_NONE;
    uint32_t n_a = 0, n_b = 0, cb_samples = 0, others = 0;
    for (uint32_t i = 0; i < snap.cpu_samples; i++) {
        const SessionCpuSample *c = session_cpu_sample(s, i);
        CHECK(i == 0 || c->time_ns >= session_cpu_sample(s, i - 1)->time_ns);
        if (c->thread != tcb)
            continue;
        cb_samples++;
        if (leaf_a == SESSION_NONE || c->node == leaf_a) { leaf_a = c->node; n_a++; }
        else if (leaf_b == SESSION_NONE || c->node == leaf_b) { leaf_b = c->node; n_b++; }
        else others++;
    }
    CHECK(cb_samples == FAKE_N_CALLBACK_SAMPLES && others == 0);
    CHECK((n_a == 108 && n_b == 36) || (n_a == 36 && n_b == 108));
    uint32_t sin_leaf = n_a == 108 ? leaf_a : leaf_b, sqrt_leaf = n_a == 108 ? leaf_b : leaf_a;
    const SessionNode *ns = session_node(s, sin_leaf), *nq = session_node(s, sqrt_leaf);
    CHECK(ns->addr >= fake_func_addr(FAKE_FUNC_BURN_SIN, 0) && ns->depth == 4);
    CHECK(nq->depth == 3 && !(ns->flags & SESSION_NODE_RETURN) && !(nq->flags & SESSION_NODE_RETURN));
    /* the outer two frames of both stacks are the same two nodes */
    const SessionNode *sin_cb = session_node(s, ns->parent);
    CHECK(sin_cb->flags & SESSION_NODE_RETURN);
    CHECK(sin_cb->parent == nq->parent);
    CHECK(session_node(s, nq->parent)->parent == session_node(s, sin_cb->parent)->parent);
    CHECK(nq->module != SESSION_NONE && ns->module == nq->module);
    CHECK(session_module(s, ns->module)->process == pt);
    /* the child's executable sits at the target's base: its own nodes */
    for (uint32_t i = 0; i < snap.cpu_samples; i++) {
        const SessionCpuSample *c = session_cpu_sample(s, i);
        if (c->thread == tc3) {
            CHECK(session_node(s, c->node)->process == pc);
            CHECK(session_module(s, session_node(s, c->node)->module)->process == pc);
        }
    }
    /* few nodes: 3 roots plus the distinct frames */
    CHECK(snap.nodes < 40);
    uint32_t roots = 0;
    for (uint32_t i = 0; i < snap.nodes; i++)
        if (session_node(s, i)->flags & SESSION_NODE_ROOT)
            roots++;
    CHECK(roots == 3);

    /* wake-ups: waker attribution */
    uint32_t by_cb = 0, by_other = 0, intr = 0, to_waiter = 0;
    for (uint32_t i = 0; i < snap.wakeups; i++) {
        const SessionWakeup *w = session_wakeup(s, i);
        if (w->woken == twt) {
            to_waiter++;
            if (w->waker == tcb && w->waker_process == pt && !(w->flags & WAKEUP_IN_INTERRUPT))
                by_cb++;
        } else if (w->woken == tcb && w->waker == tot && w->waker_process == po &&
                   (w->flags & WAKEUP_IN_INTERRUPT)) {
            by_other++;
        }
        if (w->flags & WAKEUP_IN_INTERRUPT)
            intr++;
    }
    CHECK(to_waiter == 36 && by_cb == 36);
    CHECK(by_other == 35 && intr == 35);
    /* wait samples carry the wake-up that ended them */
    uint32_t w_waiter = 0, w_cb = 0, with_wake = 0, unknown = 0;
    for (uint32_t i = 0; i < snap.wait_samples; i++) {
        const SessionWaitSample *w = session_wait_sample(s, i);
        if (w->flags & SAMPLE_WAIT_UNKNOWN) {
            unknown++;
            CHECK(w->wait_ns == 0);
        }
        if (w->wakeup != SESSION_NONE) {
            const SessionWakeup *wu = session_wakeup(s, w->wakeup);
            CHECK(wu->woken == w->thread);
            CHECK(wu->time_ns <= w->time_ns && wu->time_ns >= w->time_ns - w->wait_ns);
            with_wake++;
            if (w->thread == twt) { CHECK(wu->waker == tcb); w_waiter++; }
            if (w->thread == tcb) { CHECK(wu->waker == tot); w_cb++; }
        }
    }
    CHECK(unknown == 1);
    CHECK(w_waiter == 35 && w_cb == 35 && with_wake == 70);

    /* interval totals */
    uint64_t tot_cb[4], tot_wt[4], tot_c3[4];
    interval_totals(s, &snap, tcb, tot_cb);
    interval_totals(s, &snap, twt, tot_wt);
    interval_totals(s, &snap, tc3, tot_c3);
    /* callback: 36 cycles of 4.01 ms on CPU, 4 preemptions of 0.3 ms inside them,
     * 10 ms to 195 ms in all. The waiter runs 0.97 ms per cycle; the loss at
     * 100 ms makes it unknown until its next switch-in (4.02 ms). */
    CHECK(tot_cb[SESSION_STATE_RUNNING] == 36u * 4010000u - 4u * 300000u);
    CHECK(tot_cb[SESSION_STATE_PREEMPTED] == 4u * 300000u);
    CHECK(tot_cb[SESSION_STATE_UNKNOWN] == 0);
    CHECK(tot_cb[SESSION_STATE_RUNNING] + tot_cb[SESSION_STATE_PREEMPTED] +
          tot_cb[SESSION_STATE_WAITING] == MS(185));
    CHECK(tot_wt[SESSION_STATE_RUNNING] == 36u * 970000u);
    CHECK(tot_wt[SESSION_STATE_UNKNOWN] == 4020000u && tot_wt[SESSION_STATE_PREEMPTED] == 0);
    CHECK(tot_wt[SESSION_STATE_RUNNING] + tot_wt[SESSION_STATE_WAITING] +
          tot_wt[SESSION_STATE_UNKNOWN] == MS(195) - (MS(14) + 20000u));
    CHECK(tot_c3[SESSION_STATE_RUNNING] == MS(10) && tot_c3[SESSION_STATE_WAITING] == MS(1));

    /* modules: the child's exec ended its inherited images at 21 ms */
    uint32_t mods[32];
    CHECK(session_modules_at(s, &snap, pc, FAKE_T0_NS + MS(20) + 500000, mods, 32) > 0);
    uint32_t after = session_modules_at(s, &snap, pc, FAKE_T0_NS + MS(25), mods, 32);
    for (uint32_t i = 0; i < after && i < 32; i++)
        CHECK(session_module(s, mods[i])->load_ns >= FAKE_T0_NS + MS(21));
    CHECK(session_map_version(s, pc, FAKE_T0_NS + MS(40)) > session_map_version(s, pc, FAKE_T0_NS + MS(20)));

    session_release(s);
    free(f);
    return failures;
}

/* ----------------------------------------------------- reader thread */

typedef struct {
    Session  *s;
    uint32_t  stop;
    uint64_t  rounds, samples_seen;
    int       failures;
} Reader;

static void *reader_main(void *arg)
{
    Reader *r = arg;
    Session *s = r->s;
    int failures = 0;
    for (;;) {
        uint32_t last = atomic_load_acquire_u32(&r->stop);
        SessionSnapshot snap;
        session_snapshot(s, &snap);
        r->rounds++;
        for (uint32_t i = 0; i < snap.cpu_samples; i++) {
            const SessionCpuSample *c = session_cpu_sample(s, i);
            if (c->time_ns >= snap.time_ns)
                break;
            CHECK(c->thread < snap.threads && c->node < snap.nodes);
            uint32_t n = c->node, prev_depth = UINT32_MAX;
            while (n != SESSION_NONE) {
                CHECK(n < snap.nodes);
                const SessionNode *nd = session_node(s, n);
                CHECK(nd->depth < prev_depth);
                prev_depth = nd->depth;
                n = nd->parent;
            }
            r->samples_seen++;
        }
        for (uint32_t i = 0; i < snap.wait_samples; i++) {
            const SessionWaitSample *w = session_wait_sample(s, i);
            if (w->time_ns >= snap.time_ns)
                break;
            CHECK(w->wakeup == SESSION_NONE || w->wakeup < snap.wakeups);
        }
        for (uint32_t i = 0; i < snap.wakeups; i++) {
            const SessionWakeup *w = session_wakeup(s, i);
            if (w->time_ns >= snap.time_ns)
                break;
            CHECK(w->woken < snap.threads && (w->waker == SESSION_NONE || w->waker < snap.threads));
        }
        for (uint32_t t = 0; t < snap.threads; t++) {
            uint64_t tot[4];
            interval_totals(s, &snap, t, tot);
            const SessionThread *th = session_thread(s, t);
            CHECK(th->process < snap.processes);
            (void)atomic_load_acquire_u32(&th->name);
        }
        for (uint32_t p = 0; p < snap.processes; p++) {
            const SessionProcess *pr = session_process(s, p);
            (void)atomic_load_acquire_u64(&pr->exited_ns);
            (void)atomic_load_acquire_u32(&pr->name);
            if (snap.time_ns)
                (void)session_map_version(s, p, snap.time_ns - 1u);
        }
        for (uint32_t m = 0; m < snap.modules; m++)
            (void)atomic_load_acquire_u64(&session_module(s, m)->unload_ns);
        if (last)
            break;
        os_yield();
    }
    r->failures = failures;
    return NULL;
}

static int test_reader_during_ingest(void)
{
    int failures = 0;
    Fixture *f = malloc(sizeof *f);
    Backend *b = start_fake();
    CHECK(b && fixture_init(f));
    if (!b)
        return failures + 1;
    Reader r = { &f->s, 0, 0, 0, 0 };
    OsThread th;
    CHECK(os_thread_start(&th, reader_main, &r));
    CHECK(pump(&f->s, b, 3, true));
    b->ops->destroy(b);
    atomic_store_release_u32(&r.stop, 1u);
    os_thread_join(&th);
    CHECK(r.failures == 0);
    CHECK(r.rounds > 0 && r.samples_seen > 0);
    CHECK(seg_count(&f->s.cpu_samples) == 190);
    session_release(&f->s);
    free(f);
    return failures;
}


/* Hostile input: the fake stream with one record's type flipped at a time must
 * not crash, and records after the stop or repeated exits change nothing. */
static int test_hostile(void)
{
    int failures = 0;
    Fixture *f = malloc(sizeof *f);
    CHECK(fixture_init(f));
    Session *s = &f->s;

    Backend *b = start_fake();
    unsigned char *buf = malloc(RECORD_SIZE_MAX), *all = malloc(1u << 20);
    size_t total = 0;
    for (int i = 0; b && i < 5000; i++) {
        size_t n = 0;
        if (b->ops->poll(b, buf, RECORD_SIZE_MAX, &n, 10) != BACKEND_OK)
            break;
        memcpy(all + total, buf, n);
        total += n;
    }
    if (b)
        b->ops->destroy(b);
    CHECK(total > 0);

    /* every record: ingest it, flipping the type of every 7th into another type */
    size_t k = 0;
    for (size_t off = 0; off < total; k++) {
        RecordHeader *h = (RecordHeader *)(all + off);
        uint16_t orig = h->type;
        if (k % 7 == 3)
            h->type = (uint16_t)(1u + (orig + k) % 12u);
        CHECK(session_ingest(s, h));
        h->type = orig;
        off += h->size;
        if (k % 20 == 0)
            session_publish(s);
    }
    session_publish(s);
    session_release(s);

    /* after the stop, nothing is appended and the published mark holds */
    CHECK(fixture_init(f));
    b = start_fake();
    CHECK(b != NULL);
    CHECK(pump(s, b, 0, false));
    b->ops->destroy(b);
    SessionSnapshot a, c;
    session_snapshot(s, &a);
    uint32_t tp = find_process(s, FAKE_PID_TARGET);
    int32_t status = session_process(s, tp)->exit_status;
    EventProcessExited ex;
    memset(&ex, 0, sizeof ex);
    ex.h.size = sizeof ex;
    ex.h.type = EVENT_PROCESS_EXITED;
    ex.time_ns = FAKE_T0_NS + MS(10);
    ex.pid = FAKE_PID_TARGET;
    ex.status = 99;
    CHECK(session_ingest(s, &ex.h));
    EventLost lo;
    memset(&lo, 0, sizeof lo);
    lo.h.size = sizeof lo;
    lo.h.type = EVENT_LOST;
    lo.time_ns = FAKE_T0_NS + MS(10);
    CHECK(session_ingest(s, &lo.h));
    session_publish(s);
    session_snapshot(s, &c);
    CHECK(a.time_ns == c.time_ns && a.lost == c.lost && a.cpu_samples == c.cpu_samples &&
          a.threads == c.threads && a.processes == c.processes && a.marks == c.marks &&
          a.wait_samples == c.wait_samples && a.modules == c.modules && a.nodes == c.nodes);
    CHECK(session_process(s, tp)->exit_status == status);
    session_release(s);

    /* a second exit of a live-stream process, an unknown state, a huge wait */
    CHECK(fixture_init(f));
    EventCaptureStarted st;
    memset(&st, 0, sizeof st);
    st.h.size = sizeof st;
    st.h.type = EVENT_CAPTURE_STARTED;
    st.time_ns = 1000;
    st.pid = 7;
    st.rate_hz = 1000;
    st.mode = CAPTURE_LAUNCHED;
    CHECK(session_ingest(s, &st.h));
    EventCaptureState cs;
    memset(&cs, 0, sizeof cs);
    cs.h.size = sizeof cs;
    cs.h.type = EVENT_CAPTURE_STATE;
    cs.time_ns = 1100;
    cs.state = 77;
    cs.rate_hz = 5;
    CHECK(session_ingest(s, &cs.h));
    CHECK(s->state == CAPTURE_RUNNING && s->rate_hz == 1000);
    union { EventSample e; unsigned char raw[sizeof(EventSample) + 8]; } ws;
    memset(&ws, 0, sizeof ws);
    ws.e.h.size = sizeof ws;
    ws.e.h.type = EVENT_SAMPLE;
    ws.e.time_ns = 2000;
    ws.e.tid = 70;
    ws.e.pid = 7;
    ws.e.kind = SAMPLE_WAIT;
    ws.e.wait_ns = 5000; /* longer than the time since time 0 */
    ws.e.frame_count = 1;
    { uint64_t pc = 0x1000; memcpy(ws.raw + sizeof(EventSample), &pc, 8); }
    CHECK(session_ingest(s, &ws.e.h));
    const SessionWaitSample *w = session_wait_sample(s, 0);
    CHECK(w->wait_ns == w->time_ns - 0 && w->wait_ns <= w->time_ns);
    memset(&ex, 0, sizeof ex);
    ex.h.size = sizeof ex;
    ex.h.type = EVENT_PROCESS_EXITED;
    ex.time_ns = 3000;
    ex.pid = 7;
    ex.status = 3;
    CHECK(session_ingest(s, &ex.h));
    ex.time_ns = 4000;
    ex.status = 9;
    CHECK(session_ingest(s, &ex.h));
    CHECK(session_process(s, 0)->exit_status == 3 && session_process(s, 0)->exited_ns == 3000);

    /* set-id message names the process */
    union { EventMessage m; unsigned char raw[sizeof(EventMessage) + 8]; } sm;
    memset(&sm, 0, sizeof sm);
    sm.m.h.size = sizeof sm;
    sm.m.h.type = EVENT_MESSAGE;
    sm.m.time_ns = 4000;
    sm.m.code = MESSAGE_SETID_EXCLUDED;
    sm.m.pid = 7;
    sm.m.text_len = 3;
    memcpy(sm.raw + sizeof(EventMessage), "set", 3);
    CHECK(session_ingest(s, &sm.m.h));
    session_publish(s);
    CHECK(session_process(s, 0)->flags & SESSION_PROC_EXCLUDED);
    CHECK(session_process(s, 0)->flags & SESSION_PROC_TARGET);
    session_release(s);

    free(buf);
    free(all);
    free(f);
    return failures;
}

int test_ingest(void)
{
    int failures = 0;
    failures += test_stream();
    failures += test_reader_during_ingest();
    failures += test_hostile();
    return failures;
}
