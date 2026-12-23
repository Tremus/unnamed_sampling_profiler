/* profiler-helper --selfcheck on macOS: the setup and teardown of
 * kd_session.c against the real kernel, printing each step, with the helper
 * itself as the sampled process; then one short capture through the Backend
 * interface. Needs root. Runs about two seconds. */
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "capture/backend.h"
#include "capture/macos/kd_session.h"
#include "capture/macos/kd_sys.h"
#include "capture/macos/macos_backend.h"
#include "helper/selfcheck.h"

static volatile sig_atomic_t g_interrupted;
static void on_int(int sig) { (void)sig; g_interrupted = 1; }

static int g_fail;

static void say(bool ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say(bool ok, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("  %-7s ", ok ? "ok" : "FAILED");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    if (!ok) g_fail = 1;
}

static void log_step(void *ctx, const char *step, int err)
{
    (void)ctx;
    if (err) printf("  %-7s %s (errno %d: %s)\n", "FAILED", step, err, strerror(err));
    else printf("  %-7s %s\n", "ok", step);
    fflush(stdout);
}

typedef struct {
    uint64_t events, timer_stacks, wait_stacks, sched, intr, dyld, proc, lost;
} Counts;

static void count(Counts *c, const KdBuf *ev, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint32_t id = ev[i].debugid & KDBG_EVENTID_MASK;
        c->events++;
        if (id == KD_EV_GEN_EVENT && (ev[i].debugid & DBG_FUNC_START)) {
            if (ev[i].arg2 == KD_ACTION_TIMER) c->timer_stacks++;
            else if (ev[i].arg2 == KD_ACTION_WAIT) c->wait_stacks++;
        } else if (id == KD_EV_LOST_EVENTS) c->lost++;
        else if (KDBG_CLASS(id) == DBG_MACH && KDBG_SUBCLASS(id) == DBG_MACH_SCHED) c->sched++;
        else if (KDBG_CLASS(id) == DBG_MACH && KDBG_SUBCLASS(id) == DBG_MACH_EXCP_INTR) c->intr++;
        else if (KDBG_CLASS(id) == DBG_DYLD) c->dyld++;
        else if (KDBG_CLASS(id) == DBG_BSD && KDBG_SUBCLASS(id) == DBG_BSD_PROC) c->proc++;
    }
}

static KdBuf g_rd[16384];

/* Burn CPU for ms milliseconds (so the timer action, filtered to our own pid,
 * has something to sample) and read the buffer every 10 ms. KDS_ERROR also
 * when interrupted. */
static KdsResult busy_read(KdSession *s, const KdSys *sys, uint32_t ms, Counts *c)
{
    uint32_t nu, de;
    sys->timebase(sys->ctx, &nu, &de);
    uint64_t start = kd_ticks_to_ns(sys->now_ticks(sys->ctx), nu, de);
    uint64_t end = start + (uint64_t)ms * 1000000ull, next = start;
    volatile double x = 1.0;
    for (;;) {
        uint64_t now = kd_ticks_to_ns(sys->now_ticks(sys->ctx), nu, de);
        if (now >= next || now >= end) {
            for (;;) {
                size_t n = 0;
                KdsResult r = kds_read(s, g_rd, sizeof g_rd / sizeof g_rd[0], &n);
                if (r != KDS_OK) {
                    say(false, "KERN_KDREADTR (%s, errno %d)", r == KDS_TAKEN ? "session taken" : "error", s->err);
                    return r;
                }
                count(c, g_rd, n);
                if (n < sizeof g_rd / sizeof g_rd[0]) break;
            }
            next = now + 10000000ull;
        }
        if (now >= end || g_interrupted) return g_interrupted ? KDS_ERROR : KDS_OK;
        for (int i = 0; i < 20000; i++) x = x * 1.0000001 + 0.5;
    }
}

static void print_counts(const char *what, const Counts *c)
{
    printf("  %s: %llu events: %llu timer stacks, %llu wait stacks, %llu scheduler, %llu interrupt, "
           "%llu dyld, %llu process, %llu lost-event records\n",
           what, (unsigned long long)c->events, (unsigned long long)c->timer_stacks,
           (unsigned long long)c->wait_stacks, (unsigned long long)c->sched, (unsigned long long)c->intr,
           (unsigned long long)c->dyld, (unsigned long long)c->proc, (unsigned long long)c->lost);
}

