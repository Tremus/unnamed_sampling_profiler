/* Unelevated tests of the Windows backend's session layer over a fake
 * EtwSys. Lives in tests/capture/windows/ because it names ETW calls;
 * tests/test_main.c calls test_etw_session(). */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_thread.h"
#include "capture/backend.h"
#include "capture/windows/etw_session.h"
#include "capture/windows/etw_sys.h"
#include "capture/windows/etw_types.h"

static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define SELF_PID 4242
#define LOG_MAX  128
#define OLD_INTERVAL 5000u /* not one a test asks for */

/* The fake system: calls logged by name, failures on demand. Fields marked
 * "under g_mu" are shared with the consumer thread. */
typedef struct {
    const char *log[LOG_MAX];
    int         nlog;
    const char *fail;
    uint32_t    fail_err;
    int         fail_nth;
    int         seen;

    uint32_t    interval;
    uint32_t    read_back;
    EtwSessionSpec spec;
    int         starts;
    bool        exists_once;
    char        stopped[8][ETW_SESSION_NAME_MAX];
    int         nstopped;
    const char *sessions[8];
    int         nsessions;
    uint32_t    alive[4];
    int         nalive;
    EtwStackEvent stacks[4];
    uint32_t    nstacks;
    uint32_t    masks[ETW_GROUP_MASKS];
    EtwCounters counters;
    bool        armed;
    EtwGuardState guard;
    bool        guard_changed_at_set; /* the guard said interval_changed when the interval was set */

    EtwRecordFn fn;
    void       *arg;
    uint32_t    deliver;
    bool        stop_flag;     /* under g_mu */
    bool        close_flag;    /* under g_mu */
    int         closes;
    uint32_t    delivered;     /* under g_mu */
} Fake;

static Fake    g_f;
static OsMutex g_mu;

static uint32_t rec(const char *name)
{
    Fake *f = &g_f;
    if (f->nlog < LOG_MAX) f->log[f->nlog++] = name;
    if (f->fail && !strcmp(f->fail, name)) {
        f->seen++;
        if (f->fail_nth == 0 || f->fail_nth == f->seen) return f->fail_err;
    }
    return 0;
}

static uint32_t f_start(void *c, const EtwSessionSpec *spec, uint64_t *session)
{
    (void)c;
    uint32_t e = rec("start");
    g_f.starts++;
    if (!e && g_f.exists_once) {
        g_f.exists_once = false;
        e = ETW_ERR_ALREADY_EXISTS;
    }
    if (e) return e;
    g_f.spec = *spec;
    memset(g_f.masks, 0, sizeof g_f.masks);
    g_f.masks[0] = spec->enable_flags;
    *session = 0x55;
    return 0;
}

static uint32_t f_stop(void *c, const char *name, EtwCounters *out)
{
    (void)c;
    uint32_t e = rec("stop");
    if (e) return e;
    if (g_f.nstopped < 8) snprintf(g_f.stopped[g_f.nstopped++], ETW_SESSION_NAME_MAX, "%s", name);
    if (out) *out = g_f.counters;
    os_mutex_lock(&g_mu);
    g_f.stop_flag = true;
    os_mutex_unlock(&g_mu);
    return 0;
}

static uint32_t f_query(void *c, uint64_t session, EtwCounters *out)
{
    (void)c;
    CHECK(session == 0x55);
    uint32_t e = rec("query");
    if (!e) *out = g_f.counters;
    return e;
}

static uint32_t f_list(void *c, void (*fn)(void *arg, const char *name), void *arg)
{
    (void)c;
    uint32_t e = rec("list");
    if (e) return e;
    for (int i = 0; i < g_f.nsessions; i++) fn(arg, g_f.sessions[i]);
    return 0;
}

static uint32_t f_set_stacks(void *c, uint64_t session, const EtwStackEvent *ev, uint32_t n)
{
    (void)c;
    CHECK(session == 0x55 && n <= 4);
    uint32_t e = rec(n ? "stacks_on" : "stacks_off");
    if (e) return e;
    g_f.nstacks = n;
    if (n) memcpy(g_f.stacks, ev, n * sizeof *ev);
    return 0;
}

static uint32_t f_get_groups(void *c, uint64_t session, uint32_t masks[ETW_GROUP_MASKS])
{
    (void)c;
    CHECK(session == 0x55);
    uint32_t e = rec("get_groups");
    if (!e) memcpy(masks, g_f.masks, sizeof g_f.masks);
    return e;
}

static uint32_t f_set_groups(void *c, uint64_t session, const uint32_t masks[ETW_GROUP_MASKS])
{
    (void)c;
    CHECK(session == 0x55);
    uint32_t e = rec("set_groups");
    if (!e) memcpy(g_f.masks, masks, sizeof g_f.masks);
    return e;
}

static uint32_t f_interval_get(void *c, uint32_t *iv)
{
    (void)c;
    uint32_t e = rec("interval_get");
    if (!e) *iv = g_f.read_back && g_f.interval != OLD_INTERVAL ? g_f.read_back : g_f.interval;
    return e;
}

static uint32_t f_interval_set(void *c, uint32_t iv)
{
    (void)c;
    uint32_t e = rec("interval_set");
    if (iv != OLD_INTERVAL && g_f.armed && g_f.guard.interval_changed) g_f.guard_changed_at_set = true;
    if (!e) g_f.interval = iv;
    return e;
}

static uint32_t f_consumer_open(void *c, const char *name, EtwRecordFn fn, void *arg, uint64_t *consumer)
{
    (void)c;
    CHECK(!strcmp(name, g_f.spec.name));
    uint32_t e = rec("consumer_open");
    if (e) return e;
    g_f.fn = fn;
    g_f.arg = arg;
    *consumer = 0x77;
    return 0;
}

