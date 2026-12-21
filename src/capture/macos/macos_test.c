/* Unprivileged tests of the macOS backend's session logic and state machine
 * over a fake system layer (T1d). Lives here, not in tests/, because it names
 * kperf and kdebug calls; tests/test_main.c calls test_macos_capture(). */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "capture/backend.h"
#include "capture/macos/kd_session.h"
#include "capture/macos/kd_sys.h"
#include "capture/macos/macos_backend.h"
#include "capture/macos/mac_proc.h"

static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define SELF_PID 4242
#define LOG_MAX  256

typedef struct {
    const char *log[LOG_MAX];
    int         nlog;
    const char *fail;       /* call name to fail */
    int         fail_err;
    int         fail_nth;   /* fail only that occurrence (1-based); 0: every one */
    int         seen;       /* occurrences of fail so far */
    KdBufInfo   before;     /* first KERN_KDGETBUF */
    KdBufInfo   now;        /* later ones */
    int         getbufs;
    int         read_err;
    size_t      read_n;     /* records each read returns (zeroed) */
    uint64_t    ticks;
    bool        armed;
    uint64_t    period;
    uint32_t    actions;    /* the kernel's kperf action count: it only grows (T5g) */
    int         count_calls;/* kperf_action_count_set calls */
} Fake;

static Fake g_f;

static int rec(const char *name)
{
    Fake *f = &g_f;
    if (f->nlog < LOG_MAX) f->log[f->nlog++] = name;
    if (f->fail && !strcmp(f->fail, name)) {
        f->seen++;
        if (f->fail_nth == 0 || f->fail_nth == f->seen) return f->fail_err;
    }
    return 0;
}

static int f_load(void *c, char *e, size_t n) { (void)c; (void)e; (void)n; return 0; }
static int f_getbuf(void *c, KdBufInfo *i) { (void)c; *i = g_f.getbufs++ == 0 ? g_f.before : g_f.now; return 0; }
static int f_remove(void *c) { (void)c; return rec("remove"); }
static int f_setbuf(void *c, int n) { (void)c; CHECK(n >= (1 << 20)); return rec("setbuf"); }
static int f_setup(void *c) { (void)c; return rec("setup"); }
static int f_typefilter(void *c, const uint8_t *b) { (void)c; (void)b; return rec("typefilter"); }
static int f_enable(void *c, int on) { (void)c; return rec(on ? "enable1" : "enable0"); }
static int f_read(void *c, KdBuf *b, size_t cap, size_t *n)
{
    (void)c;
    if (g_f.read_err) { *n = 0; return g_f.read_err; }
    *n = g_f.read_n < cap ? g_f.read_n : cap;
    memset(b, 0, *n * sizeof *b);
    return 0;
}
static int f_reset(void *c) { (void)c; return rec("reset"); }
/* osfmk/kperf/action.c kperf_action_set_count: below the current count or
 * above the maximum is EINVAL; equal is a no-op. Only an accepted call (or an
 * injected failure) is logged, so the start sequence reads the same. */
static int f_action_count(void *c, uint32_t n)
{
    (void)c;
    g_f.count_calls++;
    CHECK(n >= 2);
    if (n < g_f.actions || n > 32) return EINVAL;
    int e = rec("action_count");
    if (!e) g_f.actions = n;
    return e;
}
static int f_samplers(void *c, uint32_t a, uint32_t s)
{
    (void)c;
    CHECK(s == KPERF_SAMPLER_USTACK);
    return rec(a == KD_ACTION_TIMER ? "samplers_timer" : "samplers_wait");
}
static int f_filter(void *c, uint32_t a, int32_t pid)
{
    (void)c;
    CHECK(pid == 77);
    return rec(a == KD_ACTION_TIMER ? "filter_timer" : "filter_wait");
}
static int f_timer_count(void *c, uint32_t n) { (void)c; CHECK(n == 1); return rec("timer_count"); }
static int f_period(void *c, uint32_t t, uint64_t ticks)
{
    (void)c;
    CHECK(t == 0);
    int e = rec("period");
    if (!e) g_f.period = ticks;
    return e;
}
static int f_timer_action(void *c, uint32_t t, uint32_t a) { (void)c; CHECK(t == 0 && a == KD_ACTION_TIMER); return rec("timer_action"); }
static int f_lazy_thr(void *c, uint64_t t) { (void)c; (void)t; return rec("lazy_threshold"); }
static int f_lazy_act(void *c, uint32_t a) { (void)c; CHECK(a == KD_ACTION_WAIT); return rec("lazy_action"); }
static int f_sample(void *c, uint32_t on) { (void)c; return rec(on ? "sample1" : "sample0"); }
static uint64_t f_ns_to_ticks(void *c, uint64_t ns) { (void)c; return ns; }
static uint64_t f_now(void *c) { (void)c; return g_f.ticks += 1000; }
static void f_timebase(void *c, uint32_t *n, uint32_t *d) { (void)c; *n = 1; *d = 1; }
static uint64_t f_wall(void *c) { (void)c; return 1700000000000000000ull; }
static uint32_t f_ncpu(void *c) { (void)c; return 10; }
static int32_t f_self(void *c) { (void)c; return SELF_PID; }
static void f_sleep(void *c, uint32_t ms) { (void)c; g_f.ticks += (uint64_t)ms * 1000000ull; }
static void f_guard(void *c, bool armed) { (void)c; g_f.armed = armed; }

