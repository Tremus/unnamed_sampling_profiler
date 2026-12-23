/* The Windows backend (windows_backend.c) over a fake EtwSys, unelevated.
 * A replay of build/etw_1k.raw through the whole backend (when present); a
 * real launch of cmd.exe held and released with this process as the GUI,
 * ended through the exit-watch path; refusals; an attach to this process.
 * Lives in tests/capture/windows/ because it names ETW types; tests/test_main.c
 * calls test_windows_backend(). The elevated path is checked by hand. */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_proc.h"
#include "base/os_thread.h"
#include "base/os_time.h"
#include "base/os_user.h"
#include "capture/backend.h"
#include "capture/windows/etw_raw.h"
#include "capture/windows/etw_sys.h"
#include "capture/windows/etw_types.h"
#include "capture/windows/windows_backend.h"

int test_windows_backend(void);

static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define OLD_INTERVAL 5000u
#define VOL          "\\Device\\HarddiskVolume4" /* drive C: when the ETW recordings were made */

/* ------------------------------------------------------------ fake EtwSys */

typedef struct {
    /* set by the test before a capture */
    const uint8_t *file;       /* ETWRAWS1 frames to replay, or NULL: deliver nothing */
    size_t         file_len;
    uint64_t       freq;
    uint32_t       fail_start;
    bool           real_clock; /* qpc from os_mono_ns at 10 MHz, for timings */
    bool           one_record; /* deliver one record of no interest (the launch's first-record wait) */
    uint32_t       run_exit;   /* nonzero: ProcessTrace returns this at once */
    uint32_t       fail_set_groups;
    /* the backend's thread */
    uint64_t       qpc_now;
    uint32_t       interval;
    int            starts, stops;
    bool           armed;
    EtwRecordFn    fn;
    void          *arg;
    /* under g_mu: shared with the consumer thread */
    bool           stop_flag, close_flag, delivered_all;
    uint64_t       delivered;
} Fake;

static Fake    g_f;
static OsMutex g_mu;

static bool flag(const bool *p)
{
    os_mutex_lock(&g_mu);
    bool v = *p;
    os_mutex_unlock(&g_mu);
    return v;
}

static void set_flag(bool *p)
{
    os_mutex_lock(&g_mu);
    *p = true;
    os_mutex_unlock(&g_mu);
}

static uint32_t f_start(void *c, const EtwSessionSpec *spec, uint64_t *session)
{
    (void)c;
    (void)spec;
    g_f.starts++;
    if (g_f.fail_start) return g_f.fail_start;
    *session = 0x55;
    return 0;
}

static uint32_t f_stop(void *c, const char *name, EtwCounters *out)
{
    (void)c;
    (void)name;
    g_f.stops++;
    if (out) memset(out, 0, sizeof *out);
    set_flag(&g_f.stop_flag);
    return 0;
}

static uint32_t f_query(void *c, uint64_t session, EtwCounters *out)
{
    (void)c;
    (void)session;
    memset(out, 0, sizeof *out);
    return 0;
}

static uint32_t f_list(void *c, void (*fn)(void *arg, const char *name), void *arg)
{
    (void)c;
    (void)fn;
    (void)arg;
    return 0;
}

static uint32_t f_set_stacks(void *c, uint64_t s, const EtwStackEvent *ev, uint32_t n)
{
    (void)c; (void)s; (void)ev; (void)n;
    return 0;
}

static uint32_t f_get_groups(void *c, uint64_t s, uint32_t masks[ETW_GROUP_MASKS])
{
    (void)c; (void)s;
    memset(masks, 0, ETW_GROUP_MASKS * sizeof masks[0]);
    masks[0] = ETW_FLAGS_CAPTURE;
    return 0;
}

static uint32_t f_set_groups(void *c, uint64_t s, const uint32_t masks[ETW_GROUP_MASKS])
{
    (void)c; (void)s; (void)masks;
    return g_f.fail_set_groups;
}