/* Record i: ts 1000 + i, pid i, payload of (i % 300) * 7 bytes, byte k = i + k. */
static void make_record(uint32_t i, EtwRecord *r, uint8_t *payload)
{
    memset(r, 0, sizeof *r);
    r->ts = 1000 + i;
    r->pid = i;
    r->tid = i ^ 0x5a5a;
    r->provider = (uint16_t)(i % ETW_PROV_COUNT);
    r->opcode = (uint8_t)i;
    r->version = (uint8_t)(i >> 8);
    r->header_flags = 0x340;
    r->cpu = (uint16_t)(i % 22);
    r->user_len = (i % 300) * 7;
    for (uint32_t k = 0; k < r->user_len; k++) payload[k] = (uint8_t)(i + k);
    r->user = r->user_len ? payload : NULL;
}

static uint32_t f_consumer_run(void *c, uint64_t consumer)
{
    (void)c;
    CHECK(consumer == 0x77);
    static uint8_t payload[4096];
    for (uint32_t i = 0;; i++) {
        os_mutex_lock(&g_mu);
        bool closed = g_f.close_flag, stopped = g_f.stop_flag;
        uint32_t want = g_f.deliver;
        os_mutex_unlock(&g_mu);
        if (closed) return ETW_ERR_CANCELLED;
        if (i >= want) {
            if (stopped) return 0;
            os_sleep_ms(1);
            i--;
            continue;
        }
        EtwRecord r;
        make_record(i, &r, payload);
        g_f.fn(g_f.arg, &r);
        os_mutex_lock(&g_mu);
        g_f.delivered = i + 1;
        os_mutex_unlock(&g_mu);
    }
}

static void f_consumer_close(void *c, uint64_t consumer)
{
    (void)c;
    CHECK(consumer == 0x77);
    rec("consumer_close");
    g_f.closes++;
    os_mutex_lock(&g_mu);
    g_f.close_flag = true;
    os_mutex_unlock(&g_mu);
}

static uint64_t f_qpc(void *c) { (void)c; return 123456789; }
static uint64_t f_qpc_freq(void *c) { (void)c; return 10000000; }
static uint64_t f_ns(void *c) { (void)c; return 1; }
static uint32_t f_ncpu(void *c) { (void)c; return 22; }
static uint32_t f_self(void *c) { (void)c; return SELF_PID; }
static bool f_alive(void *c, uint32_t pid)
{
    (void)c;
    for (int i = 0; i < g_f.nalive; i++)
        if (g_f.alive[i] == pid) return true;
    return false;
}
static void f_sleep(void *c, uint32_t ms) { (void)c; (void)ms; }
static void f_guard(void *c, const EtwGuardState *st)
{
    (void)c;
    rec(st ? "guard" : "guard_off");
    g_f.armed = st != NULL;
    if (st) g_f.guard = *st;
}

static const EtwSys fake_sys = {
    NULL,
    f_start, f_stop, f_query, f_list, f_set_stacks, f_get_groups, f_set_groups, f_interval_get, f_interval_set,
    f_consumer_open, f_consumer_run, f_consumer_close,
    f_qpc, f_qpc_freq, f_ns, f_ns, f_ncpu, f_self, f_alive, f_sleep, NULL, f_guard, NULL,
};

static void fake_reset(void)
{
    memset(&g_f, 0, sizeof g_f);
    g_f.interval = OLD_INTERVAL;
}

static void session_new(EtwSession *s)
{
    etw_session_init(s, &fake_sys);
    s->ring_bytes = ETW_RING_BYTES_MIN;
}

static bool log_is(int from, const char *const *seq, int n)
{
    if (g_f.nlog - from != n) return false;
    for (int i = 0; i < n; i++)
        if (strcmp(g_f.log[from + i], seq[i])) return false;
    return true;
}

static int log_count(const char *name)
{
    int n = 0;
    for (int i = 0; i < g_f.nlog; i++) n += !strcmp(g_f.log[i], name);
    return n;
}

/* ---------------------------------------------------------- pure parts */

static void test_rate(void)
{
    CHECK(etw_interval_for(1000) == 10000);
    CHECK(etw_interval_for(10) == 1000000);
    CHECK(etw_interval_for(8000) == 1250);
    CHECK(etw_interval_for(8192) == ETW_INTERVAL_AT_MAX && ETW_INTERVAL_AT_MAX == 1221);
    CHECK(etw_interval_for(8193) == 1221);
    CHECK(etw_interval_for(10000) == 1221);
    CHECK(etw_rate_in_effect(10000) == 8192 && etw_rate_in_effect(8192) == 8192 && etw_rate_in_effect(1000) == 1000);
    /* the interval is never shorter than the clamp's */
    for (uint32_t hz = 10; hz <= 20000; hz += 7) CHECK(etw_interval_for(hz) >= 1221);
}

static void test_name_parse(void)
{
    uint32_t pid = 0;
    CHECK(etw_session_name_parse("profiler-123-4", &pid) && pid == 123);
    CHECK(etw_session_name_parse("profiler-0-0", &pid) && pid == 0);
    CHECK(!etw_session_name_parse("profiler-123", &pid));
    CHECK(!etw_session_name_parse("profiler-123-", &pid));
    CHECK(!etw_session_name_parse("profiler--4", &pid));
    CHECK(!etw_session_name_parse("profiler-12a-4", &pid));
    CHECK(!etw_session_name_parse("profiler-1-2-3", &pid));
    CHECK(!etw_session_name_parse("profiler-99999999999-1", &pid));
    CHECK(!etw_session_name_parse("NT Kernel Logger", &pid));
    CHECK(!etw_session_name_parse("xprofiler-1-2", &pid));
}

/* ------------------------------------------------------------- session */

static const char *const start_seq[] = {
    "list", "interval_get", "guard", "guard", "interval_set", "interval_get", "start", "stacks_on", "consumer_open",
};
#define N_START (int)(sizeof start_seq / sizeof start_seq[0])
static const char *const teardown_seq[] = { "stop", "interval_set", "guard", "consumer_close", "guard_off" };
#define N_TEARDOWN (int)(sizeof teardown_seq / sizeof teardown_seq[0])