static const KdSys fake_sys = {
    NULL, f_load,
    f_getbuf, f_remove, f_setbuf, f_setup, f_typefilter, f_enable, f_read,
    f_reset, f_action_count, f_samplers, f_filter, f_timer_count, f_period, f_timer_action,
    f_lazy_thr, f_lazy_act, f_sample, f_ns_to_ticks,
    f_now, f_timebase, f_wall, f_ncpu, f_self, f_sleep, f_guard,
    NULL, NULL, /* kd_threadmap, proc_info (T1f) */
    NULL, NULL, /* shared_cache, images (T1h) */
};

static void fake_reset(void)
{
    memset(&g_f, 0, sizeof g_f);
    g_f.before.bufid = -1;
    g_f.now.nkdbufs = 1 << 20;
    g_f.now.bufid = SELF_PID;
}

/* The spike's STEP sequence (tools/spike/kperf_spike.c main), wait stacks on. */
static const char *const start_seq[] = {
    "remove", "reset", "action_count", "samplers_timer", "filter_timer", "samplers_wait", "filter_wait",
    "timer_count", "period", "timer_action", "lazy_threshold", "lazy_action",
    "setbuf", "setup", "typefilter", "enable1", "sample1",
};
#define N_START (int)(sizeof start_seq / sizeof start_seq[0])
static const char *const teardown_seq[] = { "sample0", "enable0", "reset", "remove" };

static bool log_is(int from, const char *const *seq, int n)
{
    if (g_f.nlog - from != n) return false;
    for (int i = 0; i < n; i++)
        if (strcmp(g_f.log[from + i], seq[i])) return false;
    return true;
}

static int log_find(int from, const char *name)
{
    for (int i = from; i < g_f.nlog; i++)
        if (!strcmp(g_f.log[i], name)) return i;
    return -1;
}

/* ---------------------------------------------------------- pure parts */

static void test_typefilter(void)
{
    uint8_t bits[KD_TYPEFILTER_BYTES];
    kds_build_typefilter(bits);
    static const unsigned want[][2] = {
        { DBG_MACH, DBG_MACH_SCHED }, { DBG_MACH, DBG_MACH_EXCP_INTR }, { DBG_DYLD, DBG_DYLD_UUID },
        { DBG_TRACE, DBG_TRACE_DATA }, { DBG_TRACE, DBG_TRACE_STRING }, { DBG_TRACE, DBG_TRACE_INFO },
        { DBG_BSD, DBG_BSD_PROC }, { DBG_PERF, PERF_GENERIC }, { DBG_PERF, PERF_CALLSTACK }, { DBG_PERF, PERF_LAZY },
    };
    unsigned n = 0;
    for (unsigned i = 0; i < KD_TYPEFILTER_BYTES; i++)
        for (unsigned b = 0; b < 8; b++) n += (bits[i] >> b) & 1u;
    CHECK(n == sizeof want / sizeof want[0]);
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) CHECK(kds_typefilter_has(bits, want[i][0], want[i][1]));
    CHECK(!kds_typefilter_has(bits, DBG_BSD, 0x0c)); /* DBG_BSD_EXCP_SC: never */
    CHECK(bits[(DBG_MACH << 8 | DBG_MACH_SCHED) / 8] != 0);
    /* lost-events id is in TRACE_INFO */
    CHECK(KDBG_CLASS(KD_EV_LOST_EVENTS) == DBG_TRACE && KDBG_SUBCLASS(KD_EV_LOST_EVENTS) == DBG_TRACE_INFO);
    CHECK(KD_EV_LOST_EVENTS == 0x07020008u);
}

static void test_buffer_size(void)
{
    CHECK(kds_buffer_events(0) == 1 << 20);
    CHECK(kds_buffer_events(10) == 1 << 20);
    CHECK(kds_buffer_events(32) == 32 * 65536);
    CHECK(kds_buffer_events(64) == 64 * 65536);
    for (uint32_t n = 1; n <= 512; n++) CHECK(kds_buffer_events(n) >= (int)((n + 16) * 4 * 2048));
    CHECK(kds_buffer_events(100000) == 1 << 24);
}

static void test_ticks_to_ns(void)
{
    CHECK(kd_ticks_to_ns(24000000, 125, 3) == 1000000000ull);
    CHECK(kd_ticks_to_ns(1000, 1, 1) == 1000);
    uint64_t big = 30ull * 24 * 3600 * 24000000ull; /* 30 days of 24 MHz ticks */
    CHECK(kd_ticks_to_ns(big, 125, 3) == 30ull * 24 * 3600 * 1000000000ull);
}

/* ------------------------------------------------------------- session */

static void test_start_order(void)
{
    fake_reset();
    KdSession s;
    kds_init(&s, &fake_sys);
    CHECK(kds_start(&s, 77, 1000, true) == BACKEND_OK);
    CHECK(log_is(0, start_seq, N_START));
    CHECK(s.configured && s.sampling && s.wait_stacks && !s.wait_refused && s.typefilter_ok);
    CHECK(s.owner_known && !s.held_before && g_f.armed);
    CHECK(g_f.period == 1000000);
    int from = g_f.nlog;
    CHECK(kds_teardown(&s) == 0);
    CHECK(log_is(from, teardown_seq, 4));
    CHECK(!g_f.armed && !s.configured);
    from = g_f.nlog;
    CHECK(kds_teardown(&s) == 0); /* again: nothing */
    CHECK(g_f.nlog == from);

    fake_reset();
    kds_init(&s, &fake_sys);
    CHECK(kds_start(&s, 77, 100, false) == BACKEND_OK);
    CHECK(log_find(0, "lazy_threshold") < 0 && log_find(0, "lazy_action") < 0);
    CHECK(g_f.nlog == N_START - 2);
    CHECK(g_f.period == 10000000);
    kds_teardown(&s);
}

