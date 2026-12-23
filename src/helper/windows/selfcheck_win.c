/* profiler-helper --selfcheck on Windows: the ETW session of
 * etw_session.c against the real system, each step printed, with the helper
 * itself burning CPU; then one capture through the Backend interface,
 * attached to a burner child (`profiler-helper --selfcheck-burn <ms> <pid>`, so the
 * target is not the process consuming the session). Needs an elevated
 * terminal. Runs about 25 seconds.
 *
 * What the elevated runs settled, and what this checks for it:
 *  - pause: clearing PROFILE in the group masks did not stop SampledProfile;
 *    ControlTraceW(UPDATE) without PROFILE does. The pause phase runs the
 *    session's pause (UPDATE without PROFILE, stack walks off) and fails on
 *    any SampledProfile or StackWalk timed after it, and on a change of the
 *    session's buffer size, maximum buffers or flush timer across pause and
 *    resume; the decoder's drop of what is timed in a pause is checked in the
 *    backend part;
 *  - lost samples: the raw part prints, for SampledProfile of this process and
 *    of the others, where its StackWalk came (after it, before it, kernel part
 *    only, none) and how far behind, and how many records arrived out of time
 *    order; the backend part fails when on-CPU samples are under 80% of what
 *    the burner's busy time predicts or lost stacks are over 10%.
 * Also checked: an empty stack list turns stack walks off, ProcessTrace
 * returns after the stop, the interval is restored and the session gone.
 * No windows.h: everything goes through EtwSys, os_proc and the backend. */
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_proc.h"
#include "base/os_thread.h"
#include "base/os_time.h"

#include "base/os_user.h"
#include "capture/backend.h"
#include "capture/windows/decode.h"
#include "capture/windows/etw_session.h"
#include "capture/windows/etw_sys.h"
#include "capture/windows/etw_types.h"
#include "capture/windows/windows_backend.h"
#include "helper/selfcheck.h"

static volatile sig_atomic_t g_interrupted;
static void on_int(int sig)
{
    signal(sig, on_int); /* the C runtime resets it before the call */
    g_interrupted = 1;
}

static int g_fail;

static void say(bool ok, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("  %-7s ", ok ? "ok" : "FAILED");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    fflush(stdout);
    if (!ok) g_fail = 1;
}

static void info(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("  %-7s ", "info");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    fflush(stdout);
}

static void log_step(void *ctx, const char *step, uint32_t err, const char *detail)
{
    (void)ctx;
    if (err) printf("  %-7s %s (error %u)%s%s\n", "FAILED", step, err, detail ? ": " : "", detail ? detail : "");
    else printf("  %-7s %s%s%s\n", "ok", step, detail ? ": " : "", detail ? detail : "");
    fflush(stdout);
}

/* ------------------------------------------------------------ counting */

#define TID_SLOTS  16384u    /* power of two */
#define SELF_TIDS  64u
#define PAIR_SLOTS (1u << 18) /* power of two */

enum { PAIR_FREE = 0, PAIR_SAMPLE, PAIR_STACK };

/* One SampledProfile waiting for its stack, or a StackWalk that came first,
 * keyed by (thread, event timestamp). */
typedef struct {
    uint64_t ts;
    uint64_t pos;      /* record number */
    uint32_t tid;
    uint8_t  kind;     /* PAIR_* */
    uint8_t  own;      /* of this process (sample: known at the end) */
    uint8_t  kernel;   /* sample: a kernel-only part came */
    uint8_t  done;     /* sample: completed by a user part */
} PairEnt;

typedef struct {
    uint64_t samples, after, before, kernel_only, none;
    uint64_t max_gap_records, max_lag_ns;
} PairCounts;

typedef struct {
    uint64_t after_qpc;  /* count the *_after fields for records at or after this */
    uint64_t records, profile, profile_after, stacks, stacks_after, cswitch, cswitch_after, rundown_done;
    uint64_t out_of_order, max_back_ticks, last_ts;
    uint32_t self_pid;
    uint64_t qpc_freq;
    /* SampledProfile per thread, and the threads of this process (from
     * StackWalk's StackProcess): the samples of this process. */
    uint32_t tid[TID_SLOTS], n[TID_SLOTS];
    uint32_t self_tid[SELF_TIDS], nself;
    PairEnt  pair[PAIR_SLOTS];
    uint32_t npair;
    PairCounts own_pc, other_pc; /* before-stack matches, counted as they happen */
} Counts;

static Counts g_c;

static void counts_reset(Counts *c, uint32_t self_pid, uint64_t qpc_freq, uint64_t after_qpc)
{
    memset(c, 0, sizeof *c);
    c->self_pid = self_pid;
    c->qpc_freq = qpc_freq ? qpc_freq : 1;
    c->after_qpc = after_qpc;
}