static void test_start_order(void)
{
    fake_reset();
    EtwSession s;
    session_new(&s);
    CHECK(etw_session_start(&s, 1000, false) == BACKEND_OK);
    CHECK(log_is(0, start_seq, N_START));
    CHECK(s.configured && s.started && !s.paused && g_f.armed && g_f.guard_changed_at_set);
    CHECK(s.rate_hz == 1000 && s.interval == 10000 && s.old_interval == OLD_INTERVAL);
    CHECK(s.start_qpc == 123456789);
    /* the session: system logger spec, CSwitch on in every mode, no DPC or INTERRUPT */
    char want[ETW_SESSION_NAME_MAX];
    snprintf(want, sizeof want, "profiler-%u-", SELF_PID);
    CHECK(!strncmp(g_f.spec.name, want, strlen(want)) && !strcmp(s.name, g_f.spec.name));
    CHECK(!strcmp(g_f.guard.session, s.name) && g_f.guard.old_interval == OLD_INTERVAL);
    CHECK(g_f.spec.enable_flags == ETW_FLAGS_CAPTURE);
    CHECK(g_f.spec.enable_flags & ETW_FLAG_CSWITCH);
    CHECK(g_f.spec.enable_flags & ETW_FLAG_DISPATCHER);
    CHECK(g_f.spec.enable_flags & ETW_FLAG_PROFILE);
    CHECK(!(g_f.spec.enable_flags & 0x00000020u) && !(g_f.spec.enable_flags & 0x00000040u)); /* DPC, INTERRUPT */
    CHECK(g_f.spec.buffer_kb == 1024 && g_f.spec.min_buffers == 60 && g_f.spec.max_buffers == 316);
    CHECK(g_f.spec.flush_s == 1);
    /* wait stacks off: stack walks on SampledProfile only */
    CHECK(g_f.nstacks == 1 && g_f.stacks[0].provider == ETW_PROV_PERFINFO &&
          g_f.stacks[0].opcode == ETW_OP_SAMPLED_PROFILE);
    CHECK(etw_session_start(&s, 1000, false) == BACKEND_ERR_STATE); /* one at a time */

    int from = g_f.nlog;
    CHECK(etw_session_teardown(&s) == 0);
    CHECK(log_is(from, teardown_seq, N_TEARDOWN));
    CHECK(!g_f.armed && !s.configured && !s.started && g_f.interval == OLD_INTERVAL);
    CHECK(!strcmp(g_f.stopped[0], s.name) && g_f.closes == 1);
    from = g_f.nlog;
    CHECK(etw_session_teardown(&s) == 0); /* again: nothing */
    CHECK(g_f.nlog == from);

    /* wait stacks on: CSwitch too; another session gets another name */
    char first[ETW_SESSION_NAME_MAX];
    memcpy(first, s.name, sizeof first);
    fake_reset();
    session_new(&s);
    CHECK(etw_session_start(&s, 1000, true) == BACKEND_OK);
    CHECK(g_f.nstacks == 2 && g_f.stacks[1].provider == ETW_PROV_THREAD &&
          g_f.stacks[1].opcode == ETW_OP_THREAD_CSWITCH);
    CHECK(g_f.spec.enable_flags == ETW_FLAGS_CAPTURE); /* the groups do not depend on it */
    CHECK(strcmp(first, s.name) != 0);
    etw_session_teardown(&s);

    /* Smaller buffers and a lower max for the forced-loss run; the max
     * never under the minimum */
    fake_reset();
    session_new(&s);
    s.buffer_kb = 64;
    s.max_buffers = 1;
    CHECK(etw_session_start(&s, 1000, true) == BACKEND_OK);
    CHECK(g_f.spec.buffer_kb == 64 && g_f.spec.min_buffers == 60 && g_f.spec.max_buffers == 60);
    etw_session_teardown(&s);
    fake_reset();
    session_new(&s);
    s.max_buffers = 100;
    CHECK(etw_session_start(&s, 1000, true) == BACKEND_OK);
    CHECK(g_f.spec.buffer_kb == 1024 && g_f.spec.max_buffers == 100);
    etw_session_teardown(&s);
}

/* A 10 kHz request: set as interval 1221 and reported as 8192 Hz, although
 * the interval reads back as 1000 (the silent clamp). */
static void test_rate_clamp(void)
{
    fake_reset();
    g_f.read_back = 1000;
    EtwSession s;
    session_new(&s);
    CHECK(etw_session_start(&s, 10000, true) == BACKEND_OK);
    CHECK(g_f.interval == 1221 && s.interval == 1221 && s.rate_hz == 8192);
    CHECK(s.interval_read == 1000);
    CHECK(etw_session_set_rate(&s, 9000) == BACKEND_OK && s.rate_hz == 8192 && g_f.interval == 1221);
    CHECK(etw_session_set_rate(&s, 8192) == BACKEND_OK && s.rate_hz == 8192 && g_f.interval == 1221);
    etw_session_teardown(&s);
    CHECK(g_f.interval == OLD_INTERVAL);
}

static void test_set_rate(void)
{
    fake_reset();
    EtwSession s;
    session_new(&s);
    CHECK(etw_session_set_rate(&s, 500) == BACKEND_ERR_STATE);
    CHECK(etw_session_start(&s, 1000, false) == BACKEND_OK);
    CHECK(etw_session_set_rate(&s, 500) == BACKEND_OK && g_f.interval == 20000 && s.rate_hz == 500);
    CHECK(etw_session_set_rate(&s, 0) == BACKEND_ERR_INVALID);
    /* refused: the old interval is put back, the rate stays */
    g_f.fail = "interval_set";
    g_f.fail_err = ETW_ERR_INVALID_PARAMETER;
    g_f.fail_nth = 1;
    g_f.seen = 0;
    CHECK(etw_session_set_rate(&s, 2000) == BACKEND_ERR_SYSTEM);
    CHECK(g_f.interval == 20000 && s.rate_hz == 500 && s.interval == 20000);
    CHECK(s.failed_step == NULL); /* not a start error */
    g_f.fail = NULL;
    /* while paused too */
    CHECK(etw_session_pause(&s) == BACKEND_OK);
    CHECK(etw_session_set_rate(&s, 100) == BACKEND_OK && g_f.interval == 100000);
    CHECK(etw_session_teardown(&s) == 0);
    CHECK(g_f.interval == OLD_INTERVAL); /* restored at stop */
}