/* T5g: another tool left the kernel's action count at 32 (kperf_reset does
 * not shrink it): the start asks upward and keeps 32; at 2 one call does; a
 * count no request can reach names the call and its errno. */
static void test_action_count(void)
{
    KdSession s;
    fake_reset();
    g_f.actions = 2;
    kds_init(&s, &fake_sys);
    CHECK(kds_start(&s, 77, 1000, true) == BACKEND_OK);
    CHECK(s.action_count == 2 && g_f.count_calls == 1 && log_is(0, start_seq, N_START));
    kds_teardown(&s);
    CHECK(g_f.actions == 2); /* reset leaves it */

    fake_reset();
    g_f.actions = 32;
    kds_init(&s, &fake_sys);
    CHECK(kds_start(&s, 77, 1000, true) == BACKEND_OK);
    CHECK(s.action_count == 32 && g_f.count_calls == 31 && log_is(0, start_seq, N_START));
    CHECK(s.configured && s.sampling && s.wait_stacks && s.failed_step == NULL);
    kds_teardown(&s);
    /* and again: the count stays, the next capture starts the same way */
    g_f.count_calls = 0;
    g_f.nlog = 0;
    g_f.getbufs = 0;
    kds_init(&s, &fake_sys);
    CHECK(kds_start(&s, 77, 1000, true) == BACKEND_OK && s.action_count == 32 && g_f.count_calls == 31);
    kds_teardown(&s);

    fake_reset();
    g_f.actions = 33;
    kds_init(&s, &fake_sys);
    CHECK(kds_start(&s, 77, 1000, true) == BACKEND_ERR_SYSTEM);
    CHECK(g_f.count_calls == 31 && s.err == EINVAL && !s.configured && !g_f.armed);
    CHECK(s.failed_step && !strcmp(s.failed_step, "kperf_action_count_set(2..32)"));

    /* another errno ends the search at once */
    fake_reset();
    g_f.fail = "action_count";
    g_f.fail_err = EBUSY;
    kds_init(&s, &fake_sys);
    CHECK(kds_start(&s, 77, 1000, true) == BACKEND_ERR_IN_USE && g_f.count_calls == 1);
}

static void test_in_use(void)
{
    fake_reset();
    g_f.before.nkdbufs = 4096;
    g_f.before.bufid = 999;
    g_f.fail = "remove";
    g_f.fail_err = EBUSY;
    KdSession s;
    kds_init(&s, &fake_sys);
    CHECK(kds_start(&s, 77, 1000, true) == BACKEND_ERR_IN_USE);
    CHECK(g_f.nlog == 1); /* only the refused KERN_KDREMOVE: nothing changed */
    CHECK(!s.configured && !g_f.armed);
    CHECK(s.held_before && s.holder_pid == 999 && s.err == EBUSY);
    CHECK(s.failed_step && !strcmp(s.failed_step, "KERN_KDREMOVE"));

    fake_reset();
    g_f.fail = "remove";
    g_f.fail_err = EPERM;
    kds_init(&s, &fake_sys);
    CHECK(kds_start(&s, 77, 1000, true) == BACKEND_ERR_PERMISSION);

    /* a session left over or held in the background: taken over, flagged */
    fake_reset();
    g_f.before.nkdbufs = 4096;
    g_f.before.bufid = -1;
    kds_init(&s, &fake_sys);
    CHECK(kds_start(&s, 77, 1000, true) == BACKEND_OK);
    CHECK(s.held_before && s.holder_pid == 0);
    kds_teardown(&s);
    /* our own pid as the owner (bufid) is not someone else */
    fake_reset();
    g_f.before.bufid = SELF_PID;
    kds_init(&s, &fake_sys);
    CHECK(kds_start(&s, 77, 1000, true) == BACKEND_OK);
    CHECK(!s.held_before);
    kds_teardown(&s);
}

/* Every fatal step fails in turn: the result names it and everything is torn down. */
static void test_fault_injection(void)
{
    for (int k = 1; k < N_START; k++) {
        const char *name = start_seq[k];
        bool optional = !strcmp(name, "lazy_threshold") || !strcmp(name, "lazy_action") || !strcmp(name, "typefilter");
        fake_reset();
        g_f.fail = name;
        g_f.fail_err = EIO;
        g_f.fail_nth = !strcmp(name, "reset") ? 1 : 0; /* reset also runs in the teardown */
        KdSession s;
        kds_init(&s, &fake_sys);
        BackendStatus st = kds_start(&s, 77, 1000, true);
        if (optional) {
            CHECK(st == BACKEND_OK);
            CHECK(s.failed_step == NULL);
            if (!strcmp(name, "typefilter")) CHECK(!s.typefilter_ok && s.wait_stacks);
            else CHECK(s.wait_refused && !s.wait_stacks);
            kds_teardown(&s);
            continue;
        }
        CHECK(st == BACKEND_ERR_SYSTEM);
        CHECK(!s.configured && !g_f.armed);
        CHECK(s.err == EIO && s.failed_step != NULL);
        int at = log_find(0, name);
        CHECK(at == k);
        CHECK(log_is(at + 1, teardown_seq, 4));
    }
    /* EBUSY on a later step is "in use" too, and torn down */
    fake_reset();
    g_f.fail = "setbuf";
    g_f.fail_err = EBUSY;
    KdSession s;
    kds_init(&s, &fake_sys);
    CHECK(kds_start(&s, 77, 1000, true) == BACKEND_ERR_IN_USE);
    CHECK(!s.configured && log_find(0, "enable0") >= 0);
}