static void print_bufinfo(const char *when, const KdSys *sys)
{
    KdBufInfo i;
    memset(&i, 0, sizeof i);
    int e = sys->kd_getbuf(sys->ctx, &i);
    if (e) printf("  %s: KERN_KDGETBUF failed (errno %d: %s)\n", when, e, strerror(e));
    else
        printf("  %s: buffer %d events, logging %s, flags 0x%x, ktrace owner pid %d\n", when, i.nkdbufs,
               i.nolog ? "off" : "on", i.flags, i.bufid);
}

/* The session layer, step by step. Returns 3 when the session is in use. */
static int check_session(const KdSys *sys)
{
    int32_t self = (int32_t)getpid();
    KdSession s;
    kds_init(&s, sys);
    s.log = log_step;

    printf("\nsession before:\n");
    print_bufinfo("kdebug", sys);
    printf("\nsetup (timer and wait actions on own pid %d, 1000 Hz, buffer %d events for %u cpus):\n", (int)self,
           kds_buffer_events(sys->ncpu(sys->ctx)), sys->ncpu(sys->ctx));
    BackendStatus st = kds_start(&s, self, 1000, true);
    if (st == BACKEND_ERR_IN_USE) {
        printf("\nSESSION IN USE: another tool");
        if (s.holder_pid > 0) printf(" (pid %d)", (int)s.holder_pid);
        printf(" holds the system trace session (%s returned EBUSY). Nothing was changed.\n"
               "Stop that tool (fs_usage, Instruments, ktrace, another profiler) and run again.\n",
               s.failed_step ? s.failed_step : "setup");
        return 3;
    }
    if (st != BACKEND_OK) {
        say(false, "setup stopped at %s (errno %d: %s); everything was torn down",
            s.failed_step ? s.failed_step : "?", s.err, strerror(s.err));
        print_bufinfo("after teardown", sys);
        return 1;
    }
    if (s.held_before)
        printf("  note    another tool had the session (owner pid %d); taken over, released at the end\n",
               (int)s.holder_pid);
    say(s.typefilter_ok, "type filter accepted");
    say(s.wait_stacks, "wait stacks accepted");
    print_bufinfo("after setup", sys);
    say(s.owner_known, "KERN_KDGETBUF names this process (pid %d) as the ktrace owner%s", (int)self,
        s.owner_known ? "" : ": session-taken detection falls back to buffer removal");

    KdsResult rr = KDS_OK;
    Counts c;
    memset(&c, 0, sizeof c);
    printf("\nsampling (busy for 500 ms at 1000 Hz):\n");
    if ((rr = busy_read(&s, sys, 500, &c)) != KDS_OK) goto stopped;
    print_counts("read", &c);
    say(c.timer_stacks >= 100, "timer stacks for own pid: %llu (expect about 500)", (unsigned long long)c.timer_stacks);
    say(c.sched > 0, "scheduler events present");
    say(c.intr > 0, "interrupt brackets present");
    say(c.lost == 0, "no lost-event records");

    printf("\npause (kperf_sample_set(0), kdebug keeps logging, 300 ms):\n");
    say(kds_sampling(&s, false) == BACKEND_OK, "pause");
    memset(&c, 0, sizeof c);
    if ((rr = busy_read(&s, sys, 300, &c)) != KDS_OK) goto stopped;
    print_counts("read", &c);
    say(c.timer_stacks <= 2, "timer stacks while paused: %llu (expect 0)", (unsigned long long)c.timer_stacks);
    say(c.sched > 0, "scheduler events still arrive");

    printf("\nresume at 100 Hz (500 ms):\n");
    say(kds_set_rate(&s, 100) == BACKEND_OK, "rate 100 Hz set while paused");
    say(kds_sampling(&s, true) == BACKEND_OK, "resume");
    memset(&c, 0, sizeof c);
    if ((rr = busy_read(&s, sys, 500, &c)) != KDS_OK) goto stopped;
    print_counts("read", &c);
    say(c.timer_stacks >= 20 && c.timer_stacks <= 120, "timer stacks: %llu (expect about 50)",
        (unsigned long long)c.timer_stacks);
    rr = kds_check(&s);
    say(rr == KDS_OK, "session still ours");

stopped:
    if (rr == KDS_TAKEN) {
        /* Not ours any more: tearing down would reset the new owner's trace. */
        kds_abandon(&s);
        printf("\nSESSION TAKEN: another tool (or the kernel) took the trace session during the check; "
               "not restored, the new owner's settings were left alone\n");
        print_bufinfo("now", sys);
        return 4;
    }
    printf("\nteardown:\n");
    int e = kds_teardown(&s);
    say(e == 0, "teardown complete");
    KdBufInfo after;
    memset(&after, 0, sizeof after);
    sys->kd_getbuf(sys->ctx, &after);
    print_bufinfo("after teardown", sys);
    say(after.nkdbufs == 0, "trace buffer released");
    say(after.bufid != self, "ktrace ownership released");
    return 0;
}