static void test_refused_start(void)
{
    EtwSession s;
    char line[256];

    /* no free system logger slot */
    fake_reset();
    g_f.fail = "start";
    g_f.fail_err = ETW_ERR_NO_SYSTEM_RESOURCES;
    session_new(&s);
    CHECK(etw_session_start(&s, 1000, true) == BACKEND_ERR_IN_USE);
    CHECK(!s.configured && !s.started && !g_f.armed && g_f.interval == OLD_INTERVAL);
    CHECK(log_count("consumer_open") == 0 && log_count("stop") == 0); /* never started: nothing to stop */
    CHECK(s.failed_step && !strcmp(s.failed_step, "StartTraceW") && s.err == ETW_ERR_NO_SYSTEM_RESOURCES);
    etw_session_error_line(&s, line, sizeof line);
    CHECK(strstr(line, "StartTraceW failed (error 1450)") == line && strstr(line, "no free system logger slot"));

    /* not elevated: the first call fails, nothing was changed */
    fake_reset();
    g_f.fail = "interval_get";
    g_f.fail_err = ETW_ERR_ACCESS_DENIED;
    session_new(&s);
    CHECK(etw_session_start(&s, 1000, true) == BACKEND_ERR_PERMISSION);
    CHECK(!s.configured && log_count("guard") == 0 && log_count("interval_set") == 0 && log_count("start") == 0);
    etw_session_error_line(&s, line, sizeof line);
    CHECK(strstr(line, "elevated") != NULL);

    /* the interval refused (unelevated it is 1314): undone, the
     * guard disarmed */
    fake_reset();
    g_f.fail = "interval_set";
    g_f.fail_err = ETW_ERR_PRIVILEGE_NOT_HELD;
    g_f.fail_nth = 1;
    session_new(&s);
    CHECK(etw_session_start(&s, 1000, true) == BACKEND_ERR_PERMISSION);
    CHECK(!s.configured && !g_f.armed && log_count("start") == 0);
    CHECK(!strcmp(s.failed_step, "TraceSetInformation(profile interval)"));

    /* stack walks refused after the start: session stopped, interval back */
    fake_reset();
    g_f.fail = "stacks_on";
    g_f.fail_err = ETW_ERR_NOT_SUPPORTED;
    session_new(&s);
    CHECK(etw_session_start(&s, 1000, true) == BACKEND_ERR_SYSTEM);
    CHECK(!s.configured && !g_f.armed && g_f.interval == OLD_INTERVAL && g_f.nstopped == 1);
    CHECK(log_count("consumer_open") == 0);
    etw_session_error_line(&s, line, sizeof line);
    CHECK(!strcmp(line, "TraceSetInformation(stack walks) failed (error 50)"));

    /* the consumer refused */
    fake_reset();
    g_f.fail = "consumer_open";
    g_f.fail_err = ETW_ERR_INVALID_PARAMETER;
    session_new(&s);
    CHECK(etw_session_start(&s, 1000, true) == BACKEND_ERR_SYSTEM);
    CHECK(!s.configured && !g_f.armed && g_f.nstopped == 1 && g_f.closes == 0);
    CHECK(!strcmp(s.failed_step, "OpenTraceW"));

    /* a session of our own name runs (leaked): stopped, started again */
    fake_reset();
    g_f.exists_once = true;
    session_new(&s);
    CHECK(etw_session_start(&s, 1000, true) == BACKEND_OK);
    CHECK(g_f.starts == 2 && g_f.nstopped == 1 && !strcmp(g_f.stopped[0], s.name));
    CHECK(s.failed_step == NULL);
    etw_session_teardown(&s);

    /* nothing failed: an empty line */
    etw_session_error_line(&s, line, sizeof line);
    CHECK(line[0] == 0);
}

static void test_stale(void)
{
    fake_reset();
    static char self_name[ETW_SESSION_NAME_MAX];
    snprintf(self_name, sizeof self_name, "profiler-%u-9", SELF_PID);
    const char *list[] = { "profiler-111-1", "profiler-222-3", self_name, "NT Kernel Logger", "profiler-x-1",
                           "profiler-333-12" };
    g_f.nsessions = 6;
    memcpy(g_f.sessions, list, sizeof list);
    g_f.alive[g_f.nalive++] = 222;
    EtwSession s;
    session_new(&s);
    CHECK(etw_session_start(&s, 1000, false) == BACKEND_OK);
    /* dead helpers' and our own earlier one (a failed stop), not the live 222 */
    CHECK(s.stale_stopped == 3 && g_f.nstopped == 3);
    CHECK(!strcmp(g_f.stopped[0], "profiler-111-1") && !strcmp(g_f.stopped[1], self_name) &&
          !strcmp(g_f.stopped[2], "profiler-333-12"));
    CHECK(strcmp(s.name, self_name) != 0);
    etw_session_teardown(&s);

    /* a refused listing is not fatal */
    fake_reset();
    g_f.fail = "list";
    g_f.fail_err = ETW_ERR_ACCESS_DENIED;
    session_new(&s);
    CHECK(etw_session_start(&s, 1000, false) == BACKEND_OK && s.failed_step == NULL);
    etw_session_teardown(&s);
}

/* A stop or a restore that fails is kept: the session stays configured, the
 * guard armed with what is left, and the next teardown tries again. */