static void test_rate_and_pause(void)
{
    fake_reset();
    KdSession s;
    kds_init(&s, &fake_sys);
    CHECK(kds_sampling(&s, false) == BACKEND_ERR_STATE);
    CHECK(kds_set_rate(&s, 100) == BACKEND_ERR_STATE);
    CHECK(kds_start(&s, 77, 1000, true) == BACKEND_OK);
    int from = g_f.nlog;
    CHECK(kds_set_rate(&s, 100) == BACKEND_OK);
    static const char *const running_rate[] = { "sample0", "period", "sample1" };
    CHECK(log_is(from, running_rate, 3));
    CHECK(g_f.period == 10000000 && s.rate_hz == 100);
    from = g_f.nlog;
    CHECK(kds_sampling(&s, false) == BACKEND_OK && !s.sampling);
    CHECK(kds_sampling(&s, false) == BACKEND_OK);
    CHECK(g_f.nlog == from + 1);
    from = g_f.nlog;
    CHECK(kds_set_rate(&s, 500) == BACKEND_OK);
    static const char *const paused_rate[] = { "period" };
    CHECK(log_is(from, paused_rate, 1) && !s.sampling);
    /* a refused period puts the old one back */
    g_f.fail = "period";
    g_f.fail_err = EINVAL;
    g_f.fail_nth = 1;
    g_f.seen = 0;
    CHECK(kds_set_rate(&s, 50) == BACKEND_ERR_SYSTEM);
    CHECK(s.rate_hz == 500 && g_f.period == 2000000);
    g_f.fail = NULL;
    CHECK(kds_sampling(&s, true) == BACKEND_OK && s.sampling);
    kds_teardown(&s);
}

static void test_read_and_check(void)
{
    fake_reset();
    KdSession s;
    kds_init(&s, &fake_sys);
    CHECK(kds_start(&s, 77, 1000, true) == BACKEND_OK);
    KdBuf buf[4];
    size_t n;
    g_f.read_n = 9;
    CHECK(kds_read(&s, buf, 4, &n) == KDS_OK && n == 4);
    CHECK(kds_check(&s) == KDS_OK);
    g_f.now.bufid = 31337;
    CHECK(kds_check(&s) == KDS_TAKEN);
    g_f.now.bufid = SELF_PID;
    g_f.now.nkdbufs = 0;
    CHECK(kds_check(&s) == KDS_TAKEN);
    g_f.now.nkdbufs = 1 << 20;
    g_f.read_err = EBUSY;
    CHECK(kds_read(&s, buf, 4, &n) == KDS_TAKEN && n == 0);
    g_f.read_err = EIO;
    CHECK(kds_read(&s, buf, 4, &n) == KDS_ERROR);
    g_f.now.nkdbufs = 0;
    CHECK(kds_read(&s, buf, 4, &n) == KDS_TAKEN);
    int from = g_f.nlog;
    kds_abandon(&s);
    CHECK(g_f.nlog == from && !g_f.armed && !s.configured); /* nothing touched */
}

/* ------------------------------------------------------------- backend */

typedef struct {
    uint16_t type[64];
    uint64_t time[64];
    uint32_t a[64]; /* state, reason or message code */
    uint32_t b[64]; /* rate, flags or severity */
    int      n;
    BackendStatus last;
} Seen;

static uint64_t g_buf[RECORD_SIZE_MAX / 8];

static void drain_stream(Backend *b, Seen *s)
{
    memset(s, 0, sizeof *s);
    for (int i = 0; i < 100; i++) {
        size_t len = 0;
        s->last = b->ops->poll(b, g_buf, sizeof g_buf, &len, 0);
        for (size_t off = 0; off < len;) {
            const RecordHeader *h = (const RecordHeader *)(const void *)((const uint8_t *)g_buf + off);
            CHECK(h->size >= 16 && h->size % 8 == 0 && off + h->size <= len);
            if (h->size < 16 || h->size % 8) return;
            if (s->n < 64) {
                uint64_t t;
                memcpy(&t, (const uint8_t *)h + 8, 8);
                s->type[s->n] = h->type;
                s->time[s->n] = t;
                if (h->type == EVENT_CAPTURE_STATE) {
                    const EventCaptureState *e = (const EventCaptureState *)(const void *)h;
                    s->a[s->n] = e->state;
                    s->b[s->n] = e->rate_hz;
                } else if (h->type == EVENT_CAPTURE_STOPPED) {
                    s->a[s->n] = ((const EventCaptureStopped *)(const void *)h)->reason;
                } else if (h->type == EVENT_MESSAGE) {
                    const EventMessage *e = (const EventMessage *)(const void *)h;
                    CHECK(e->text_len > 0 && RECORD_PAD(sizeof *e + e->text_len) == h->size);
                    s->a[s->n] = e->code;
                    s->b[s->n] = e->severity;
                } else if (h->type == EVENT_CAPTURE_STARTED) {
                    const EventCaptureStarted *e = (const EventCaptureStarted *)(const void *)h;
                    s->a[s->n] = e->mode;
                    s->b[s->n] = e->flags;
                    CHECK(e->pid == 77 && e->wall_ns != 0);
                }
                s->n++;
            }
            off += h->size;
        }
        if (s->last != BACKEND_OK) break;
        if (len == 0) break;
    }
    for (int i = 1; i < s->n; i++) CHECK(s->time[i] >= s->time[i - 1]);
}