static void tid_add(Counts *c, uint32_t tid)
{
    uint32_t h = (tid * 2654435761u) & (TID_SLOTS - 1);
    for (uint32_t i = 0; i < TID_SLOTS; i++, h = (h + 1) & (TID_SLOTS - 1)) {
        if (c->n[h] == 0 || c->tid[h] == tid) {
            c->tid[h] = tid;
            c->n[h]++;
            return;
        }
    }
}

static bool is_self_tid(const Counts *c, uint32_t tid)
{
    for (uint32_t k = 0; k < c->nself; k++)
        if (c->self_tid[k] == tid) return true;
    return false;
}

static uint64_t self_samples(const Counts *c)
{
    uint64_t sum = 0;
    for (uint32_t i = 0; i < TID_SLOTS; i++)
        if (c->n[i] && is_self_tid(c, c->tid[i])) sum += c->n[i];
    return sum;
}

/* The slot of (tid, ts), or a free one; NULL when the table is too full. */
static PairEnt *pair_find(Counts *c, uint32_t tid, uint64_t ts)
{
    uint32_t h = (uint32_t)((ts * 0x9e3779b97f4a7c15ull ^ tid) >> 40) & (PAIR_SLOTS - 1);
    for (uint32_t i = 0; i < 64; i++, h = (h + 1) & (PAIR_SLOTS - 1)) {
        PairEnt *e = &c->pair[h];
        if (e->kind == PAIR_FREE || (e->tid == tid && e->ts == ts)) return e;
    }
    return NULL;
}

static void count(void *arg, const EtwRecord *r)
{
    Counts *c = arg;
    bool after = c->after_qpc && r->ts >= c->after_qpc;
    uint64_t pos = c->records++;
    if (r->ts < c->last_ts) {
        c->out_of_order++;
        if (c->last_ts - r->ts > c->max_back_ticks) c->max_back_ticks = c->last_ts - r->ts;
    } else {
        c->last_ts = r->ts;
    }
    if (r->provider == ETW_PROV_PERFINFO && r->opcode == ETW_OP_SAMPLED_PROFILE) {
        c->profile++;
        c->profile_after += after;
        if (r->user_len < ETW_SP_MIN) return;
        uint32_t tid = etw_rd32(r->user + ETW_SP_TID);
        tid_add(c, tid);
        if (tid == 0) return; /* idle: no stack */
        PairEnt *e = pair_find(c, tid, r->ts);
        if (!e) return;
        if (e->kind == PAIR_STACK) {
            /* its stack came first */
            PairCounts *pc = e->own ? &c->own_pc : &c->other_pc;
            pc->before++;
            e->kind = PAIR_SAMPLE;
            e->done = 1;
            e->pos = pos;
            return;
        }
        if (e->kind == PAIR_FREE) {
            memset(e, 0, sizeof *e);
            e->kind = PAIR_SAMPLE;
            e->tid = tid;
            e->ts = r->ts;
            e->pos = pos;
            c->npair++;
        }
    } else if (r->provider == ETW_PROV_STACKWALK && r->opcode == ETW_OP_STACKWALK) {
        c->stacks++;
        c->stacks_after += after;
        if (r->user_len < ETW_SW_MIN) return;
        uint32_t pid = etw_rd32(r->user + ETW_SW_PID), tid = etw_rd32(r->user + ETW_SW_TID);
        uint64_t ets = etw_rd64(r->user + ETW_SW_EVENT_TS);
        if (pid == c->self_pid && !is_self_tid(c, tid) && c->nself < SELF_TIDS) c->self_tid[c->nself++] = tid;
        bool user = false;
        uint32_t nf = (r->user_len - ETW_SW_FRAMES) / 8u;
        for (uint32_t i = 0; i < nf && !user; i++)
            user = !(etw_rd64(r->user + ETW_SW_FRAMES + 8u * i) & ETW_KERNEL_ADDR);
        PairEnt *e = pair_find(c, tid, ets);
        if (!e) return;
        if (e->kind == PAIR_SAMPLE && !e->done) {
            if (!user) {
                e->kernel = 1;
                return;
            }
            e->done = 1;
            PairCounts *pc = pid == c->self_pid ? &c->own_pc : &c->other_pc;
            pc->after++;
            if (pos - e->pos > pc->max_gap_records) pc->max_gap_records = pos - e->pos;
            uint64_t lag = r->ts > ets ? (r->ts - ets) * 1000000000ull / c->qpc_freq : 0;
            if (lag > pc->max_lag_ns) pc->max_lag_ns = lag;
        } else if (e->kind == PAIR_FREE) {
            /* a stack before its event: kept in case a SampledProfile follows
             * (a CSwitch's stack stays here too) */
            memset(e, 0, sizeof *e);
            e->kind = PAIR_STACK;
            e->tid = tid;
            e->ts = ets;
            e->own = pid == c->self_pid;
            c->npair++;
        }
    } else if (r->provider == ETW_PROV_THREAD && r->opcode == ETW_OP_THREAD_CSWITCH) {
        c->cswitch++;
        c->cswitch_after += after;
    } else if (r->provider == ETW_PROV_EVENTTRACE && r->opcode == ETW_OP_RD_COMPLETE) {
        c->rundown_done++;
    }
}