static void test_failed_undo(void)
{
    EtwSession s;

    /* the stop fails */
    fake_reset();
    session_new(&s);
    CHECK(etw_session_start(&s, 1000, true) == BACKEND_OK);
    g_f.fail = "stop";
    g_f.fail_err = ETW_ERR_ACCESS_DENIED;
    uint64_t inc = 0;
    CHECK(etw_session_stop_trace(&s, &inc) == ETW_ERR_ACCESS_DENIED);
    CHECK(!s.started && s.may_run && !s.interval_changed && g_f.interval == OLD_INTERVAL);
    CHECK(etw_session_pause(&s) == BACKEND_ERR_STATE && etw_session_set_rate(&s, 100) == BACKEND_ERR_STATE);
    CHECK(etw_session_teardown(&s) == ETW_ERR_ACCESS_DENIED);
    CHECK(s.configured && s.may_run && s.ring == NULL && !s.thread_started && g_f.closes == 1);
    CHECK(g_f.armed && !strcmp(g_f.guard.session, s.name) && !g_f.guard.interval_changed);
    CHECK(log_count("stop") == 2 && g_f.nstopped == 0);
    g_f.fail = NULL;
    CHECK(etw_session_teardown(&s) == 0);
    CHECK(!s.configured && !s.may_run && !g_f.armed && g_f.nstopped == 1 && !strcmp(g_f.stopped[0], s.name));
    CHECK(g_f.closes == 1);
    CHECK(etw_session_teardown(&s) == 0 && log_count("stop") == 3); /* done: nothing more */

    /* the restore fails */
    fake_reset();
    session_new(&s);
    CHECK(etw_session_start(&s, 1000, true) == BACKEND_OK);
    g_f.fail = "interval_set";
    g_f.fail_err = ETW_ERR_INVALID_PARAMETER;
    g_f.fail_nth = 1; /* the restore; a retry then works */
    CHECK(etw_session_teardown(&s) == ETW_ERR_INVALID_PARAMETER);
    CHECK(s.configured && !s.may_run && s.interval_changed && g_f.interval == 10000);
    CHECK(g_f.armed && g_f.guard.interval_changed && g_f.guard.old_interval == OLD_INTERVAL);
    CHECK(g_f.guard.session[0] == 0); /* the session is known stopped */
    g_f.fail = NULL;
    CHECK(etw_session_teardown(&s) == 0);
    CHECK(!s.configured && !s.interval_changed && g_f.interval == OLD_INTERVAL && !g_f.armed);
    CHECK(log_count("stop") == 1);
}

static void test_pause(void)
{
    fake_reset();
    EtwSession s;
    session_new(&s);
    CHECK(etw_session_pause(&s) == BACKEND_ERR_STATE);
    CHECK(etw_session_start(&s, 1000, true) == BACKEND_OK);
    CHECK(etw_session_resume(&s) == BACKEND_ERR_STATE);
    CHECK(g_f.masks[0] & ETW_FLAG_PROFILE);

    int from = g_f.nlog;
    CHECK(etw_session_pause(&s) == BACKEND_OK);
    static const char *const pause_seq[] = { "get_groups", "set_groups", "stacks_off" };
    CHECK(log_is(from, pause_seq, 3));
    CHECK(!(g_f.masks[0] & ETW_FLAG_PROFILE) && g_f.nstacks == 0);
    CHECK(g_f.masks[0] == (ETW_FLAGS_CAPTURE & ~ETW_FLAG_PROFILE)); /* CSwitch and the rest stay */
    CHECK(s.paused && !s.pause_refused);
    CHECK(etw_session_pause(&s) == BACKEND_ERR_STATE);

    from = g_f.nlog;
    CHECK(etw_session_resume(&s) == BACKEND_OK);
    static const char *const resume_seq[] = { "stacks_on", "get_groups", "set_groups" };
    CHECK(log_is(from, resume_seq, 3));
    CHECK(g_f.masks[0] == ETW_FLAGS_CAPTURE && g_f.nstacks == 2 && !s.paused);

    /* the session refuses the flag change: pause still works (decoder drop) */
    g_f.fail = "set_groups";
    g_f.fail_err = ETW_ERR_INVALID_PARAMETER;
    CHECK(etw_session_pause(&s) == BACKEND_OK);
    CHECK(s.paused && s.pause_refused && !s.pause_groups_cleared && s.pause_stacks_cleared);
    CHECK(s.failed_step == NULL);
    g_f.fail = NULL;
    CHECK(etw_session_resume(&s) == BACKEND_OK);
    CHECK(!s.paused && !s.pause_refused && g_f.nstacks == 2 && (g_f.masks[0] & ETW_FLAG_PROFILE));
    CHECK(log_count("set_groups") == 3); /* the refused one and the first pause/resume pair */

    /* teardown while paused */
    CHECK(etw_session_pause(&s) == BACKEND_OK);
    CHECK(etw_session_teardown(&s) == 0 && !s.paused && !g_f.armed);
}

/* With ControlTraceW(UPDATE) the pause stops PROFILE there; resume
 * updates back and sets the stack list and the group masks again (the fake
 * UPDATE resets both, as the real one may). A refused UPDATE falls back to the
 * group masks. */
static uint32_t g_update_flags;

static uint32_t f_update(void *c, const char *name, uint32_t flags)
{
    (void)c;
    CHECK(!strcmp(name, g_f.spec.name));
    uint32_t e = rec("update");
    if (e) return e;
    g_update_flags = flags;
    g_f.nstacks = 0;
    memset(g_f.masks, 0, sizeof g_f.masks);
    g_f.masks[0] = flags;
    return 0;
}