static void test_backend_lifecycle(void)
{
    fake_reset();
    BackendStatus st;
    Backend *b = mac_backend_create(&fake_sys, &st);
    CHECK(b && st == BACKEND_OK);
    if (!b) return;
    CHECK(!strcmp(b->ops->name, "macos"));
    CHECK(b->ops->pause(b) == BACKEND_ERR_STATE);
    CHECK(b->ops->set_rate(b, 100) == BACKEND_ERR_STATE);
    CaptureConfig bad = { 5, 0 }, badf = { 1000, 0x80 }, cfg = { 1000, CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN };
    CHECK(b->ops->attach(b, &bad, 77) == BACKEND_ERR_INVALID);
    CHECK(b->ops->attach(b, &badf, 77) == BACKEND_ERR_INVALID);
    CHECK(b->ops->attach(b, &cfg, 0) == BACKEND_ERR_INVALID);
    CHECK(g_f.nlog == 0);
    uint32_t pid = 1;
    LaunchSpec spec;
    memset(&spec, 0, sizeof spec);
    CHECK(b->ops->launch(b, &cfg, &spec, &pid) == BACKEND_ERR_UNSUPPORTED && pid == 0);

    CHECK(b->ops->attach(b, &cfg, 77) == BACKEND_OK);
    CHECK(b->ops->attach(b, &cfg, 77) == BACKEND_ERR_STATE);
    CHECK(b->ops->resume(b) == BACKEND_ERR_STATE);
    CHECK(b->ops->pause(b) == BACKEND_OK);
    CHECK(b->ops->pause(b) == BACKEND_ERR_STATE);
    CHECK(b->ops->set_rate(b, 20000) == BACKEND_ERR_INVALID);
    int from = g_f.nlog;
    CHECK(b->ops->set_rate(b, 200) == BACKEND_OK);
    CHECK(g_f.nlog == from + 1 && !strcmp(g_f.log[from], "period")); /* paused: no sample_set */
    CHECK(b->ops->resume(b) == BACKEND_OK);
    CHECK(b->ops->set_rate(b, 500) == BACKEND_OK);
    from = g_f.nlog;
    CHECK(b->ops->stop(b) == BACKEND_OK);
    /* kds_sampling(false) and the drain, then the teardown */
    static const char *const stop_seq[] = { "sample0", "sample0", "enable0", "reset", "remove" };
    CHECK(log_is(from, stop_seq, 5));
    CHECK(!g_f.armed);
    int after = g_f.nlog;
    CHECK(b->ops->stop(b) == BACKEND_OK);
    CHECK(b->ops->pause(b) == BACKEND_ERR_STATE);
    CHECK(g_f.nlog == after);

    Seen s;
    drain_stream(b, &s);
    CHECK(s.last == BACKEND_END);
    CHECK(s.n == 6);
    CHECK(s.type[5] == EVENT_CAPTURE_STOPPED && s.a[5] == STOP_REQUESTED);
    CHECK(s.type[0] == EVENT_CAPTURE_STARTED && s.a[0] == CAPTURE_ATTACHED &&
          s.b[0] == (CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN));
    CHECK(s.type[1] == EVENT_CAPTURE_STATE && s.a[1] == CAPTURE_PAUSED && s.b[1] == 1000);
    CHECK(s.type[2] == EVENT_CAPTURE_STATE && s.a[2] == CAPTURE_PAUSED && s.b[2] == 200);
    CHECK(s.type[3] == EVENT_CAPTURE_STATE && s.a[3] == CAPTURE_RUNNING && s.b[3] == 200);
    CHECK(s.type[4] == EVENT_CAPTURE_STATE && s.a[4] == CAPTURE_RUNNING && s.b[4] == 500);
    drain_stream(b, &s);
    CHECK(s.last == BACKEND_END && s.n == 0);
    b->ops->destroy(b);
}

static void test_backend_stop_event(void)
{
    fake_reset();
    Backend *b = mac_backend_create(&fake_sys, NULL);
    CaptureConfig cfg = { 1000, 0 };
    CHECK(b->ops->attach(b, &cfg, 77) == BACKEND_OK);
    Seen s;
    drain_stream(b, &s);
    CHECK(s.last == BACKEND_OK && s.n == 1 && s.type[0] == EVENT_CAPTURE_STARTED && s.b[0] == 0);
    CHECK(log_find(0, "lazy_action") < 0);
    CHECK(b->ops->stop(b) == BACKEND_OK);
    drain_stream(b, &s);
    CHECK(s.n == 1 && s.type[0] == EVENT_CAPTURE_STOPPED && s.a[0] == STOP_REQUESTED);
    CHECK(s.last == BACKEND_END);
    b->ops->destroy(b);

    /* destroy while running restores */
    fake_reset();
    b = mac_backend_create(&fake_sys, NULL);
    CHECK(b->ops->attach(b, &cfg, 77) == BACKEND_OK);
    int from = g_f.nlog;
    b->ops->destroy(b);
    CHECK(log_find(from, "remove") >= 0 && !g_f.armed);

    /* stop before start: nothing to send */
    fake_reset();
    b = mac_backend_create(&fake_sys, NULL);
    CHECK(b->ops->stop(b) == BACKEND_OK);
    drain_stream(b, &s);
    CHECK(s.last == BACKEND_END && s.n == 0 && g_f.nlog == 0);
    b->ops->destroy(b);
}