/* Where the stacks of this phase's SampledProfile records came. */
static void print_pairing(Counts *c)
{
    for (uint32_t i = 0; i < PAIR_SLOTS; i++) {
        PairEnt *e = &c->pair[i];
        if (e->kind != PAIR_SAMPLE) continue;
        PairCounts *pc = is_self_tid(c, e->tid) ? &c->own_pc : &c->other_pc;
        pc->samples++;
        if (!e->done) {
            if (e->kernel) pc->kernel_only++;
            else pc->none++;
        }
    }
    const PairCounts *p[2] = { &c->own_pc, &c->other_pc };
    const char *who[2] = { "this process", "other processes" };
    for (int k = 0; k < 2; k++)
        info("stacks of SampledProfile, %s: %llu samples: %llu stack after it (at most %llu records, %.3f ms later), "
             "%llu stack before it, %llu kernel part only, %llu no stack",
             who[k], (unsigned long long)p[k]->samples, (unsigned long long)p[k]->after,
             (unsigned long long)p[k]->max_gap_records, (double)p[k]->max_lag_ns / 1e6,
             (unsigned long long)p[k]->before, (unsigned long long)p[k]->kernel_only, (unsigned long long)p[k]->none);
    info("delivery order: %llu of %llu records earlier than one before them (at most %.3f ms)%s",
         (unsigned long long)c->out_of_order, (unsigned long long)c->records,
         (double)c->max_back_ticks * 1000.0 / (double)c->qpc_freq,
         c->npair * 4 > PAIR_SLOTS * 3 ? " (pairing table nearly full: counts are partial)" : "");
}

/* Burn CPU for ms milliseconds on this thread and drain every 10 ms. */
static void busy_drain(EtwSession *s, const EtwSys *sys, uint32_t ms, Counts *c)
{
    uint64_t end = sys->mono_ns(sys->ctx) + (uint64_t)ms * 1000000ull, next = 0;
    volatile double x = 1.0;
    for (;;) {
        uint64_t now = sys->mono_ns(sys->ctx);
        if (now >= next) {
            etw_session_drain(s, count, c, 0);
            next = now + 10000000ull;
        }
        if (now >= end || g_interrupted) break;
        for (int i = 0; i < 20000; i++) x = x * 1.0000001 + 0.5;
    }
    etw_session_drain(s, count, c, 0);
}

/* Drain while idle (sleeping), for ms milliseconds. */
static void idle_drain(EtwSession *s, const EtwSys *sys, uint32_t ms, Counts *c)
{
    for (uint32_t t = 0; t < ms && !g_interrupted; t += 10) {
        etw_session_drain(s, count, c, 0);
        sys->sleep_ms(sys->ctx, 10);
    }
    etw_session_drain(s, count, c, 0);
}

static void print_counts(const char *what, const Counts *c)
{
    printf("  %s: %llu records: %llu SampledProfile (%llu of this process, %u threads), %llu StackWalk, "
           "%llu CSwitch\n",
           what, (unsigned long long)c->records, (unsigned long long)c->profile,
           (unsigned long long)self_samples(c), c->nself, (unsigned long long)c->stacks,
           (unsigned long long)c->cswitch);
    fflush(stdout);
}

typedef struct {
    const char *name;   /* exact name, or NULL: any profiler-<self pid>-* */
    uint32_t    self_pid;
    bool        found;
} FindSession;

static void find_session(void *arg, const char *name)
{
    FindSession *f = arg;
    uint32_t pid = 0;
    if (f->name ? !strcmp(f->name, name) : (etw_session_name_parse(name, &pid) && pid == f->self_pid))
        f->found = true;
}