static void test_pause_update(void)
{
    fake_reset();
    static EtwSys upd;
    upd = fake_sys;
    upd.update_flags = f_update;
    EtwSession s;
    etw_session_init(&s, &upd);
    s.ring_bytes = ETW_RING_BYTES_MIN;
    CHECK(etw_session_start(&s, 1000, true) == BACKEND_OK);

    int from = g_f.nlog;
    CHECK(etw_session_pause(&s) == BACKEND_OK);
    static const char *const pause_seq[] = { "update", "stacks_off" };
    CHECK(log_is(from, pause_seq, 2));
    CHECK(s.pause_updated && !s.pause_groups_cleared && !s.pause_refused && s.paused);
    CHECK(g_update_flags == (ETW_FLAGS_CAPTURE & ~ETW_FLAG_PROFILE) && g_f.nstacks == 0);

    from = g_f.nlog;
    CHECK(etw_session_resume(&s) == BACKEND_OK);
    static const char *const resume_seq[] = { "update", "stacks_on", "get_groups", "set_groups" };
    CHECK(log_is(from, resume_seq, 4));
    CHECK(g_update_flags == ETW_FLAGS_CAPTURE && g_f.masks[0] == ETW_FLAGS_CAPTURE && g_f.nstacks == 2);
    CHECK(!s.pause_updated && !s.paused && !s.pause_refused);

    /* UPDATE refused: the group masks instead */
    g_f.fail = "update";
    g_f.fail_err = ETW_ERR_INVALID_PARAMETER;
    from = g_f.nlog;
    CHECK(etw_session_pause(&s) == BACKEND_OK);
    static const char *const fallback_seq[] = { "update", "get_groups", "set_groups", "stacks_off" };
    CHECK(log_is(from, fallback_seq, 4));
    CHECK(!s.pause_updated && s.pause_groups_cleared && !s.pause_refused && s.failed_step == NULL);
    CHECK(s.refused_step == NULL && s.refused_err == 0); /* the fallback worked: nothing refused */
    g_f.fail = NULL;
    from = g_f.nlog;
    CHECK(etw_session_resume(&s) == BACKEND_OK);
    static const char *const fallback_resume[] = { "stacks_on", "get_groups", "set_groups" };
    CHECK(log_is(from, fallback_resume, 3));

    /* UPDATE back refused on resume: a refusal, named; stack walks still on */
    CHECK(etw_session_pause(&s) == BACKEND_OK && s.pause_updated);
    g_f.fail = "update";
    g_f.fail_err = ETW_ERR_ACCESS_DENIED;
    g_f.fail_nth = 0;
    CHECK(etw_session_resume(&s) == BACKEND_ERR_SYSTEM);
    CHECK(!s.paused && s.pause_refused && s.refused_step && !strcmp(s.refused_step, "ControlTraceW(UPDATE, PROFILE on)"));
    CHECK(s.refused_err == ETW_ERR_ACCESS_DENIED && s.failed_step == NULL && g_f.nstacks == 2);
    g_f.fail = NULL;
    CHECK(g_update_flags == (ETW_FLAGS_CAPTURE & ~ETW_FLAG_PROFILE)); /* PROFILE is still off */

    /* the retry: pause again (pause_updated still set from the refused
     * resume), then resume runs the UPDATE back again and it works */
    CHECK(s.pause_updated);
    from = g_f.nlog;
    CHECK(etw_session_pause(&s) == BACKEND_OK && !s.pause_refused && s.refused_step == NULL);
    CHECK(log_is(from, pause_seq, 2));
    from = g_f.nlog;
    CHECK(etw_session_resume(&s) == BACKEND_OK);
    CHECK(log_is(from, resume_seq, 4));
    CHECK(!s.pause_updated && g_update_flags == ETW_FLAGS_CAPTURE && g_f.nstacks == 2 && !s.pause_refused);

    /* a half pause: UPDATE works, stack walks off refused; resume restores both */
    g_f.fail = "stacks_off";
    g_f.fail_err = ETW_ERR_INVALID_PARAMETER;
    CHECK(etw_session_pause(&s) == BACKEND_OK);
    CHECK(s.pause_updated && !s.pause_stacks_cleared && s.pause_refused);
    CHECK(s.refused_step && !strcmp(s.refused_step, "TraceSetInformation(stack walks off)"));
    g_f.fail = NULL;
    from = g_f.nlog;
    CHECK(etw_session_resume(&s) == BACKEND_OK);
    CHECK(log_is(from, resume_seq, 4)); /* update, then stack walks and group masks again */
    CHECK(!s.pause_refused && g_f.nstacks == 2 && g_update_flags == ETW_FLAGS_CAPTURE);

    /* after UPDATE back, a failed group-mask set is only logged */
    CHECK(etw_session_pause(&s) == BACKEND_OK);
    g_f.fail = "set_groups";
    g_f.fail_err = ETW_ERR_INVALID_PARAMETER;
    CHECK(etw_session_resume(&s) == BACKEND_OK);
    CHECK(!s.pause_refused && s.refused_step == NULL && !s.paused);
    g_f.fail = NULL;
    CHECK(etw_session_teardown(&s) == 0 && !g_f.armed);
}

static void test_counters(void)
{
    fake_reset();
    EtwSession s;
    session_new(&s);
    uint64_t inc = 99;
    CHECK(etw_session_query(&s, &inc) == 0 && inc == 0); /* not started */
    CHECK(etw_session_start(&s, 1000, true) == BACKEND_OK);
    CHECK(etw_session_query(&s, &inc) == 0 && inc == 0);
    g_f.counters.events_lost = 3;
    CHECK(etw_session_query(&s, &inc) == 0 && inc == 3);
    CHECK(etw_session_query(&s, &inc) == 0 && inc == 0);
    g_f.counters.events_lost = 5;
    g_f.counters.rt_buffers_lost = 1;
    CHECK(etw_session_query(&s, &inc) == 0 && inc == 3);
    g_f.fail = "query";
    g_f.fail_err = ETW_ERR_NOT_FOUND;
    CHECK(etw_session_query(&s, &inc) == ETW_ERR_NOT_FOUND && inc == 0);
    g_f.fail = NULL;
    g_f.counters.events_lost = 9;
    CHECK(etw_session_stop_trace(&s, &inc) == 0 && inc == 4); /* the final counters */
    CHECK(!s.started && g_f.interval == OLD_INTERVAL && s.configured);
    CHECK(etw_session_stop_trace(&s, &inc) == 0 && inc == 0);
    CHECK(etw_session_query(&s, &inc) == 0 && inc == 0);
    CHECK(etw_session_teardown(&s) == 0 && g_f.nstopped == 1);
}