static void test_backend_messages(void)
{
    /* another tool had the session: taken over with a warning after STARTED */
    fake_reset();
    g_f.before.nkdbufs = 8192;
    g_f.before.bufid = 999;
    g_f.fail = "lazy_action";
    g_f.fail_err = ENOTSUP;
    Backend *b = mac_backend_create(&fake_sys, NULL);
    CaptureConfig cfg = { 1000, CAPTURE_WAIT_STACKS };
    CHECK(b->ops->attach(b, &cfg, 77) == BACKEND_OK);
    Seen s;
    drain_stream(b, &s);
    CHECK(s.n == 3);
    CHECK(s.type[0] == EVENT_CAPTURE_STARTED && s.b[0] == 0); /* wait stacks refused: flag cleared */
    CHECK(s.type[1] == EVENT_MESSAGE && s.a[1] == MESSAGE_SESSION_IN_USE && s.b[1] == SEVERITY_WARNING);
    CHECK(s.type[2] == EVENT_MESSAGE && s.a[2] == MESSAGE_GENERIC);
    b->ops->destroy(b);

    /* a live foreground owner: refused, nothing changed */
    fake_reset();
    g_f.before.nkdbufs = 8192;
    g_f.before.bufid = 999;
    g_f.fail = "remove";
    g_f.fail_err = EBUSY;
    b = mac_backend_create(&fake_sys, NULL);
    CHECK(b->ops->attach(b, &cfg, 77) == BACKEND_ERR_IN_USE);
    const char *step;
    int err, holder;
    mac_backend_start_error(b, &step, &err, &holder);
    CHECK(err == EBUSY && holder == 999 && step && !strcmp(step, "KERN_KDREMOVE"));
    CHECK(g_f.nlog == 1 && !g_f.armed);
    b->ops->destroy(b);
    CHECK(g_f.nlog == 1);

    /* taken mid-capture (read refused): no teardown of the new owner's state */
    fake_reset();
    b = mac_backend_create(&fake_sys, NULL);
    CHECK(b->ops->attach(b, &cfg, 77) == BACKEND_OK);
    int from = g_f.nlog;
    g_f.read_err = EBUSY;
    drain_stream(b, &s);
    CHECK(s.last == BACKEND_END);
    CHECK(s.n == 3 && s.type[1] == EVENT_MESSAGE && s.a[1] == MESSAGE_SESSION_TAKEN);
    CHECK(s.type[2] == EVENT_CAPTURE_STOPPED && s.a[2] == STOP_TAKEN);
    CHECK(g_f.nlog == from && !g_f.armed);
    b->ops->destroy(b);
    CHECK(g_f.nlog == from);

    /* taken, seen by the periodic owner check */
    fake_reset();
    b = mac_backend_create(&fake_sys, NULL);
    CHECK(b->ops->attach(b, &cfg, 77) == BACKEND_OK);
    drain_stream(b, &s);
    from = g_f.nlog;
    g_f.now.bufid = 31337;
    g_f.ticks += MAC_CHECK_NS; /* past the next ownership check */
    drain_stream(b, &s);
    CHECK(s.last == BACKEND_END && s.n >= 1 && s.type[s.n - 1] == EVENT_CAPTURE_STOPPED && s.a[s.n - 1] == STOP_TAKEN);
    CHECK(g_f.nlog == from);
    b->ops->destroy(b);

    /* read error: error message, STOP_ERROR, restored */
    fake_reset();
    b = mac_backend_create(&fake_sys, NULL);
    CHECK(b->ops->attach(b, &cfg, 77) == BACKEND_OK);
    drain_stream(b, &s);
    g_f.read_err = EIO;
    drain_stream(b, &s);
    CHECK(s.n == 2 && s.type[0] == EVENT_MESSAGE && s.b[0] == SEVERITY_ERROR);
    CHECK(s.type[1] == EVENT_CAPTURE_STOPPED && s.a[1] == STOP_ERROR);
    CHECK(log_find(0, "remove") >= 0 && !g_f.armed);
    b->ops->destroy(b);

    /* restore failure is reported before STOPPED */
    fake_reset();
    g_f.fail = "remove";
    g_f.fail_err = EIO;
    g_f.fail_nth = 2;
    b = mac_backend_create(&fake_sys, NULL);
    CHECK(b->ops->attach(b, &cfg, 77) == BACKEND_OK);
    CHECK(b->ops->stop(b) == BACKEND_OK);
    drain_stream(b, &s);
    CHECK(s.n == 3 && s.type[1] == EVENT_MESSAGE && s.a[1] == MESSAGE_RESTORE_FAILED);
    CHECK(s.type[2] == EVENT_CAPTURE_STOPPED && s.a[2] == STOP_REQUESTED);
    b->ops->destroy(b);
}

static void test_backend_poll_reads(void)
{
    /* full reads are repeated, data reaches the decoder; the stub emits nothing */
    fake_reset();
    Backend *b = mac_backend_create(&fake_sys, NULL);
    CaptureConfig cfg = { 1000, 0 };
    CHECK(b->ops->attach(b, &cfg, 77) == BACKEND_OK);
    Seen s;
    g_f.read_n = MAC_READ_CAP;
    drain_stream(b, &s);
    CHECK(s.n == 1 && s.last == BACKEND_OK);
    g_f.read_n = 0;
    size_t len = 1;
    uint64_t t0 = g_f.ticks;
    CHECK(b->ops->poll(b, g_buf, sizeof g_buf, &len, 20) == BACKEND_OK && len == 0);
    CHECK(g_f.ticks - t0 >= 20000000ull); /* waited the timeout */
    CHECK(b->ops->poll(b, g_buf, 1024, &len, 0) == BACKEND_ERR_INVALID);
    b->ops->destroy(b);
}

/* Fill the queue with records that must not be dropped (state events, never
 * polled): the closing records still fit, and EVENT_CAPTURE_STOPPED is last. */