/* The interval and the sessions after a teardown. */
static void check_released(const EtwSys *sys, uint32_t before, const char *name, const char *when)
{
    uint32_t now = 0;
    uint32_t e = sys->interval_get(sys->ctx, &now);
    say(e == 0 && now == before, "%s: profile interval %u (was %u before the check)", when, now, before);
    FindSession f = { name, sys->self_pid(sys->ctx), false };
    e = sys->list_sessions(sys->ctx, find_session, &f);
    say(e == 0 && !f.found, "%s: session %s %s", when, name ? name : "profiler-<this pid>-*",
        e ? "not listed (QueryAllTracesW failed)" : f.found ? "STILL RUNS" : "gone");
}

/* ------------------------------------------------------------ session layer */

/* The session ended under us: stopped by another tool (logman, xperf), so
 * ProcessTrace returned or the query no longer finds it. */
static bool session_gone(EtwSession *s)
{
    uint64_t inc = 0;
    return etw_session_consumer_finished(s, NULL) || etw_session_query(s, &inc) == ETW_ERR_NOT_FOUND;
}

/* One pause candidate: busy 1 s and idle 1.5 s after the call, counting what
 * is timed 10 ms after it. */
static void measure_paused(EtwSession *s, const EtwSys *sys, const char *how, uint32_t err)
{
    uint64_t freq = sys->qpc_freq(sys->ctx);
    counts_reset(&g_c, sys->self_pid(sys->ctx), freq, sys->qpc(sys->ctx) + freq / 100);
    busy_drain(s, sys, 1000, &g_c);
    idle_drain(s, sys, 1500, &g_c);
    info("pause by %s%s: %llu SampledProfile timed after the call + 10 ms (0: it stops sampling), %llu StackWalk, "
         "%llu CSwitch", how, err ? " (REFUSED)" : "", (unsigned long long)g_c.profile_after,
         (unsigned long long)g_c.stacks_after, (unsigned long long)g_c.cswitch_after);
    if (err) info("  the call returned error %u", err);
}

/* Returns 3 when the session is in use, 4 when it was stopped by another tool
 * during the check (the interval, machine-wide and ours, is still put back), 1
 * when the setup failed, else 0. */