/* ------------------------------------------------------------- consumer */

typedef struct {
    uint32_t next;
    uint32_t bad;
} DrainCheck;

static void drain_check(void *arg, const EtwRecord *r)
{
    DrainCheck *d = arg;
    static uint8_t payload[4096];
    EtwRecord want;
    make_record(d->next, &want, payload);
    bool ok = r->ts == want.ts && r->pid == want.pid && r->tid == want.tid && r->provider == want.provider &&
              r->opcode == want.opcode && r->version == want.version && r->header_flags == want.header_flags &&
              r->cpu == want.cpu && r->user_len == want.user_len &&
              (want.user_len == 0 || !memcmp(r->user, want.user, want.user_len));
    if (!ok) d->bad++;
    d->next++;
}

/* Records go through the ring whole and in order, across many wraps; the
 * consumer waits on a full ring and goes on once it is drained. */
static void test_ring(void)
{
    fake_reset();
    g_f.deliver = 20000; /* ~21 MB through a 1 MB ring */
    EtwSession s;
    session_new(&s);
    CHECK(etw_session_start(&s, 1000, true) == BACKEND_OK);
    DrainCheck d = { 0, 0 };
    uint32_t spins = 0;
    while (d.next < 20000 && spins < 200000) {
        if (etw_session_drain(&s, drain_check, &d, 0) == 0) {
            os_sleep_ms(1);
            spins++;
        }
    }
    CHECK(d.next == 20000 && d.bad == 0);
    CHECK(etw_session_records(&s) == 20000);
    CHECK(s.ring_waits > 0 && s.ring_dropped == 0 && s.ring_peak <= s.ring_cap);
    uint32_t err = 99;
    CHECK(!etw_session_consumer_finished(&s, &err));

    /* stop: ProcessTrace returns by itself, nothing more in the ring */
    CHECK(etw_session_stop_trace(&s, NULL) == 0);
    spins = 0;
    while (!etw_session_consumer_finished(&s, &err) && spins++ < 5000) os_sleep_ms(1);
    CHECK(etw_session_consumer_finished(&s, &err) && err == 0);
    CHECK(etw_session_drain(&s, drain_check, &d, 0) == 0);
    CHECK(etw_session_teardown(&s) == 0 && g_f.closes == 1);

    /* drain with a limit */
    fake_reset();
    g_f.deliver = 50;
    session_new(&s);
    CHECK(etw_session_start(&s, 1000, true) == BACKEND_OK);
    spins = 0;
    while (etw_session_records(&s) < 50 && spins++ < 5000) os_sleep_ms(1);
    d.next = d.bad = 0;
    CHECK(etw_session_drain(&s, drain_check, &d, 20) == 20);
    CHECK(etw_session_drain(&s, drain_check, &d, 0) == 30 && d.bad == 0);
    etw_session_teardown(&s);
}

/* A full ring and no drain left: teardown releases the consumer's wait,
 * closes the consumer and joins it. */
static void test_teardown_full_ring(void)
{
    fake_reset();
    g_f.deliver = 1000000;
    EtwSession s;
    session_new(&s);
    CHECK(etw_session_start(&s, 1000, true) == BACKEND_OK);
    uint32_t spins = 0;
    for (;;) {
        os_mutex_lock(&s.mu);
        bool waiting = s.ring_waits > 0;
        os_mutex_unlock(&s.mu);
        if (waiting || spins++ > 5000) break;
        os_sleep_ms(1);
    }
    CHECK(spins <= 5000);
    CHECK(etw_session_teardown(&s) == 0);
    CHECK(g_f.closes == 1 && !s.thread_started && s.ring == NULL && !g_f.armed);
    os_mutex_lock(&g_mu);
    CHECK(g_f.delivered < 1000000);
    os_mutex_unlock(&g_mu);
}

/* The parts of the real layer that need no elevation. */
static void test_sys_win32_unelevated(void)
{
    const EtwSys *sys = etw_sys_win32();
    EtwDeviceMap map;
    CHECK(sys->devices(sys->ctx, &map) == 0 && map.n > 0);
    bool c = false;
    for (uint32_t i = 0; i < map.n; i++) {
        CHECK(map.dev[i].dos_len == 2 && map.dev[i].dos[1] == ':');
        CHECK(map.dev[i].nt_len > 0 && map.dev[i].nt_len < ETW_DEVICE_NT_MAX && map.dev[i].nt[0] == '\\');
        if (map.dev[i].dos[0] == 'C') c = !strncmp(map.dev[i].nt, "\\Device\\", 8);
    }
    CHECK(c);
    CHECK(sys->pid_alive(sys->ctx, sys->self_pid(sys->ctx)));
    CHECK(sys->pid_alive(sys->ctx, 4)); /* System: exists, not openable */
    CHECK(!sys->pid_alive(sys->ctx, 0xFFFFFFF0u));
    CHECK(sys->qpc_freq(sys->ctx) > 0 && sys->ncpu(sys->ctx) > 0);
    uint64_t a = sys->qpc(sys->ctx), b = sys->qpc(sys->ctx);
    CHECK(b >= a);
}

/* ---------------------------------------------------- live, elevated, opt-in */

typedef struct {
    uint64_t after_qpc;   /* count the *_after fields for records at or after this */
    uint64_t profile, profile_after, stacks, cswitch, records, stacks_after;
} LiveCount;