static void test_backend_full_queue(void)
{
    fake_reset();
    Backend *b = mac_backend_create(&fake_sys, NULL);
    CaptureConfig cfg = { 1000, 0 };
    CHECK(b->ops->attach(b, &cfg, 77) == BACKEND_OK);
    size_t pairs = MAC_OUT_CAP / (2 * sizeof(EventCaptureState)) + 1000;
    for (size_t i = 0; i < pairs; i++) {
        b->ops->pause(b);
        b->ops->resume(b);
    }
    CHECK(b->ops->stop(b) == BACKEND_OK);
    uint16_t last = 0, prev = 0;
    uint32_t reason = 0, prev_code = 0;
    size_t total = 0, stopped = 0;
    BackendStatus st = BACKEND_OK;
    for (int i = 0; i < 1000 && st == BACKEND_OK; i++) {
        size_t len = 0;
        st = b->ops->poll(b, g_buf, sizeof g_buf, &len, 0);
        for (size_t off = 0; off < len;) {
            const RecordHeader *h = (const RecordHeader *)(const void *)((const uint8_t *)g_buf + off);
            prev = last;
            last = h->type;
            if (h->type == EVENT_CAPTURE_STOPPED) {
                stopped++;
                reason = ((const EventCaptureStopped *)(const void *)h)->reason;
            } else if (h->type == EVENT_MESSAGE) prev_code = ((const EventMessage *)(const void *)h)->code;
            total += h->size;
            off += h->size;
        }
    }
    CHECK(st == BACKEND_END);
    CHECK(total > MAC_OUT_CAP - MAC_OUT_RESERVE - 64 && total <= MAC_OUT_CAP);
    CHECK(stopped == 1 && last == EVENT_CAPTURE_STOPPED && reason == STOP_REQUESTED);
    CHECK(prev == EVENT_MESSAGE && prev_code == MESSAGE_GENERIC); /* the overflow message */
    CHECK(!g_f.armed && log_find(0, "remove") >= 0);
    b->ops->destroy(b);
}

/* The period is set but sampling cannot be turned back on: paused at the new
 * rate, with a message, and resume can try again. */
static void test_backend_rate_stall(void)
{
    fake_reset();
    Backend *b = mac_backend_create(&fake_sys, NULL);
    CaptureConfig cfg = { 1000, 0 };
    CHECK(b->ops->attach(b, &cfg, 77) == BACKEND_OK);
    Seen s;
    drain_stream(b, &s);
    g_f.fail = "sample1";
    g_f.fail_err = EIO;
    g_f.fail_nth = 1; /* the next one: counting starts now, after the start's */
    CHECK(b->ops->set_rate(b, 500) == BACKEND_ERR_SYSTEM);
    CHECK(g_f.period == 2000000);
    drain_stream(b, &s);
    CHECK(s.n == 2);
    CHECK(s.type[0] == EVENT_CAPTURE_STATE && s.a[0] == CAPTURE_PAUSED && s.b[0] == 500);
    CHECK(s.type[1] == EVENT_MESSAGE && s.b[1] == SEVERITY_WARNING);
    CHECK(b->ops->pause(b) == BACKEND_ERR_STATE);
    CHECK(b->ops->resume(b) == BACKEND_OK);
    drain_stream(b, &s);
    CHECK(s.n == 1 && s.type[0] == EVENT_CAPTURE_STATE && s.a[0] == CAPTURE_RUNNING && s.b[0] == 500);
    CHECK(b->ops->pause(b) == BACKEND_OK);
    b->ops->destroy(b);
}

/* T1f: the thread map (KERN_KDTHRMAP) seeds the decoder at start. kernel_task's
 * threads (valid 1, "kernel_task") and invalid entries get pid 0, so an idle
 * thread among them is sent as tid 0; launchd's (valid 1, another name) keeps
 * pid 1; the target's threads are announced (no task port list here); and a
 * kperf stack on a thread the map does not name is no longer believed. */
static const KdThreadMap g_map[] = {
    { 100, 77, "target" }, { 200, 1, "kernel_task" }, { 300, -1, "gone" }, { 400, 1, "launchd" },
};
static KdBuf g_script[16];
static size_t g_script_n, g_script_at;
static int g_map_reads;

static int f_threadmap(void *c, KdThreadMap *buf, size_t cap, size_t *n)
{
    (void)c;
    g_map_reads++;
    size_t k = sizeof g_map / sizeof g_map[0];
    if (cap < k) return EINVAL; /* the kernel's rule: the whole map or nothing */
    memcpy(buf, g_map, sizeof g_map);
    *n = k;
    return 0;
}

static int f_read_script(void *c, KdBuf *b, size_t cap, size_t *n)
{
    (void)c;
    size_t k = g_script_n - g_script_at < cap ? g_script_n - g_script_at : cap;
    memcpy(b, g_script + g_script_at, k * sizeof *b);
    g_script_at += k;
    *n = k;
    return 0;
}

static void script(uint32_t debugid, uint64_t tid, uint64_t a1, uint64_t a2)
{
    KdBuf *k = &g_script[g_script_n++];
    memset(k, 0, sizeof *k);
    k->timestamp = 1000000 + g_script_n; /* after the start */
    k->debugid = debugid;
    k->arg5 = tid;
    k->arg1 = a1;
    k->arg2 = a2;
}