static int check_session(const EtwSys *sys, uint32_t interval_before)
{
    uint32_t self = sys->self_pid(sys->ctx);
    uint64_t freq = sys->qpc_freq(sys->ctx);
    EtwSession s;
    etw_session_init(&s, sys);
    s.log = log_step;
    printf("\nsetup (1000 Hz, wait stacks on, %u cpus):\n", sys->ncpu(sys->ctx));
    BackendStatus st = etw_session_start(&s, 1000, true);
    if (st == BACKEND_ERR_IN_USE) {
        char line[256];
        etw_session_error_line(&s, line, sizeof line);
        printf("\nSESSION IN USE: %s. Nothing was changed.\n", line);
        return 3;
    }
    if (st != BACKEND_OK) {
        char line[256];
        etw_session_error_line(&s, line, sizeof line);
        say(false, "setup stopped: %s; everything was torn down", line);
        return 1;
    }
    char name[ETW_SESSION_NAME_MAX];
    memcpy(name, s.name, sizeof name);
    uint32_t e = 0;
    say(true, "session %s started (interval %u, %u Hz in effect)", name, s.interval, s.rate_hz);

    printf("\nsampling (busy for 1000 ms at 1000 Hz, then 1.2 s to read the rest):\n");
    counts_reset(&g_c, self, freq, 0);
    busy_drain(&s, sys, 1000, &g_c);
    idle_drain(&s, sys, 1200, &g_c); /* what FlushTimer (1 s) still holds */
    print_counts("read", &g_c);
    print_pairing(&g_c);
    uint64_t own = self_samples(&g_c);
    say(own >= 700 && own <= 1300, "samples of this process: %llu (expect about 1000)", (unsigned long long)own);
    say(g_c.stacks > 0 && g_c.cswitch > 0, "StackWalk and CSwitch records arrive");
    say(g_c.rundown_done >= 1, "rundown complete (EventTrace RDComplete) seen");
    if (session_gone(&s)) goto taken;

    printf("\npause (ControlTraceW(UPDATE) without PROFILE, stack walks off: the backend's pause; busy 1 s, idle "
           "1.5 s):\n");
    uint64_t qinc = 0;
    uint32_t qe0 = etw_session_query(&s, &qinc);
    EtwCounters before_pause = s.counters;
    say(qe0 == 0, "session before the pause: buffers of %u KB, at most %u, flush timer %u s", before_pause.buffer_kb,
        before_pause.max_buffers, before_pause.flush_s);
    BackendStatus ps = etw_session_pause(&s);
    say(ps == BACKEND_OK && s.pause_updated && !s.pause_refused, "pause accepted by the session%s",
        s.pause_refused ? " (a change REFUSED: the decoder's drop alone pauses)"
        : !s.pause_updated ? " (by group masks: ControlTraceW(UPDATE) unavailable)" : "");
    measure_paused(&s, sys, "ControlTraceW(UPDATE) without PROFILE and stack walks off", 0);
    say(g_c.profile_after == 0, "SampledProfile timed after the pause + 10 ms: %llu (expect 0)",
        (unsigned long long)g_c.profile_after);
    say(g_c.stacks_after == 0, "StackWalk timed after the pause + 10 ms: %llu (expect 0: the empty stack list turns "
        "walks off)", (unsigned long long)g_c.stacks_after);
    say(g_c.cswitch_after > 0, "CSwitch still arrives while paused: %llu", (unsigned long long)g_c.cswitch_after);
    if (session_gone(&s)) goto taken;

    printf("\nresume at 100 Hz (busy 1000 ms):\n");
    BackendStatus rs = etw_session_set_rate(&s, 100);
    say(rs == BACKEND_OK && s.rate_hz == 100 && s.interval == 100000,
        "rate 100 Hz set while paused (interval %u, reads back %u)", s.interval, s.interval_read);
    rs = etw_session_resume(&s);
    say(rs == BACKEND_OK, "resume (UPDATE back to the capture flags, then stack walks and group masks set again)");
    counts_reset(&g_c, self, freq, sys->qpc(sys->ctx));
    busy_drain(&s, sys, 1000, &g_c);
    idle_drain(&s, sys, 1200, &g_c); /* what FlushTimer still holds */
    print_counts("read", &g_c);
    own = self_samples(&g_c);
    say(own >= 50 && own <= 150, "samples of this process: %llu (expect about 100)", (unsigned long long)own);
    say(g_c.stacks > 0, "StackWalk arrives again after the resume: %llu", (unsigned long long)g_c.stacks);
    uint32_t qe1 = etw_session_query(&s, &qinc);
    say(qe1 == 0 && s.counters.buffer_kb == before_pause.buffer_kb && s.counters.max_buffers == before_pause.max_buffers &&
            s.counters.flush_s == before_pause.flush_s,
        "session after the resume: buffers of %u KB, at most %u, flush timer %u s (expect as before the pause)",
        s.counters.buffer_kb, s.counters.max_buffers, s.counters.flush_s);
    if (session_gone(&s)) goto taken;

    printf("\nrate 10 kHz asked (busy 1000 ms):\n");
    rs = etw_session_set_rate(&s, 10000);
    say(rs == BACKEND_OK && s.rate_hz == ETW_RATE_MAX_HZ && s.interval == ETW_INTERVAL_AT_MAX,
        "clamped: %u Hz in effect, interval %u (reads back %u)", s.rate_hz, s.interval, s.interval_read);
    counts_reset(&g_c, self, freq, 0);
    busy_drain(&s, sys, 1000, &g_c);
    idle_drain(&s, sys, 1200, &g_c);
    print_counts("read", &g_c);
    print_pairing(&g_c);
    own = self_samples(&g_c);
    say(own >= 4900 && own <= 8600, "samples of this process: %llu (expect about 8190: ETW's 0.1221 ms floor)",
        (unsigned long long)own);

    uint64_t inc = 0;
    if (etw_session_consumer_finished(&s, NULL)) goto taken;
    uint32_t qe = etw_session_query(&s, &inc);
    if (qe == ETW_ERR_NOT_FOUND) goto taken;
    say(qe == 0, "ControlTraceW(QUERY): events lost %llu, real-time buffers lost %llu, buffers %u (%u free)",
        (unsigned long long)s.counters.events_lost, (unsigned long long)s.counters.rt_buffers_lost,
        s.counters.buffers, s.counters.free_buffers);

    printf("\nstop and teardown:\n");
    e = etw_session_stop_trace(&s, &inc);
    say(e == 0, "session stopped and interval put back");
    uint64_t t0 = sys->mono_ns(sys->ctx);
    uint32_t run_err = 0;
    counts_reset(&g_c, self, freq, 0);
    while (!etw_session_consumer_finished(&s, &run_err) && sys->mono_ns(sys->ctx) - t0 < 5000000000ull) {
        etw_session_drain(&s, count, &g_c, 0);
        sys->sleep_ms(sys->ctx, 5);
    }
    etw_session_drain(&s, count, &g_c, 0);
    bool fin = etw_session_consumer_finished(&s, NULL);
    say(fin, "ProcessTrace returned by itself %.0f ms after the stop (error %u), %llu records after the stop",
        (double)(sys->mono_ns(sys->ctx) - t0) / 1e6, run_err, (unsigned long long)g_c.records);
    printf("  ring: %llu records, peak %llu bytes, %llu waits, %llu dropped\n", (unsigned long long)s.ring_records,
           (unsigned long long)s.ring_peak, (unsigned long long)s.ring_waits, (unsigned long long)s.ring_dropped);
    e = etw_session_teardown(&s);
    say(e == 0 && !s.configured, "teardown complete");
    check_released(sys, interval_before, name, "after teardown");
    return 0;

taken:
    printf("\nSESSION TAKEN: the trace session %s was stopped by another tool during the check\n", name);
    e = etw_session_teardown(&s);
    say(e == 0, "teardown (the profile interval put back)");
    check_released(sys, interval_before, name, "after teardown");
    return 4;
}