static uint32_t f_interval_get(void *c, uint32_t *iv) { (void)c; *iv = g_f.interval; return 0; }
static uint32_t f_interval_set(void *c, uint32_t iv) { (void)c; g_f.interval = iv; return 0; }

static uint32_t f_consumer_open(void *c, const char *name, EtwRecordFn fn, void *arg, uint64_t *consumer)
{
    (void)c;
    (void)name;
    g_f.fn = fn;
    g_f.arg = arg;
    *consumer = 0x77;
    return 0;
}

/* Replays the file (if any), then waits for the stop (returns 0) or the
 * close (ETW_ERR_CANCELLED), as ProcessTrace does. */
static uint32_t f_consumer_run(void *c, uint64_t consumer)
{
    (void)c;
    (void)consumer;
    if (g_f.run_exit) return g_f.run_exit;
    if (g_f.one_record) {
        EtwRecord rec;
        memset(&rec, 0, sizeof rec);
        rec.ts = 1;
        rec.pid = rec.tid = ETW_ID_NONE;
        rec.provider = ETW_PROV_OTHER;
        g_f.fn(g_f.arg, &rec);
    }
    if (g_f.file) {
        size_t off = ETW_RAW_HEADER_SIZE, fsz;
        EtwRecord rec;
        while ((fsz = etw_raw_frame_read(g_f.file + off, g_f.file_len - off, &rec)) != 0) {
            if (flag(&g_f.close_flag)) return ETW_ERR_CANCELLED;
            g_f.fn(g_f.arg, &rec);
            off += fsz;
            os_mutex_lock(&g_mu);
            g_f.delivered++;
            os_mutex_unlock(&g_mu);
        }
    }
    set_flag(&g_f.delivered_all);
    for (;;) {
        if (flag(&g_f.close_flag)) return ETW_ERR_CANCELLED;
        if (flag(&g_f.stop_flag)) return 0;
        os_sleep_ms(1);
    }
}

static void f_consumer_close(void *c, uint64_t consumer)
{
    (void)c;
    (void)consumer;
    set_flag(&g_f.close_flag);
}

static uint64_t f_qpc(void *c) { (void)c; return g_f.real_clock ? os_mono_ns() / 100 : g_f.qpc_now; }
static uint64_t f_qpc_freq(void *c) { (void)c; return g_f.freq; }
static uint64_t f_wall(void *c) { (void)c; return 1700000000000000000ull; }
static uint64_t f_mono(void *c) { (void)c; return os_mono_ns(); }
static uint32_t f_ncpu(void *c) { (void)c; return 4; }
static uint32_t f_self(void *c) { (void)c; return 4242; }
static bool     f_alive(void *c, uint32_t pid) { (void)c; (void)pid; return false; }
static void     f_sleep(void *c, uint32_t ms) { (void)c; os_sleep_ms(ms); }

static uint32_t f_devices(void *c, EtwDeviceMap *out)
{
    (void)c;
    memset(out, 0, sizeof *out);
    out->n = 1;
    memcpy(out->dev[0].nt, VOL, sizeof VOL - 1);
    out->dev[0].nt_len = sizeof VOL - 1;
    memcpy(out->dev[0].dos, "C:", 2);
    out->dev[0].dos_len = 2;
    return 0;
}

static void f_guard(void *c, const EtwGuardState *st) { (void)c; g_f.armed = st != NULL; }

static const EtwSys fake_sys = {
    NULL,
    f_start, f_stop, f_query, f_list, f_set_stacks, f_get_groups, f_set_groups, f_interval_get, f_interval_set,
    f_consumer_open, f_consumer_run, f_consumer_close,
    f_qpc, f_qpc_freq, f_wall, f_mono, f_ncpu, f_self, f_alive, f_sleep, f_devices, f_guard, NULL,
};

static void fake_reset(void)
{
    memset(&g_f, 0, sizeof g_f);
    g_f.interval = OLD_INTERVAL;
    g_f.freq = 10000000;
    g_f.qpc_now = 1000000000;
}