/* The same through the Backend interface: control events in the stream. */
static void check_backend(const KdSys *sys)
{
    printf("\nbackend interface (attach to own pid, pause, resume, rate 500 Hz, stop):\n");
    BackendStatus st;
    Backend *b = mac_backend_create(sys, &st);
    if (!b) {
        say(false, "create (status %d)", st);
        return;
    }
    static uint64_t buf[RECORD_SIZE_MAX / 8];
    unsigned started = 0, states = 0, stopped = 0, messages = 0, other = 0, reason = 0;
    CaptureConfig cfg = { 1000, CAPTURE_WAIT_STACKS };
    st = b->ops->attach(b, &cfg, (uint32_t)getpid());
    if (st != BACKEND_OK) {
        const char *step;
        int err, holder;
        mac_backend_start_error(b, &step, &err, &holder);
        say(false, "attach: status %d at %s (errno %d)", st, step ? step : "?", err);
        b->ops->destroy(b);
        return;
    }
    say(true, "attach");
    say(b->ops->pause(b) == BACKEND_OK, "pause");
    say(b->ops->resume(b) == BACKEND_OK, "resume");
    say(b->ops->set_rate(b, 500) == BACKEND_OK, "set_rate 500");
    say(b->ops->stop(b) == BACKEND_OK, "stop");
    for (int i = 0; i < 1000; i++) {
        size_t len = 0;
        st = b->ops->poll(b, buf, sizeof buf, &len, 0);
        for (size_t off = 0; off < len;) {
            const RecordHeader *h = (const RecordHeader *)(const void *)((const uint8_t *)buf + off);
            if (h->type == EVENT_CAPTURE_STARTED) started++;
            else if (h->type == EVENT_CAPTURE_STATE) states++;
            else if (h->type == EVENT_CAPTURE_STOPPED) {
                stopped++;
                reason = ((const EventCaptureStopped *)(const void *)h)->reason;
            } else if (h->type == EVENT_MESSAGE) {
                const EventMessage *m = (const EventMessage *)(const void *)h;
                messages++;
                printf("  message (code %u, severity %u): %.*s\n", m->code, m->severity, (int)m->text_len, m->text);
            } else other++;
            off += h->size;
        }
        if (st != BACKEND_OK) break;
    }
    say(st == BACKEND_END, "poll reached the end");
    say(started == 1 && states == 3 && stopped == 1 && reason == STOP_REQUESTED,
        "stream: %u started, %u state, %u stopped (reason %u), %u messages, %u other", started, states, stopped,
        reason, messages, other);
    b->ops->destroy(b);
    KdBufInfo after;
    memset(&after, 0, sizeof after);
    sys->kd_getbuf(sys->ctx, &after);
    say(after.nkdbufs == 0, "trace buffer released after the backend's stop");
}

int helper_selfcheck(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    int major = 0, minor = 0, patch = 0;
    kd_sys_macos_version(&major, &minor, &patch);
    printf("profiler-helper selfcheck: macOS %d.%d.%d, pid %d\n", major, minor, patch, (int)getpid());
    if (geteuid() != 0) {
        printf("  FAILED  not root: run it with sudo\n");
        return 1;
    }
    say(true, "running as root");
    say(kd_sys_macos_supported(major), "macOS %d is a version the kdebug layouts were checked on", major);

    const KdSys *sys = kd_sys_macos();
    char err[256] = { 0 };
    int e = sys->load(sys->ctx, err, sizeof err);
    say(e == 0, "load kperf.framework%s%s", e ? ": " : "", err);
    if (e) return 1;

    struct sigaction sa, old_int, old_term;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_int;
    sigaction(SIGINT, &sa, &old_int);
    sigaction(SIGTERM, &sa, &old_term);

    int r = check_session(sys);
    if (r == 0 && !g_interrupted) check_backend(sys);

    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGTERM, &old_term, NULL);
    if (g_interrupted) {
        printf("\ninterrupted: torn down\n");
        return 1;
    }
    if (r == 3 || r == 4) return r;
    printf("\nRESULT: %s\n", g_fail || r ? "FAIL" : "PASS");
    return g_fail || r ? 1 : 0;
}