/* ------------------------------------------------------------ backend */

typedef struct {
    uint32_t target;
    unsigned started, exec, states, stopped, messages, samples, waits, modules_at_start, threads, lost_stack, other;
    unsigned samples_in_pause;
    uint64_t lost_stack_count;
    uint32_t started_rate, last_rate, reason, exec_len;
    bool     order_ok, saw_pause, paused;
    uint64_t last_ns;
} Stream;

static void stream_take(Stream *s, const void *buf, size_t len)
{
    for (size_t off = 0; off + sizeof(RecordHeader) <= len;) {
        const RecordHeader *h = (const RecordHeader *)(const void *)((const uint8_t *)buf + off);
        uint64_t t;
        memcpy(&t, (const uint8_t *)h + sizeof *h, 8);
        if (t < s->last_ns) s->order_ok = false;
        s->last_ns = t;
        switch (h->type) {
        case EVENT_CAPTURE_STARTED: {
            const EventCaptureStarted *e = (const void *)h;
            s->started++;
            s->started_rate = e->rate_hz;
            if (e->pid != s->target || e->mode != CAPTURE_ATTACHED) s->other++;
            break;
        }
        case EVENT_PROCESS_EXEC:
            s->exec++;
            s->exec_len = ((const EventProcessExec *)(const void *)h)->path_len;
            break;
        case EVENT_CAPTURE_STATE: {
            const EventCaptureState *e = (const void *)h;
            s->states++;
            s->last_rate = e->rate_hz;
            s->paused = e->state == CAPTURE_PAUSED;
            if (s->paused) s->saw_pause = true;
            break;
        }
        case EVENT_CAPTURE_STOPPED:
            s->stopped++;
            s->reason = ((const EventCaptureStopped *)(const void *)h)->reason;
            break;
        case EVENT_MESSAGE: {
            const EventMessage *m = (const void *)h;
            s->messages++;
            printf("  message (code %u, severity %u): %.*s\n", m->code, m->severity, (int)m->text_len, m->text);
            break;
        }
        case EVENT_SAMPLE: {
            const EventSample *e = (const void *)h;
            if (s->paused) s->samples_in_pause++;
            if (e->pid != s->target) break;
            if (e->kind == SAMPLE_ON_CPU) s->samples++;
            else s->waits++;
            break;
        }
        case EVENT_MODULE_LOADED:
            if (((const EventModule *)(const void *)h)->flags & MODULE_AT_START) s->modules_at_start++;
            break;
        case EVENT_THREAD_CREATED:
            s->threads++;
            break;
        case EVENT_LOST: {
            const EventLost *l = (const void *)h;
            if (l->flags & LOST_STACK) {
                s->lost_stack++;
                s->lost_stack_count += l->count;
            }
            break;
        }
        default:
            break;
        }
        off += h->size;
        if (h->size == 0) break;
    }
}

static uint64_t g_buf[RECORD_SIZE_MAX / 8];

/* Poll the backend every 10 ms for ms (this process sleeps; the burner
 * burns). */
static BackendStatus poll_for(Backend *b, const EtwSys *sys, uint32_t ms, Stream *st)
{
    uint64_t end = sys->mono_ns(sys->ctx) + (uint64_t)ms * 1000000ull;
    BackendStatus r = BACKEND_OK;
    while (!g_interrupted && sys->mono_ns(sys->ctx) < end) {
        size_t len = 0;
        r = b->ops->poll(b, g_buf, sizeof g_buf, &len, 10);
        stream_take(st, g_buf, len);
        if (r != BACKEND_OK) return r;
    }
    return r;
}

#define BURN_MS 9000u