/* ------------------------------------------------------------ the stream */

typedef struct {
    unsigned n, started, exec, states, stopped, samples, waits, messages, lost_stack, exits, lost_helper;
    int32_t  exit_status;
    char     msg[256];
    uint32_t started_pid, started_rate, started_mode, reason, rates[8];
    uint16_t first_type, second_type, last_type;
    char     exec_path[512];
    bool     order_ok;
    uint64_t last_ns;
} Stream;

static uint64_t g_buf[RECORD_SIZE_MAX / 8];

static void take(Stream *s, size_t len)
{
    for (size_t off = 0; off + sizeof(RecordHeader) <= len;) {
        const RecordHeader *h = (const RecordHeader *)(const void *)((const uint8_t *)g_buf + off);
        if (h->size < 16) { CHECK(false); return; }
        uint64_t t;
        memcpy(&t, (const uint8_t *)h + sizeof *h, 8);
        if (t < s->last_ns) s->order_ok = false;
        s->last_ns = t;
        if (s->n == 0) s->first_type = h->type;
        if (s->n == 1) s->second_type = h->type;
        s->last_type = h->type;
        s->n++;
        switch (h->type) {
        case EVENT_CAPTURE_STARTED: {
            const EventCaptureStarted *e = (const void *)h;
            s->started++;
            s->started_pid = e->pid;
            s->started_rate = e->rate_hz;
            s->started_mode = e->mode;
            break;
        }
        case EVENT_PROCESS_EXEC: {
            const EventProcessExec *e = (const void *)h;
            s->exec++;
            size_t n = e->path_len < sizeof s->exec_path - 1 ? e->path_len : sizeof s->exec_path - 1;
            memcpy(s->exec_path, e->path, n);
            s->exec_path[n] = 0;
            break;
        }
        case EVENT_CAPTURE_STATE:
            if (s->states < 8) s->rates[s->states] = ((const EventCaptureState *)(const void *)h)->rate_hz;
            s->states++;
            break;
        case EVENT_CAPTURE_STOPPED:
            s->stopped++;
            s->reason = ((const EventCaptureStopped *)(const void *)h)->reason;
            break;
        case EVENT_SAMPLE:
            if (((const EventSample *)(const void *)h)->kind == SAMPLE_ON_CPU) s->samples++;
            else s->waits++;
            break;
        case EVENT_MESSAGE: {
            const EventMessage *e = (const void *)h;
            s->messages++;
            size_t n = e->text_len < sizeof s->msg - 1 ? e->text_len : sizeof s->msg - 1;
            memcpy(s->msg, e->text, n);
            s->msg[n] = 0;
            break;
        }
        case EVENT_PROCESS_EXITED:
            s->exits++;
            s->exit_status = ((const EventProcessExited *)(const void *)h)->status;
            break;
        case EVENT_LOST:
            if (((const EventLost *)(const void *)h)->flags & LOST_STACK) s->lost_stack++;
            if (((const EventLost *)(const void *)h)->flags & LOST_IN_HELPER) s->lost_helper++;
            break;
        default:
            break;
        }
        off += h->size;
    }
}

static void stream_init(Stream *s)
{
    memset(s, 0, sizeof *s);
    s->order_ok = true;
}

/* Poll until BACKEND_END (or max_ms). */
static BackendStatus poll_to_end(Backend *b, Stream *s, uint32_t max_ms)
{
    uint64_t end = os_mono_ms() + max_ms;
    BackendStatus r = BACKEND_OK;
    while (r == BACKEND_OK && os_mono_ms() < end) {
        size_t len = 0;
        r = b->ops->poll(b, g_buf, sizeof g_buf, &len, 10);
        take(s, len);
    }
    return r;
}

static uint8_t *load_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = n > 0 ? malloc((size_t)n) : NULL;
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    *len = buf ? (size_t)n : 0;
    return buf;
}

/* ------------------------------------------------------------ tests */

#define R1K_PID     3892u
#define R1K_SAMPLES 2683u /* the spike analyser's count (tests/capture/windows/test_decode.c) */