static void live_count(void *arg, const EtwRecord *r)
{
    LiveCount *c = arg;
    c->records++;
    if (r->provider == ETW_PROV_PERFINFO && r->opcode == ETW_OP_SAMPLED_PROFILE) {
        c->profile++;
        if (c->after_qpc && r->ts >= c->after_qpc) c->profile_after++;
    }
    if (r->provider == ETW_PROV_STACKWALK) {
        c->stacks++; /* also the walks of events before the pause, delivered up to FlushTimer later */
        if (c->after_qpc && r->ts >= c->after_qpc) c->stacks_after++;
    }
    if (r->provider == ETW_PROV_THREAD && r->opcode == ETW_OP_THREAD_CSWITCH) c->cswitch++;
}

static void live_drain_for(EtwSession *s, LiveCount *c, uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t += 10) {
        etw_session_drain(s, live_count, c, 0);
        os_sleep_ms(10);
    }
    etw_session_drain(s, live_count, c, 0);
}

static void live_log(void *ctx, const char *step, uint32_t err, const char *detail)
{
    (void)ctx;
    printf("  %-52s %s%u%s%s\n", step, err ? "error " : "ok ", err, detail ? "  " : "", detail ? detail : "");
}

typedef struct {
    const char *name;
    bool        found;
} FindName;

static void find_name(void *arg, const char *name)
{
    FindName *f = arg;
    if (!strcmp(f->name, name)) f->found = true;
}

/* PROF_ETW_LIVE=1, elevated: one real session through etw_sys_win32, to see
 * pause by group flags (untested in W1), an empty stack list, the clamp and
 * the restore before the selfcheck. Prints what it saw. */
static void test_live(void)
{
    const char *v = getenv("PROF_ETW_LIVE");
    if (!v || !v[0]) return;
    const EtwSys *sys = etw_sys_win32();
    EtwSession s;
    etw_session_init(&s, sys);
    s.log = live_log;
    printf("live session check\n");
    BackendStatus st = etw_session_start(&s, 1000, true);
    if (st != BACKEND_OK) {
        char line[256];
        etw_session_error_line(&s, line, sizeof line);
        printf("  start refused (%d): %s\n", (int)st, line);
        CHECK(st == BACKEND_OK);
        return;
    }
    uint64_t freq = sys->qpc_freq(sys->ctx);
    LiveCount run = { 0, 0, 0, 0, 0, 0, 0 };
    live_drain_for(&s, &run, 2000);
    printf("  running 2 s: %llu records, %llu SampledProfile, %llu StackWalk, %llu CSwitch\n",
           (unsigned long long)run.records, (unsigned long long)run.profile, (unsigned long long)run.stacks,
           (unsigned long long)run.cswitch);
    CHECK(run.profile > 0 && run.stacks > 0 && run.cswitch > 0);

    CHECK(etw_session_pause(&s) == BACKEND_OK);
    LiveCount paused = { sys->qpc(sys->ctx) + freq / 100, 0, 0, 0, 0, 0, 0 }; /* 10 ms after the call */
    live_drain_for(&s, &paused, 2500); /* FlushTimer 1 s: older records arrive first */
    printf("  paused 2.5 s (pause_refused %d, by UPDATE %d): %llu SampledProfile and %llu StackWalk after the pause + "
           "10 ms (%llu StackWalk in all, earlier events' walks delivered late), %llu CSwitch\n",
           (int)s.pause_refused, (int)s.pause_updated, (unsigned long long)paused.profile_after,
           (unsigned long long)paused.stacks_after, (unsigned long long)paused.stacks,
           (unsigned long long)paused.cswitch);
    CHECK(!s.pause_refused && paused.profile_after == 0 && paused.stacks_after == 0);
    CHECK(etw_session_resume(&s) == BACKEND_OK);
    CHECK(etw_session_set_rate(&s, 10000) == BACKEND_OK && s.interval == 1221 && s.rate_hz == 8192);
    LiveCount resumed = { 0, 0, 0, 0, 0, 0, 0 };
    live_drain_for(&s, &resumed, 2000);
    printf("  resumed at 10 kHz asked (interval %u, reads back %u): %llu SampledProfile, %llu StackWalk\n",
           s.interval, s.interval_read, (unsigned long long)resumed.profile, (unsigned long long)resumed.stacks);
    CHECK(resumed.profile > 0);

    uint64_t lost = 0;
    CHECK(etw_session_query(&s, &lost) == 0);
    uint32_t old = s.old_interval;
    char name[ETW_SESSION_NAME_MAX];
    memcpy(name, s.name, sizeof name);
    CHECK(etw_session_stop_trace(&s, &lost) == 0);
    uint32_t err = 0;
    for (int i = 0; i < 1500 && !etw_session_consumer_finished(&s, &err); i++) live_drain_for(&s, &resumed, 10);
    printf("  stopped: consumer finished %d (ProcessTrace %u), lost %llu, ring waits %llu, peak %llu bytes\n",
           (int)etw_session_consumer_finished(&s, NULL), err, (unsigned long long)s.counters.events_lost,
           (unsigned long long)s.ring_waits, (unsigned long long)s.ring_peak);
    CHECK(etw_session_teardown(&s) == 0);
    uint32_t now = 0;
    CHECK(sys->interval_get(sys->ctx, &now) == 0 && now == old);
    FindName f = { name, false };
    CHECK(sys->list_sessions(sys->ctx, find_name, &f) == 0 && !f.found);
    printf("  interval after: %u (was %u); session %s %s\n", now, old, name, f.found ? "STILL RUNS" : "gone");
}

int test_etw_session(void)
{
    failures = 0;
    if (!os_mutex_init(&g_mu)) return 1;
    test_rate();
    test_name_parse();
    test_start_order();
    test_rate_clamp();
    test_set_rate();
    test_refused_start();
    test_stale();
    test_failed_undo();
    test_pause();
    test_pause_update();
    test_counters();
    test_ring();
    test_teardown_full_ring();
    test_sys_win32_unelevated();
    test_live();
    os_mutex_destroy(&g_mu);
    return failures;
}