/* Returns 4 when the session was stopped by another tool, else 0. */
static int check_backend(const EtwSys *sys, uint32_t interval_before)
{
    printf("\nbackend interface (attach to a burner child at 1000 Hz with wait stacks, 2 s; pause 1 s; resume; rate "
           "500 Hz; rate 10 kHz asked, 2 s; stop):\n");
    char self_path[1024];
    if (os_proc_self_path(self_path, sizeof self_path) != OS_OK) {
        say(false, "this program's path");
        return 0;
    }
    char ms[16], parent[16];
    snprintf(ms, sizeof ms, "%u", BURN_MS);
    snprintf(parent, sizeof parent, "%u", sys->self_pid(sys->ctx));
    const char *argv[] = { self_path, "--selfcheck-burn", ms, parent, NULL };
    OsProc child;
    if (os_proc_spawn(&child, self_path, argv) != OS_OK) {
        say(false, "start the burner child");
        return 0;
    }
    sys->sleep_ms(sys->ctx, 100);
    BackendStatus st;
    Backend *b = win_backend_create(sys, &st);
    OsUser me;
    bool have_me = os_user_current(&me) == OS_OK;
    int ret = 0;
    if (!b || !have_me) {
        say(false, "create (status %d), this process's user", st);
        goto out;
    }
    win_backend_set_log(b, stdout);
    CaptureConfig cfg = { 1000, CAPTURE_WAIT_STACKS, &me };
    st = b->ops->attach(b, &cfg, child.pid);
    if (st != BACKEND_OK) {
        char line[256];
        backend_native_start_error(b, line, sizeof line);
        say(false, "attach to pid %u: status %d: %s", child.pid, st, line);
        goto out;
    }
    say(true, "attach to the burner, pid %u", child.pid);
    Stream s;
    memset(&s, 0, sizeof s);
    s.order_ok = true;
    s.target = child.pid;
    uint64_t t0 = sys->mono_ns(sys->ctx);
    BackendStatus r = poll_for(b, sys, 2000, &s);
    uint64_t run1 = sys->mono_ns(sys->ctx) - t0;
    say(b->ops->pause(b) == BACKEND_OK, "pause");
    if (r == BACKEND_OK) r = poll_for(b, sys, 1000, &s);
    say(b->ops->resume(b) == BACKEND_OK, "resume");
    say(b->ops->set_rate(b, 500) == BACKEND_OK, "set_rate 500");
    uint64_t t2 = sys->mono_ns(sys->ctx);
    say(b->ops->set_rate(b, 10000) == BACKEND_OK, "set_rate 10000");
    if (r == BACKEND_OK) r = poll_for(b, sys, 2000, &s);
    uint64_t run2 = sys->mono_ns(sys->ctx) - t2;
    say(r == BACKEND_OK, "the capture ran to the stop (poll status %d)", r);
    say(b->ops->stop(b) == BACKEND_OK, "stop");
    for (int i = 0; i < 10000 && r == BACKEND_OK; i++) {
        size_t len = 0;
        r = b->ops->poll(b, g_buf, sizeof g_buf, &len, 10);
        stream_take(&s, g_buf, len);
    }
    say(r == BACKEND_END, "poll reached the end");
    if (s.reason == STOP_TAKEN) {
        printf("\nSESSION TAKEN: the backend's trace session was stopped by another tool during the check\n");
        ret = 4;
        goto out;
    }
    EtwDecodeStats ds;
    win_backend_stats(b, &ds);
    double predicted = 1000.0 * (double)run1 / 1e9 + (double)ETW_RATE_MAX_HZ * (double)run2 / 1e9;
    say(s.started == 1 && s.started_rate == 1000 && s.exec == 1 && s.exec_len > 0 && s.other == 0,
        "started at 1000 Hz with the exec (%u started, %u exec, path %u bytes)", s.started, s.exec, s.exec_len);
    say(s.threads > 0 && s.modules_at_start > 0, "attach seed: %u threads, %u modules at start", s.threads,
        s.modules_at_start);
    say(s.samples >= predicted * 0.8, "on-CPU samples of the burner: %u, %.0f%% of the %.0f its busy time predicts "
        "(expect at least 80%%)", s.samples, predicted > 0 ? 100.0 * s.samples / predicted : 0.0, predicted);
    uint64_t taken = (uint64_t)s.samples + s.waits + s.lost_stack_count;
    say(s.lost_stack_count * 10 <= taken,
        "samples dropped without their stack: %llu in %u records, %.1f%% of %llu samples taken (%u on-CPU and %u wait "
        "sent; expect at most 10%%)", (unsigned long long)s.lost_stack_count, s.lost_stack,
        taken ? 100.0 * (double)s.lost_stack_count / (double)taken : 0.0, (unsigned long long)taken, s.samples, s.waits);
    say(s.samples_in_pause == 0, "samples between the paused and running records: %u (expect 0)", s.samples_in_pause);
    /* The source stops (UPDATE without PROFILE): only the moments the pause
     * and resume calls take may hold a few SampledProfile (1000 Hz: about one
     * per ms). Wait samples, switches and wake-ups go on, since CSwitch does. */
    say(ds.samples_paused <= 25, "on-CPU samples timed inside the pause: %llu (expect a handful at most: the "
        "pause stops ETW's sampling)", (unsigned long long)ds.samples_paused);
    info("timed inside the pause and dropped by the decoder: %llu wait samples, %llu switches and wake-ups (CSwitch "
         "goes on while paused); %llu records dropped by output order", (unsigned long long)ds.waits_paused,
         (unsigned long long)ds.events_paused, (unsigned long long)ds.paused_by_order);
    say(s.states == 4 && s.saw_pause && s.last_rate == ETW_RATE_MAX_HZ,
        "state records: %u (paused, running, 500, then %u Hz in effect)", s.states, s.last_rate);
    say(s.stopped == 1 && s.reason == STOP_REQUESTED, "stopped (reason %u)", s.reason);
    say(s.order_ok, "time never decreases");
    say(ds.bad_layout == 0, "event layouts all read (bad layout %llu)", (unsigned long long)ds.bad_layout);
    info("decoder: lost stacks %llu (stream %llu, quiet %llu, flush %llu, skipped %llu), orphaned stacks %llu, records "
         "out of order %llu (max %.1f ms), output raised after an early insert %llu, pending forced %llu",
         (unsigned long long)ds.lost_stacks, (unsigned long long)ds.lost_stacks_stream,
         (unsigned long long)ds.lost_stacks_quiet, (unsigned long long)ds.lost_stacks_flush,
         (unsigned long long)ds.lost_stacks_skipped, (unsigned long long)ds.stacks_orphaned,
         (unsigned long long)ds.steps_back, (double)ds.max_step_back_ns / 1e6, (unsigned long long)ds.emit_steps_back,
         (unsigned long long)ds.pending_forced);
out:
    if (b) b->ops->destroy(b);
    if (have_me) os_user_release(&me);
    os_proc_terminate(&child);
    if (os_proc_wait(&child, 5000, NULL) != OS_PROC_EXITED) os_proc_release(&child); /* EXITED closed it */
    if (ret == 0 || ret == 4) check_released(sys, interval_before, NULL, "after the backend's stop");
    return ret;
}