static void test_backend_thread_map(void)
{
    fake_reset();
    g_f.now.nkdthreads = 4;
    g_script_n = g_script_at = 0;
    g_map_reads = 0;
    for (uint64_t tid = 200; tid <= 400; tid += 100) script(KD_EV_MACH_IDLE | DBG_FUNC_START, tid, 0, 0);
    for (uint64_t tid = 200; tid <= 400; tid += 100) script(KD_EV_SCHED, 100, 0, tid); /* 100 out, tid in */
    script(KD_EV_GEN_EVENT | DBG_FUNC_START, 500, 9, KD_ACTION_TIMER); /* a thread the map does not name */
    script(KD_EV_CS_UHDR, 500, 0, 2);
    script(KD_EV_CS_UDATA, 500, 0x100001000ull, 0x100002000ull);
    KdSys sys = fake_sys;
    sys.kd_threadmap = f_threadmap;
    sys.kd_read = f_read_script;
    Backend *b = mac_backend_create(&sys, NULL);
    CaptureConfig cfg = { 1000, 0 };
    CHECK(b->ops->attach(b, &cfg, 77) == BACKEND_OK);
    CHECK(g_map_reads == 1);
    uint64_t in[3] = { 1, 1, 1 };
    int created = 0, switches = 0, samples = 0;
    for (int i = 0; i < 20; i++) {
        size_t len = 0;
        b->ops->poll(b, g_buf, sizeof g_buf, &len, 0);
        for (size_t off = 0; off + sizeof(RecordHeader) <= len;) {
            const RecordHeader *h = (const RecordHeader *)(const void *)((const uint8_t *)g_buf + off);
            if (h->size < 16) break;
            if (h->type == EVENT_THREAD_CREATED) {
                const EventThreadCreated *e = (const EventThreadCreated *)(const void *)h;
                CHECK(e->tid == 100 && e->pid == 77);
                created++;
            } else if (h->type == EVENT_CONTEXT_SWITCH && switches < 3) {
                in[switches++] = ((const EventContextSwitch *)(const void *)h)->in_tid;
            } else if (h->type == EVENT_SAMPLE) {
                samples++;
            }
            off += h->size;
        }
    }
    CHECK(created == 1 && switches == 3 && samples == 0);
    CHECK(in[0] == 0 && in[1] == 0 && in[2] == 400);
    b->ops->destroy(b);
}

/* T1f: attach where KERN_KDTHRMAP is not available but the task port lists
 * the target's threads: they seed the decoder too, so no kperf-stack pid is
 * guessed and a child forked by a listed thread is followed. */
static int ap_owner(uint32_t pid, uint32_t *ruid) { (void)pid; *ruid = 501; return 0; }
static int ap_belongs(uint32_t pid, uint32_t uid) { (void)pid; return uid == 501; }
static int ap_watch(uint32_t pid, int *h) { (void)pid; *h = 1; return 0; }
static bool ap_exited(int h) { (void)h; return false; }
static void ap_unwatch(int h) { (void)h; }
static int ap_exec_path(uint32_t pid, char *buf, size_t cap) { (void)pid; snprintf(buf, cap, "/bin/target"); return 0; }
static int ap_threads(uint32_t pid, MacThreadFn fn, void *arg)
{
    CHECK(pid == 77);
    fn(arg, 100, "main");
    return 0;
}

static void test_backend_attach_threads(void)
{
    fake_reset();
    g_script_n = g_script_at = 0;
    script(KD_EV_GEN_EVENT | DBG_FUNC_START, 500, 9, KD_ACTION_TIMER); /* a thread nobody named */
    script(KD_EV_CS_UHDR, 500, 0, 2);
    script(KD_EV_CS_UDATA, 500, 0x100001000ull, 0x100002000ull);
    script(KD_EV_NEWTHREAD, 100, 601, 600); /* the listed thread forks pid 600 */
    g_script[g_script_n - 1].arg4 = 5;     /* its unique id */
    KdSys sys = fake_sys;
    sys.kd_read = f_read_script;           /* kd_threadmap stays NULL */
    MacProc proc;
    memset(&proc, 0, sizeof proc);
    proc.owner = ap_owner;
    proc.belongs = ap_belongs;
    proc.watch = ap_watch;
    proc.exited = ap_exited;
    proc.unwatch = ap_unwatch;
    proc.exec_path = ap_exec_path;
    proc.threads = ap_threads;
    Backend *b = mac_backend_create(&sys, NULL);
    mac_backend_set_proc(b, &proc);
    CaptureConfig cfg = { 1000, CAPTURE_FOLLOW_CHILDREN };
    CHECK(b->ops->attach(b, &cfg, 77) == BACKEND_OK);
    int samples = 0, created = 0, children = 0;
    for (int i = 0; i < 20; i++) {
        size_t len = 0;
        b->ops->poll(b, g_buf, sizeof g_buf, &len, 0);
        for (size_t off = 0; off + sizeof(RecordHeader) <= len;) {
            const RecordHeader *h = (const RecordHeader *)(const void *)((const uint8_t *)g_buf + off);
            if (h->size < 16) break;
            if (h->type == EVENT_SAMPLE) samples++;
            if (h->type == EVENT_THREAD_CREATED) created++;
            if (h->type == EVENT_PROCESS_CREATED) {
                const EventProcessCreated *e = (const EventProcessCreated *)(const void *)h;
                CHECK(e->pid == 600 && e->parent_pid == 77);
                children++;
            }
            off += h->size;
        }
    }
    CHECK(samples == 0 && children == 1 && created == 2); /* 100 from the list, 601 from the stream */
    b->ops->destroy(b);
}

int test_macos_capture(void)
{
    failures = 0;
    test_backend_thread_map(); /* T1f */
    test_backend_attach_threads(); /* T1f */
    test_typefilter();
    test_buffer_size();
    test_ticks_to_ns();
    test_start_order();
    test_action_count();
    test_in_use();
    test_fault_injection();
    test_rate_and_pause();
    test_read_and_check();
    test_backend_lifecycle();
    test_backend_stop_event();
    test_backend_messages();
    test_backend_poll_reads();
    test_backend_full_queue();
    test_backend_rate_stall();
    return failures;
}