/* build/etw_1k.raw through the whole backend as a launch: stream order, the
 * samples the decoder test gets, the control records, the stop and teardown. */
static void test_replay(void)
{
    size_t len = 0;
    uint8_t *buf = load_file(ETWRAW_DIR "/etw_1k.raw", &len);
    EtwRawHeader h;
    if (!buf || !etw_raw_header_read(buf, len, &h) || h.target_pid != R1K_PID) {
        printf("windows backend test: %s absent (or another recording): replay skipped\n", ETWRAW_DIR "/etw_1k.raw");
        free(buf);
        return;
    }
    uint64_t last_ts = 0;
    {
        size_t off = ETW_RAW_HEADER_SIZE, fsz;
        EtwRecord rec;
        while ((fsz = etw_raw_frame_read(buf + off, len - off, &rec)) != 0) {
            if (rec.ts > last_ts) last_ts = rec.ts;
            off += fsz;
        }
    }
    fake_reset();
    g_f.file = buf;
    g_f.file_len = len;
    g_f.freq = h.qpc_freq;
    g_f.qpc_now = h.start_qpc;
    BackendStatus st;
    Backend *b = win_backend_create(&fake_sys, &st);
    CHECK(b && st == BACKEND_OK);
    if (!b) { free(buf); return; }
    win_backend_set_log(b, NULL);
    CaptureConfig cfg = { 1000, (h.options & ETW_RAW_OPT_CSWITCH_STACKS) ? CAPTURE_WAIT_STACKS : 0u, NULL };
    CHECK(win_backend_start(b, &cfg, R1K_PID, CAPTURE_LAUNCHED, "C:\\x\\spike_target.exe") == BACKEND_OK);
    CHECK(g_f.armed && g_f.interval == 10000);
    CHECK(win_backend_start(b, &cfg, R1K_PID, CAPTURE_LAUNCHED, "x") == BACKEND_ERR_STATE);

    Stream s;
    stream_init(&s);
    int idle = 0;
    for (int i = 0; i < 20000 && idle < 30; i++) {
        size_t n = 0;
        CHECK(b->ops->poll(b, g_buf, sizeof g_buf, &n, 5) == BACKEND_OK);
        take(&s, n);
        idle = flag(&g_f.delivered_all) && n == 0 ? idle + 1 : 0;
    }
    CHECK(flag(&g_f.delivered_all));
    unsigned samples_before = s.samples;

    /* Control calls after the recording's end. */
    g_f.qpc_now = last_ts + h.qpc_freq / 1000;
    CHECK(b->ops->set_rate(b, 10000) == BACKEND_OK && g_f.interval == ETW_INTERVAL_AT_MAX);
    CHECK(b->ops->set_rate(b, 5) == BACKEND_ERR_INVALID);
    CHECK(b->ops->pause(b) == BACKEND_OK);
    CHECK(b->ops->pause(b) == BACKEND_ERR_STATE);
    CHECK(b->ops->resume(b) == BACKEND_OK);
    CHECK(b->ops->stop(b) == BACKEND_OK);
    CHECK(b->ops->stop(b) == BACKEND_OK);
    CHECK(poll_to_end(b, &s, 10000) == BACKEND_END);
    CHECK(b->ops->pause(b) == BACKEND_ERR_STATE);

    EtwDecodeStats ds;
    win_backend_stats(b, &ds);
    printf("windows backend replay: %u records out, samples %u (%u before the stop; analyser %u), waits %u, "
           "lost-stack records %u, states %u, rates %u/%u/%u, stop reason %u; decoder records %llu, bad layout %llu\n",
           s.n, s.samples, samples_before, R1K_SAMPLES, s.waits, s.lost_stack, s.states, s.rates[0], s.rates[1],
           s.rates[2], s.reason, (unsigned long long)ds.records, (unsigned long long)ds.bad_layout);
    CHECK(s.first_type == EVENT_CAPTURE_STARTED && s.second_type == EVENT_PROCESS_EXEC);
    CHECK(s.started == 1 && s.started_pid == R1K_PID && s.started_rate == 1000 && s.started_mode == CAPTURE_LAUNCHED);
    CHECK(s.exec == 1 && !strcmp(s.exec_path, "C:\\x\\spike_target.exe"));
    CHECK(s.order_ok);
    CHECK(s.samples * 100 >= R1K_SAMPLES * 98 && s.samples * 100 <= R1K_SAMPLES * 102);
    CHECK(s.states == 3 && s.rates[0] == ETW_RATE_MAX_HZ && s.rates[1] == ETW_RATE_MAX_HZ &&
          s.rates[2] == ETW_RATE_MAX_HZ);
    CHECK(s.stopped == 1 && s.reason == STOP_REQUESTED && s.last_type == EVENT_CAPTURE_STOPPED);
    CHECK(ds.bad_layout == 0 && ds.steps_back == 0);
    CHECK(g_f.stops == 1 && !g_f.armed && g_f.interval == OLD_INTERVAL);
    b->ops->destroy(b);
    free(buf);
}