/* The burner the backend part attaches to: one thread on the CPU for ms, or
 * until the selfcheck (parent_pid) is gone, checked every 100 ms, so a
 * killed selfcheck leaves no burner behind. */
int helper_selfcheck_burn(uint32_t ms, uint32_t parent_pid)
{
    const EtwSys *sys = etw_sys_win32();
    uint64_t start = os_mono_ms(), end = start + ms, next = start + 100;
    volatile double x = 1.0;
    for (uint64_t now = start; now < end; now = os_mono_ms()) {
        if (now >= next) {
            if (!sys->pid_alive(sys->ctx, parent_pid)) return 1;
            next = now + 100;
        }
        for (int i = 0; i < 20000; i++) x = x * 1.0000001 + 0.5;
    }
    return 0;
}

int helper_selfcheck(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    const EtwSys *sys = etw_sys_win32();
    printf("profiler-helper selfcheck: Windows, pid %u\n", sys->self_pid(sys->ctx));
    OsUser me;
    uint32_t integrity = 0;
    if (os_user_current(&me) == OS_OK) {
        integrity = os_user_integrity(&me);
        os_user_release(&me);
    }
    if (integrity < 0x3000u) {
        printf("  FAILED  not elevated (integrity 0x%x): run it from an administrator terminal\n", integrity);
        return 1;
    }
    say(true, "elevated (integrity 0x%x)", integrity);
    uint32_t before = 0;
    uint32_t e = sys->interval_get(sys->ctx, &before);
    say(e == 0, "profile interval before: %u (100 ns units)", before);
    if (e) return 1;

    void (*old_int)(int) = signal(SIGINT, on_int);
    void (*old_brk)(int) = signal(SIGBREAK, on_int);
    int r = check_session(sys, before);
    if (r == 0 && !g_interrupted) r = check_backend(sys, before);
    signal(SIGINT, old_int == SIG_ERR ? SIG_DFL : old_int);
    signal(SIGBREAK, old_brk == SIG_ERR ? SIG_DFL : old_brk);
    if (g_interrupted) {
        printf("\ninterrupted: torn down\n");
        return 1;
    }
    if (r == 3 || r == 4) return r;
    printf("\nRESULT: %s\n", g_fail || r ? "FAIL" : "PASS");
    return g_fail || r ? 1 : 0;
}