static bool ends_with_ci(const char *s, const char *tail)
{
    size_t n = strlen(s), k = strlen(tail);
    if (n < k) return false;
    for (size_t i = 0; i < k; i++) {
        char a = s[n - k + i], c = tail[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (a != c) return false;
    }
    return true;
}

static void cmd_path(char *buf, size_t cap)
{
    char root[260];
    if (os_getenv("SystemRoot", root, sizeof root) != OS_OK) snprintf(root, sizeof root, "C:\\Windows");
    snprintf(buf, cap, "%s\\System32\\cmd.exe", root);
}

/* A real launch over the fake session: held, STARTED at 8192 Hz for a 10 kHz
 * request, released; the decoder never sees its Process/End (nothing is
 * replayed), so the exit watch ends the capture after WIN_EXIT_GRACE_NS. */
static void test_launch(const OsUser *gui, bool elevated)
{
    char cmd[300], dir[300];
    cmd_path(cmd, sizeof cmd);
    snprintf(dir, sizeof dir, "%.*s", (int)(strlen(cmd) - strlen("\\cmd.exe")), cmd);
    const char *argv[] = { "cmd.exe", "/d", "/c", "exit 3", NULL };
    LaunchSpec spec = { cmd, argv, NULL, dir, gui };
    fake_reset();
    BackendStatus st;
    Backend *b = win_backend_create(&fake_sys, &st);
    CHECK(b != NULL);
    if (!b) return;
    win_backend_set_log(b, NULL);
    g_f.real_clock = true;
    g_f.one_record = true;
    CaptureConfig cfg = { 10000, 0, gui };
    uint32_t pid = 0;
    st = b->ops->launch(b, &cfg, &spec, &pid);
    if (elevated) {
        /* This elevated process as the parent: the child would be elevated. */
        CHECK(st == BACKEND_ERR_PERMISSION && pid == 0);
        char line[256];
        backend_native_start_error(b, line, sizeof line);
        CHECK(strstr(line, "runs elevated") != NULL);
        CHECK(!g_f.armed && g_f.interval == OLD_INTERVAL); /* the session went first and was undone */
        b->ops->destroy(b);
        return;
    }
    CHECK(st == BACKEND_OK && pid != 0);
    if (st != BACKEND_OK) {
        char line[256];
        backend_native_start_error(b, line, sizeof line);
        fprintf(stderr, "windows backend launch: %s\n", line);
        b->ops->destroy(b);
        return;
    }
    CHECK(g_f.interval == ETW_INTERVAL_AT_MAX);
    OsProc owned, none;
    CHECK(backend_native_target_proc(b, pid, &owned));
    CHECK(!backend_native_target_proc(b, pid + 4, &none) && none.h == 0);
    uint64_t create_ns = 0, to_resume_ns = 0;
    win_backend_launch_times(b, &create_ns, &to_resume_ns);
    printf("windows backend launch: CreateProcessW %.2f ms, its return to ResumeThread %.2f ms\n",
           (double)create_ns / 1e6, (double)to_resume_ns / 1e6);
    CHECK(create_ns > 0 && to_resume_ns > 0);
    uint32_t pid2 = 1;
    CHECK(b->ops->launch(b, &cfg, &spec, &pid2) == BACKEND_ERR_STATE && pid2 == 0);

    Stream s;
    stream_init(&s);
    uint64_t t0 = os_mono_ms();
    CHECK(poll_to_end(b, &s, 15000) == BACKEND_END);
    uint64_t took = os_mono_ms() - t0;
    CHECK(took >= WIN_EXIT_GRACE_NS / 1000000ull);
    CHECK(s.first_type == EVENT_CAPTURE_STARTED && s.second_type == EVENT_PROCESS_EXEC);
    CHECK(s.started_pid == pid && s.started_rate == ETW_RATE_MAX_HZ && s.started_mode == CAPTURE_LAUNCHED);
    CHECK(ends_with_ci(s.exec_path, "\\cmd.exe"));
    CHECK(s.stopped == 1 && s.reason == STOP_TARGET_EXITED && s.order_ok);
    CHECK(s.exits == 1 && s.exit_status == 3 && s.lost_helper == 0); /* from the handle: no Process/End came */
    CHECK(!g_f.armed && g_f.interval == OLD_INTERVAL && g_f.stops == 1);
    b->ops->destroy(b);

    /* The helper's handle outlives the backend and sees the exit. */
    int code = -1;
    CHECK(os_proc_wait(&owned, 10000, &code) == OS_PROC_EXITED && code == 3);
}

/* Refusals: arguments, no connection user, no logger slot (the session goes
 * first, so nothing was created), and the start error line. */
static void test_refusals(const OsUser *gui)
{
    char cmd[300];
    cmd_path(cmd, sizeof cmd);
    const char *argv[] = { "cmd.exe", "/d", "/c", "exit 0", NULL };
    LaunchSpec spec = { cmd, argv, NULL, NULL, gui };
    fake_reset();
    BackendStatus st;
    Backend *b = win_backend_create(&fake_sys, &st);
    CHECK(b != NULL);
    if (!b) return;
    win_backend_set_log(b, NULL);
    uint32_t pid = 77;
    CaptureConfig bad_rate = { 5, 0, gui }, bad_flags = { 1000, 0x80, gui }, no_user = { 1000, 0, NULL };
    CHECK(b->ops->launch(b, &bad_rate, &spec, &pid) == BACKEND_ERR_INVALID && pid == 0);
    CHECK(b->ops->launch(b, &bad_flags, &spec, &pid) == BACKEND_ERR_INVALID);
    CHECK(b->ops->launch(b, &no_user, &spec, &pid) == BACKEND_ERR_PERMISSION);
    CHECK(b->ops->attach(b, &no_user, 4242) == BACKEND_ERR_PERMISSION);
    CHECK(b->ops->pause(b) == BACKEND_ERR_STATE && b->ops->resume(b) == BACKEND_ERR_STATE);
    CHECK(b->ops->set_rate(b, 1000) == BACKEND_ERR_STATE);
    CHECK(g_f.starts == 0);

    g_f.fail_start = ETW_ERR_NO_SYSTEM_RESOURCES;
    CaptureConfig cfg = { 1000, CAPTURE_WAIT_STACKS, gui };
    CHECK(b->ops->launch(b, &cfg, &spec, &pid) == BACKEND_ERR_IN_USE && pid == 0);
    char line[256];
    backend_native_start_error(b, line, sizeof line);
    CHECK(strstr(line, "StartTraceW") != NULL);
    CHECK(!g_f.armed && g_f.interval == OLD_INTERVAL);
    CHECK(!backend_native_target_proc(b, 0, &(OsProc){ 0, 0 }));
    g_f.fail_start = 0;

    /* ProcessTrace ends during the first-record wait: nothing is created. */
    g_f.run_exit = 6; /* ERROR_INVALID_HANDLE */
    int starts = g_f.starts;
    CHECK(b->ops->launch(b, &cfg, &spec, &pid) == BACKEND_ERR_SYSTEM && pid == 0);
    backend_native_start_error(b, line, sizeof line);
    CHECK(g_f.starts == starts + 1 && strstr(line, "ProcessTrace") != NULL && strstr(line, "error 6") != NULL);
    CHECK(!g_f.armed && g_f.interval == OLD_INTERVAL);
    g_f.run_exit = 0;

    /* Nothing started: stop ends it with nothing to send. */
    CHECK(b->ops->stop(b) == BACKEND_OK);
    size_t len = 7;
    CHECK(b->ops->poll(b, g_buf, sizeof g_buf, &len, 0) == BACKEND_END && len == 0);
    CHECK(b->ops->poll(b, g_buf, 16, &len, 0) == BACKEND_ERR_INVALID);
    b->ops->destroy(b);
}

/* Attach to this process: opened and re-checked as the user, STARTED and its
 * exec (this program's path) first, an attach mode; stop ends it. */
static void test_attach(const OsUser *gui)
{
    fake_reset();
    BackendStatus st;
    Backend *b = win_backend_create(&fake_sys, &st);
    CHECK(b != NULL);
    if (!b) return;
    win_backend_set_log(b, NULL);
    CaptureConfig cfg = { 1000, CAPTURE_FOLLOW_CHILDREN, gui };
    CHECK(b->ops->attach(b, &cfg, 0) == BACKEND_ERR_INVALID);
    CHECK(b->ops->attach(b, &cfg, 0xFFFFFFF0u) == BACKEND_ERR_NO_PROCESS);
    CHECK(b->ops->attach(b, &cfg, 4) == BACKEND_ERR_PERMISSION); /* System */
    CHECK(g_f.starts == 0);
    uint32_t self = os_user_pid(gui);
    CHECK(b->ops->attach(b, &cfg, self) == BACKEND_OK);
    OsProc none;
    CHECK(!backend_native_target_proc(b, self, &none)); /* attached: not the helper's to end */
    CHECK(b->ops->pause(b) == BACKEND_OK);
    g_f.fail_set_groups = 5;
    CHECK(b->ops->resume(b) == BACKEND_OK); /* refused by the session: a warning, still running */
    g_f.fail_set_groups = 0;
    CHECK(b->ops->stop(b) == BACKEND_OK);
    Stream s;
    stream_init(&s);
    CHECK(poll_to_end(b, &s, 10000) == BACKEND_END);
    char own[1024];
    CHECK(os_proc_self_path(own, sizeof own) == OS_OK);
    CHECK(s.first_type == EVENT_CAPTURE_STARTED && s.second_type == EVENT_PROCESS_EXEC);
    CHECK(s.started_pid == self && s.started_mode == CAPTURE_ATTACHED && s.started_rate == 1000);
    CHECK(!strcmp(s.exec_path, own));
    CHECK(s.states == 2 && s.stopped == 1 && s.reason == STOP_REQUESTED && s.order_ok);
    CHECK(strstr(s.msg, "PROFILE on") != NULL && strstr(s.msg, "error 5") != NULL);
    CHECK(!g_f.armed && g_f.interval == OLD_INTERVAL);
    b->ops->destroy(b);
}

int test_windows_backend(void)
{
    failures = 0;
    if (!os_mutex_init(&g_mu)) return 1;
    OsUser gui;
    /* The GUI's place: this process, opened as the transport opens a client. */
    const EtwSys *real = etw_sys_win32();
    CHECK(os_user_from_client_pid(&gui, real->self_pid(real->ctx)) == OS_OK);
    test_replay();
    test_refusals(&gui);
    test_attach(&gui);
    test_launch(&gui, os_user_integrity(&gui) >= 0x3000u);
    os_user_release(&gui);
    os_mutex_destroy(&g_mu);
    return failures;
}
