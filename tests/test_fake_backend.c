/* The synthetic backend: runs it on its simulated clock and checks the stream
 * (counts, order by time, the 3:1 ratio, the events.h rules, per-CPU and wait
 * consistency, pause, stop and rate changes in mid-stream). */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "capture/backend.h"
#include "capture/fake/fake_backend.h"
#include "capture/fake/fake_modules.h"

/* The fake backend only checks that LaunchSpec.user is set. */
static const OsUser zero_user;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)
#define SCHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); (*fl)++; } } while (0)

#define MS(n) ((uint64_t)(n) * 1000000ull)
#define STREAM_CAP (1u << 20)

typedef struct {
    unsigned char *data;
    size_t         len;
    int            polls, empty_polls;
} Stream;

static unsigned char *g_pollbuf;

static void stream_init(Stream *s)
{
    memset(s, 0, sizeof *s);
    s->data = malloc(STREAM_CAP);
}

/* One poll, appended to s; returns the poll status. The output is bounded. */
static BackendStatus poll_once(Backend *b, Stream *s, uint32_t timeout_ms, size_t *n_out)
{
    size_t n = 0;
    BackendStatus st = b->ops->poll(b, g_pollbuf, RECORD_SIZE_MAX, &n, timeout_ms);
    if (st == BACKEND_OK) {
        s->polls++;
        if (n == 0) s->empty_polls++;
        if (s->len + n > STREAM_CAP) { fprintf(stderr, "stream too big\n"); abort(); }
        memcpy(s->data + s->len, g_pollbuf, n);
        s->len += n;
    }
    if (n_out) *n_out = n;
    return st;
}

static BackendStatus drain(Backend *b, Stream *s, uint32_t timeout_ms)
{
    for (int i = 0; i < 5000; i++) {
        BackendStatus st = poll_once(b, s, timeout_ms, NULL);
        if (st != BACKEND_OK) return st;
    }
    return BACKEND_OK;
}

/* ---------------------------------------------------------- scanning */

static const uint64_t k_tids[] = { 1001, 1002, 1003, 2001, 2002, 2003, 9999 };
#define NTID 7
static int tidx(uint64_t tid)
{
    for (int i = 0; i < NTID; i++) if (k_tids[i] == tid) return i;
    return -1;
}

#define CB_MAX 1024
typedef struct {
    int total, types[0x50];
    int on_cpu, waits, wait_unknown, sin_n, sqrt_n, waiter_cpu, child_cpu;
    int preempted, interrupt_wakeups, mod_loaded, mod_unloaded, mod_at_start, cache_events;
    uint16_t first_type, last_type;
    uint64_t last_time, last_state_time;
    uint64_t cbt[CB_MAX];  /* times of the callback thread's on-CPU samples */
    int ncb;
} Stats;

static size_t used_size(const RecordHeader *h)
{
    switch (h->type) {
    case EVENT_SAMPLE:         return sizeof(EventSample) + 8u * ((const EventSample *)h)->frame_count;
    case EVENT_CONTEXT_SWITCH: return sizeof(EventContextSwitch);
    case EVENT_WAKEUP:         return sizeof(EventWakeup);
    case EVENT_PROCESS_CREATED: return sizeof(EventProcessCreated);
    case EVENT_PROCESS_EXEC:   return sizeof(EventProcessExec) + ((const EventProcessExec *)h)->path_len;
    case EVENT_PROCESS_EXITED: return sizeof(EventProcessExited);
    case EVENT_THREAD_CREATED: case EVENT_THREAD_EXITED: return sizeof(EventThreadCreated);
    case EVENT_THREAD_NAMED:   return sizeof(EventThreadNamed) + ((const EventThreadNamed *)h)->name_len;
    case EVENT_MODULE_LOADED: case EVENT_MODULE_UNLOADED:
        return sizeof(EventModule) + ((const EventModule *)h)->path_len;
    case EVENT_LOST:           return sizeof(EventLost);
    case EVENT_CAPTURE_STARTED: return sizeof(EventCaptureStarted);
    case EVENT_CAPTURE_STATE:  return sizeof(EventCaptureState);
    case EVENT_CAPTURE_STOPPED: return sizeof(EventCaptureStopped);
    default:                   return 0;
    }
}

static bool resolves(uint32_t pid, uint64_t addr)
{
    static const FakeModuleId t[] = { FAKE_MOD_TARGET, FAKE_MOD_SYSTEM, FAKE_MOD_PTHREAD, FAKE_MOD_LIBM };
    static const FakeModuleId c[] = { FAKE_MOD_CHILD, FAKE_MOD_SYSTEM, FAKE_MOD_PTHREAD, FAKE_MOD_LIBM };
    const FakeModuleId *m = pid == FAKE_PID_CHILD ? c : t;
    for (int i = 0; i < 4; i++)
        if (fake_func_find(m[i], addr) != FAKE_FUNC_COUNT) return true;
    return false;
}

static FakeFuncId func_of(uint32_t pid, uint64_t addr)
{
    static const FakeModuleId t[] = { FAKE_MOD_TARGET, FAKE_MOD_SYSTEM, FAKE_MOD_PTHREAD, FAKE_MOD_LIBM };
    static const FakeModuleId c[] = { FAKE_MOD_CHILD, FAKE_MOD_SYSTEM, FAKE_MOD_PTHREAD, FAKE_MOD_LIBM };
    const FakeModuleId *m = pid == FAKE_PID_CHILD ? c : t;
    for (int i = 0; i < 4; i++) {
        FakeFuncId f = fake_func_find(m[i], addr);
        if (f != FAKE_FUNC_COUNT) return f;
    }
    return FAKE_FUNC_COUNT;
}

/* Expected module load order per process and phase. */
static const FakeModuleId k_order_target[] = { FAKE_MOD_TARGET, FAKE_MOD_CACHE, FAKE_MOD_SYSTEM,
    FAKE_MOD_PTHREAD, FAKE_MOD_LIBM, FAKE_MOD_PLUGIN };
static const FakeModuleId k_order_pre[] = { FAKE_MOD_TARGET, FAKE_MOD_CACHE, FAKE_MOD_SYSTEM,
    FAKE_MOD_PTHREAD, FAKE_MOD_LIBM };
static const FakeModuleId k_order_post[] = { FAKE_MOD_CHILD, FAKE_MOD_CACHE, FAKE_MOD_SYSTEM,
    FAKE_MOD_PTHREAD, FAKE_MOD_LIBM };

/* grid_hz: when nonzero, on-CPU samples must lie on T0 + 0.5/hz + k/hz. */
static Stats scan(const Stream *s, uint32_t grid_hz, int *fl)
{
    Stats st;
    memset(&st, 0, sizeof st);
    uint64_t cpu_tid[8] = {0}, off_time[NTID] = {0}, in_time[NTID] = {0};
    bool woken[NTID] = {0}, alive[NTID] = {0};
    int nwaits[NTID] = {0};
    int mod_pid100 = 0, mod_pre = 0, mod_post = 0;
    bool exec101 = false;
    bool gap = false; /* a pause dropped events: the consumer-side wait check no longer holds */
    size_t off = 0;

    while (off + sizeof(RecordHeader) <= s->len) {
        const RecordHeader *h = (const RecordHeader *)(s->data + off);
        SCHECK(h->size >= sizeof *h && h->size % 8 == 0 && off + h->size <= s->len && h->reserved == 0);
        if (h->size < sizeof *h || off + h->size > s->len) break;
        size_t used = used_size(h);
        SCHECK(used != 0 && h->size == RECORD_PAD(used));
        for (size_t i = used; i < h->size; i++) SCHECK(s->data[off + i] == 0);
        uint64_t t;
        memcpy(&t, s->data + off + sizeof *h, sizeof t);
        SCHECK(t >= st.last_time);
        st.last_time = t;
        if (st.total == 0) st.first_type = h->type;
        st.last_type = h->type;
        st.total++;
        if (h->type < 0x50) st.types[h->type]++;

        switch (h->type) {
        case EVENT_SAMPLE: {
            const EventSample *e = (const EventSample *)h;
            int ti = tidx(e->tid);
            SCHECK(ti >= 0 && e->frame_count > 0 && e->frame_count <= STACK_FRAMES_MAX);
            SCHECK(e->cpu < 8 && cpu_tid[e->cpu] == e->tid); /* on CPU at that time */
            for (uint32_t i = 0; i < e->frame_count; i++) SCHECK(resolves(e->pid, e->frames[i]));
            SCHECK(resolves(e->pid, e->lr));
            if (e->kind == SAMPLE_WAIT) {
                st.waits++;
                SCHECK(in_time[ti] == t); /* the time it came back on CPU */
                if (e->flags & SAMPLE_WAIT_UNKNOWN) {
                    st.wait_unknown++;
                    SCHECK(e->wait_ns == 0 && nwaits[ti] == 0); /* the thread's first wait */
                } else {
                    if (!gap) SCHECK(woken[ti] && e->wait_ns == t - off_time[ti] && e->wait_ns > 0);
                }
                nwaits[ti]++;
            } else {
                SCHECK(e->kind == SAMPLE_ON_CPU && e->wait_ns == 0 && e->flags == 0);
                st.on_cpu++;
                if (grid_hz) {
                    uint64_t iv = 1000000000ull / grid_hz;
                    SCHECK(t >= FAKE_T0_NS && (t - FAKE_T0_NS - iv / 2) % iv == 0);
                }
                FakeFuncId leaf = func_of(e->pid, e->frames[0]);
                if (e->tid == FAKE_TID_CALLBACK) {
                    if (st.ncb < CB_MAX) st.cbt[st.ncb++] = t;
                    if (leaf == FAKE_FUNC_BURN_SIN) {
                        st.sin_n++;
                        SCHECK(e->lr == e->frames[1] && e->frame_count == 4);
                        SCHECK(func_of(e->pid, e->lr) == FAKE_FUNC_CALLBACK_THREAD);
                    } else if (leaf == FAKE_FUNC_BURN_SQRT) {
                        st.sqrt_n++;
                        SCHECK(func_of(e->pid, e->lr) == FAKE_FUNC_CALLBACK_THREAD);
                        SCHECK(func_of(e->pid, e->frames[1]) == FAKE_FUNC_PTHREAD_START &&
                               e->frame_count == 3);
                    } else {
                        SCHECK(0);
                    }
                } else if (e->tid == FAKE_TID_WAITER) {
                    st.waiter_cpu++;
                } else if (e->tid == FAKE_TID_CHILD) {
                    st.child_cpu++;
                    SCHECK(e->pid == FAKE_PID_CHILD);
                } else {
                    SCHECK(0);
                }
            }
            break;
        }
        case EVENT_CONTEXT_SWITCH: {
            const EventContextSwitch *e = (const EventContextSwitch *)h;
            SCHECK(e->cpu < 8 && cpu_tid[e->cpu] == e->out_tid); /* per-CPU consistency */
            cpu_tid[e->cpu] = e->in_tid;
            int o = tidx(e->out_tid), n = tidx(e->in_tid);
            if (e->reason == SWITCH_PREEMPTED) st.preempted++;
            if (o >= 0 && e->reason == SWITCH_VOLUNTARY) { off_time[o] = t; woken[o] = false; }
            if (n >= 0) in_time[n] = t;
            break;
        }
        case EVENT_WAKEUP: {
            const EventWakeup *e = (const EventWakeup *)h;
            int w = tidx(e->woken_tid);
            SCHECK(w >= 0 && e->woken_pid == FAKE_PID_TARGET);
            if (w >= 0) woken[w] = true;
            if (e->woken_tid == FAKE_TID_WAITER) {
                SCHECK(e->waker_tid == FAKE_TID_CALLBACK && e->waker_pid == FAKE_PID_TARGET && e->flags == 0);
            } else {
                SCHECK(e->woken_tid == FAKE_TID_CALLBACK && (e->flags & WAKEUP_IN_INTERRUPT));
                SCHECK(e->waker_tid == FAKE_TID_OTHER && e->waker_pid == FAKE_PID_OTHER);
                SCHECK(e->cpu < 8 && cpu_tid[e->cpu] == e->waker_tid); /* the interrupted thread */
                st.interrupt_wakeups++;
            }
            break;
        }
        case EVENT_THREAD_CREATED: case EVENT_THREAD_EXITED: {
            const EventThreadCreated *e = (const EventThreadCreated *)h;
            int ti = tidx(e->tid);
            SCHECK(ti >= 0);
            if (ti >= 0) {
                if (h->type == EVENT_THREAD_CREATED) {
                    SCHECK(!alive[ti]);
                    alive[ti] = true;
                    if (e->tid == FAKE_TID_CHILD) SCHECK(exec101); /* new tid after the exec */
                } else {
                    SCHECK(alive[ti]);
                    alive[ti] = false;
                }
            }
            break;
        }
        case EVENT_PROCESS_EXEC: {
            const EventProcessExec *e = (const EventProcessExec *)h;
            if (e->pid == FAKE_PID_CHILD) {
                exec101 = true;
                /* every old thread, the calling one too, exited first */
                SCHECK(!alive[tidx(FAKE_TID_CHILD0)] && !alive[tidx(FAKE_TID_CHILD2)]);
                SCHECK(st.types[EVENT_THREAD_EXITED] >= 2);
            }
            break;
        }
        case EVENT_MODULE_LOADED: {
            const EventModule *e = (const EventModule *)h;
            FakeModuleId m = fake_module_by_path(e->path, e->path_len);
            SCHECK(m != FAKE_MOD_COUNT && fake_module_by_id(e->id_kind, e->id_len, e->id) == m && e->id_kind == MODULE_ID_MACHO_UUID && e->id_len == 16);
            SCHECK(e->base == fake_modules[m].base && e->size == fake_modules[m].size);
            SCHECK(e->id_kind == MODULE_ID_MACHO_UUID);
            SCHECK(((e->flags & MODULE_SHARED_CACHE) != 0) == (m == FAKE_MOD_CACHE));
            if (m == FAKE_MOD_CACHE) st.cache_events++;
            if (m == FAKE_MOD_SYSTEM || m == FAKE_MOD_PTHREAD || m == FAKE_MOD_LIBM) /* inside the cache */
                SCHECK(e->base >= fake_modules[FAKE_MOD_CACHE].base &&
                       e->base + e->size <= fake_modules[FAKE_MOD_CACHE].base + fake_modules[FAKE_MOD_CACHE].size);
            st.mod_loaded++;
            if (e->flags & MODULE_AT_START) st.mod_at_start++;
            if (e->pid == FAKE_PID_TARGET) {
                SCHECK(mod_pid100 < 6 && k_order_target[mod_pid100] == m);
                mod_pid100++;
            } else {
                SCHECK(e->pid == FAKE_PID_CHILD);
                if (!exec101) { SCHECK(mod_pre < 5 && k_order_pre[mod_pre] == m); mod_pre++; }
                else { SCHECK(mod_post < 5 && k_order_post[mod_post] == m); mod_post++; }
            }
            break;
        }
        case EVENT_MODULE_UNLOADED:
            st.mod_unloaded++;
            SCHECK(((const EventModule *)h)->pid == FAKE_PID_TARGET); /* no unloads at the child's exec */
            break;
        case EVENT_CAPTURE_STATE:
            if (((const EventCaptureState *)h)->state == CAPTURE_PAUSED) gap = true;
            SCHECK(t >= st.last_state_time);
            st.last_state_time = t;
            break;
        default:
            break;
        }
        off += h->size;
    }
    SCHECK(off == s->len);
    return st;
}

static CaptureConfig full_cfg(void)
{
    CaptureConfig c = { 1000, CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN, NULL };
    return c;
}

static Backend *make(int *failures_p)
{
    BackendStatus st = BACKEND_ERR_SYSTEM;
    Backend *b = backend_create_fake(&st);
    if (!b || st != BACKEND_OK) (*failures_p)++;
    return b;
}

static LaunchSpec spec(void)
{
    static const char *argv[] = { "/fake/bin/target", NULL };
    static const char *envp[] = { NULL };
    LaunchSpec s = { "/fake/bin/target", argv, envp, "/", &zero_user };
    return s;
}

static Backend *launched(int *failures_p, const CaptureConfig *cfg)
{
    uint32_t pid = 0;
    LaunchSpec ls = spec();
    Backend *b = make(failures_p);
    if (!b || b->ops->launch(b, cfg, &ls, &pid) != BACKEND_OK || pid != FAKE_PID_TARGET) (*failures_p)++;
    return b;
}

/* Times of records of one type in a stream, in a window (lo, hi]. */
static int count_in(const Stream *s, uint16_t type, uint64_t lo, uint64_t hi)
{
    int n = 0;
    for (size_t off = 0; off < s->len;) {
        const RecordHeader *h = (const RecordHeader *)(s->data + off);
        uint64_t t;
        memcpy(&t, s->data + off + sizeof *h, sizeof t);
        if (h->type == type && t > lo && t <= hi) n++;
        off += h->size;
    }
    return n;
}

int test_fake_backend(void)
{
    int failures = 0;
    g_pollbuf = malloc(RECORD_SIZE_MAX);

    /* Full launch run, default step. */
    {
        CaptureConfig cfg = full_cfg();
        Backend *b = launched(&failures, &cfg);
        uint32_t pid = 0;
        LaunchSpec ls = spec();
        CHECK(b->ops->launch(b, &cfg, &ls, &pid) == BACKEND_ERR_STATE);
        Stream s;
        stream_init(&s);
        CHECK(drain(b, &s, 0) == BACKEND_END);
        Stats x = scan(&s, 1000, &failures);
        CHECK(x.first_type == EVENT_CAPTURE_STARTED && x.last_type == EVENT_CAPTURE_STOPPED);
        CHECK(x.types[EVENT_CAPTURE_STARTED] == 1 && x.types[EVENT_CAPTURE_STOPPED] == 1);
        CHECK(x.last_time == FAKE_T0_NS + FAKE_DURATION_NS);
        CHECK(x.on_cpu == (int)(FAKE_N_CALLBACK_SAMPLES + FAKE_N_WAITER_SAMPLES + FAKE_N_CHILD_SAMPLES));
        CHECK(x.sin_n + x.sqrt_n == (int)FAKE_N_CALLBACK_SAMPLES);
        CHECK(x.sin_n == 3 * x.sqrt_n && x.sqrt_n == 36);
        CHECK(x.waiter_cpu == (int)FAKE_N_WAITER_SAMPLES && x.child_cpu == (int)FAKE_N_CHILD_SAMPLES);
        CHECK(x.waits == (int)FAKE_N_WAIT_SAMPLES && x.wait_unknown == 1);
        CHECK(x.types[EVENT_CONTEXT_SWITCH] == (int)FAKE_N_SWITCHES);
        CHECK(x.preempted == (int)FAKE_N_PREEMPTIONS);
        CHECK(x.types[EVENT_WAKEUP] == (int)FAKE_N_WAKEUPS && x.interrupt_wakeups == 35);
        CHECK(x.types[EVENT_PROCESS_CREATED] == 1 && x.types[EVENT_PROCESS_EXEC] == 2);
        CHECK(x.types[EVENT_PROCESS_EXITED] == 2);
        CHECK(x.types[EVENT_THREAD_CREATED] == 6 && x.types[EVENT_THREAD_NAMED] == 4);
        CHECK(x.types[EVENT_THREAD_EXITED] == 6);
        CHECK(x.mod_loaded == 16 && x.mod_unloaded == 1 && x.mod_at_start == 0);
        CHECK(x.cache_events == 3); /* once per process phase: target, child before and after exec */
        CHECK(x.types[EVENT_LOST] == 1 && x.types[EVENT_CAPTURE_STATE] == 0);
        CHECK(x.total == (int)FAKE_N_RECORDS && s.len == FAKE_N_BYTES);
        CHECK(poll_once(b, &s, 0, NULL) == BACKEND_END);
        free(s.data);
        b->ops->destroy(b);
    }

    /* Same input, same bytes. */
    {
        CaptureConfig cfg = full_cfg();
        Backend *b1 = launched(&failures, &cfg), *b2 = launched(&failures, &cfg);
        Stream a, c;
        stream_init(&a); stream_init(&c);
        drain(b1, &a, 0);
        drain(b2, &c, 0);
        CHECK(a.len == c.len && memcmp(a.data, c.data, a.len) == 0);
        free(a.data); free(c.data);
        b1->ops->destroy(b1);
        b2->ops->destroy(b2);
    }

    /* 10 kHz, the largest legal rate, in 100 ms steps: bounded, ordered. */
    {
        CaptureConfig cfg = { 10000, CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN, NULL };
        Backend *b = launched(&failures, &cfg);
        Stream s;
        stream_init(&s);
        CHECK(drain(b, &s, 100) == BACKEND_END);
        Stats x = scan(&s, 10000, &failures);
        CHECK(x.total == (int)FAKE_N_RECORDS_10K && s.len == FAKE_N_BYTES_10K);
        free(s.data);
        b->ops->destroy(b);
    }

    /* Attach, no flags: no child, no wait samples, modules at start. */
    {
        Backend *b = make(&failures);
        CaptureConfig cfg = { 1000, 0, NULL };
        CHECK(b->ops->attach(b, &cfg, 12345) == BACKEND_ERR_NO_PROCESS);
        CHECK(b->ops->attach(b, &cfg, FAKE_PID_TARGET) == BACKEND_OK);
        Stream s;
        stream_init(&s);
        drain(b, &s, 0);
        Stats x = scan(&s, 1000, &failures);
        CHECK(x.waits == 0 && x.child_cpu == 0 && x.types[EVENT_PROCESS_EXEC] == 1);
        CHECK(x.mod_loaded == 6 && x.mod_at_start == 5 && x.cache_events == 1);
        CHECK(x.sin_n == 108 && x.sqrt_n == 36);
        free(s.data);
        b->ops->destroy(b);
    }

    /* Argument checks; a failed call leaves the instance usable. */
    {
        Backend *b = make(&failures);
        uint32_t pid = 0;
        LaunchSpec ls = spec();
        CaptureConfig bad = { 5, 0, NULL }, badflag = { 1000, 0x80, NULL }, ok = full_cfg();
        CHECK(b->ops->launch(b, &bad, &ls, &pid) == BACKEND_ERR_INVALID);
        CHECK(b->ops->launch(b, &badflag, &ls, &pid) == BACKEND_ERR_INVALID);
        CHECK(b->ops->pause(b) == BACKEND_ERR_STATE);
        CHECK(b->ops->poll(b, g_pollbuf, RECORD_SIZE_MAX, &(size_t){0}, 0) == BACKEND_ERR_STATE);
        CHECK(b->ops->poll(b, g_pollbuf, 100, &(size_t){0}, 0) == BACKEND_ERR_INVALID);
        CHECK(b->ops->launch(b, &ok, &ls, &pid) == BACKEND_OK);
        b->ops->destroy(b);
    }

    /* Pause and resume in the middle: data on both sides, a visible gap. */
    {
        CaptureConfig cfg = full_cfg();
        Backend *b = launched(&failures, &cfg);
        Stream s;
        size_t n;
        stream_init(&s);
        for (int i = 0; i < 14; i++) CHECK(poll_once(b, &s, 0, NULL) == BACKEND_OK); /* to 140 ms */
        CHECK(b->ops->pause(b) == BACKEND_OK);
        CHECK(b->ops->pause(b) == BACKEND_ERR_STATE);
        CHECK(poll_once(b, &s, 0, &n) == BACKEND_OK && n > 0); /* 150 ms: the unload still arrives */
        CHECK(poll_once(b, &s, 0, &n) == BACKEND_OK && n == 0); /* 160 ms: paused, nothing due */
        CHECK(b->ops->resume(b) == BACKEND_OK);
        CHECK(b->ops->resume(b) == BACKEND_ERR_STATE);
        CHECK(drain(b, &s, 0) == BACKEND_END);
        Stats x = scan(&s, 0, &failures);
        uint64_t p = FAKE_T0_NS + MS(140), r = FAKE_T0_NS + MS(160);
        CHECK(x.types[EVENT_CAPTURE_STATE] == 2 && x.mod_unloaded == 1);
        CHECK(count_in(&s, EVENT_SAMPLE, 0, p) > 100 && count_in(&s, EVENT_SAMPLE, r, UINT64_MAX) > 0);
        CHECK(count_in(&s, EVENT_SAMPLE, p, r) == 0 && count_in(&s, EVENT_CONTEXT_SWITCH, p, r) == 0);
        CHECK(count_in(&s, EVENT_WAKEUP, p, r) == 0);
        CHECK(count_in(&s, EVENT_MODULE_UNLOADED, p, r) == 1); /* lifecycle goes on while paused */
        CHECK(x.on_cpu < (int)(FAKE_N_CALLBACK_SAMPLES + FAKE_N_WAITER_SAMPLES + FAKE_N_CHILD_SAMPLES));
        /* the state events carry the clock at the calls */
        for (size_t off = 0; off < s.len;) {
            const RecordHeader *h = (const RecordHeader *)(s.data + off);
            if (h->type == EVENT_CAPTURE_STATE) {
                const EventCaptureState *e = (const EventCaptureState *)h;
                if (e->state == CAPTURE_PAUSED) CHECK(e->time_ns == p);
                else CHECK(e->state == CAPTURE_RUNNING && e->time_ns == r);
                CHECK(e->rate_hz == 1000);
            }
            off += h->size;
        }
        free(s.data);
        b->ops->destroy(b);
    }

    /* Pause before the first poll: everything timed after it is dropped. */
    {
        CaptureConfig cfg = full_cfg();
        Backend *b = launched(&failures, &cfg);
        CHECK(b->ops->pause(b) == BACKEND_OK);
        CHECK(b->ops->set_rate(b, 5) == BACKEND_ERR_INVALID);
        Stream s;
        stream_init(&s);
        drain(b, &s, 0);
        Stats x = scan(&s, 0, &failures);
        CHECK(x.first_type == EVENT_CAPTURE_STARTED && x.last_type == EVENT_CAPTURE_STOPPED);
        CHECK(x.types[EVENT_CAPTURE_STATE] == 1 && x.types[EVENT_SAMPLE] == 0);
        CHECK(x.types[EVENT_CONTEXT_SWITCH] == 0 && x.types[EVENT_WAKEUP] == 0);
        CHECK(x.types[EVENT_LOST] == 1);
        free(s.data);
        b->ops->destroy(b);
    }

    /* Stop after data has flowed: nothing after the stop time. */
    {
        CaptureConfig cfg = full_cfg();
        Backend *b = launched(&failures, &cfg);
        Stream s;
        stream_init(&s);
        for (int i = 0; i < 5; i++) poll_once(b, &s, 0, NULL); /* 50 ms */
        CHECK(b->ops->stop(b) == BACKEND_OK && b->ops->stop(b) == BACKEND_OK);
        CHECK(b->ops->pause(b) == BACKEND_ERR_STATE);
        CHECK(drain(b, &s, 0) == BACKEND_END);
        Stats x = scan(&s, 1000, &failures);
        CHECK(x.on_cpu > 40 && x.last_type == EVENT_CAPTURE_STOPPED);
        CHECK(x.last_time == FAKE_T0_NS + MS(50));
        CHECK(x.types[EVENT_CAPTURE_STOPPED] == 1);
        const EventCaptureStopped *e = (const EventCaptureStopped *)(s.data + s.len - sizeof *e);
        CHECK(e->reason == STOP_REQUESTED);
        free(s.data);
        b->ops->destroy(b);
    }

    /* Stop before any poll: STARTED then STOPPED. */
    {
        CaptureConfig cfg = full_cfg();
        Backend *b = launched(&failures, &cfg);
        Stream s;
        stream_init(&s);
        b->ops->stop(b);
        CHECK(drain(b, &s, 0) == BACKEND_END);
        Stats x = scan(&s, 0, &failures);
        CHECK(x.total == 10 && x.first_type == EVENT_CAPTURE_STARTED && x.last_type == EVENT_CAPTURE_STOPPED);
        CHECK(x.types[EVENT_PROCESS_EXEC] == 1 && x.types[EVENT_MODULE_LOADED] == 5);
        free(s.data);
        b->ops->destroy(b);
    }

    /* A step with nothing due: OK with zero bytes, not END. */
    {
        CaptureConfig cfg = full_cfg();
        Backend *b = launched(&failures, &cfg);
        Stream s;
        size_t n = 99;
        stream_init(&s);
        int empties = 0;
        for (int i = 0; i < 400; i++) { /* 1 ms steps */
            BackendStatus st = poll_once(b, &s, 1, &n);
            if (st == BACKEND_END) break;
            CHECK(st == BACKEND_OK);
            if (n == 0) empties++;
        }
        CHECK(empties > 0);
        Stats x = scan(&s, 1000, &failures);
        CHECK(x.total == (int)FAKE_N_RECORDS);
        free(s.data);
        b->ops->destroy(b);
    }

    /* A rate change takes effect from its clock time. */
    {
        CaptureConfig cfg = full_cfg();
        Backend *b = launched(&failures, &cfg);
        Stream s;
        stream_init(&s);
        for (int i = 0; i < 5; i++) poll_once(b, &s, 0, NULL); /* 50 ms */
        CHECK(b->ops->set_rate(b, 5) == BACKEND_ERR_INVALID);
        CHECK(b->ops->set_rate(b, 500) == BACKEND_OK);
        CHECK(drain(b, &s, 0) == BACKEND_END);
        Stats x = scan(&s, 0, &failures);
        uint64_t sw = FAKE_T0_NS + MS(50);
        int before = 0, after = 0, gap1 = 0, gap2 = 0, bad = 0;
        for (int i = 1; i < x.ncb; i++) {
            uint64_t d = x.cbt[i] - x.cbt[i - 1];
            if ((x.cbt[i] - FAKE_T0_NS - MS(10)) / FAKE_CYCLE_NS != (x.cbt[i - 1] - FAKE_T0_NS - MS(10)) / FAKE_CYCLE_NS)
                continue; /* across cycles */
            if (x.cbt[i] <= sw) { before++; if (d == 1000000) gap1++; else bad++; }
            else if (x.cbt[i - 1] > sw) { after++; if (d == 2000000) gap2++; else bad++; }
        }
        CHECK(before > 20 && after > 20 && gap1 == before && gap2 == after && bad == 0);
        CHECK(x.types[EVENT_CAPTURE_STATE] == 1);
        /* roughly half the callback samples per cycle after the change */
        CHECK(x.sin_n + x.sqrt_n < (int)FAKE_N_CALLBACK_SAMPLES - 40);
        free(s.data);
        b->ops->destroy(b);
    }

    /* Control calls before the first poll never split the T0 records. */
    {
        CaptureConfig cfg = { 1000, 0, NULL };
        int pass;
        for (pass = 0; pass < 3; pass++) {
            Backend *b = make(&failures);
            Stream s;
            stream_init(&s);
            CHECK(b->ops->attach(b, &cfg, FAKE_PID_TARGET) == BACKEND_OK);
            if (pass == 0) CHECK(b->ops->pause(b) == BACKEND_OK);
            else if (pass == 1) CHECK(b->ops->stop(b) == BACKEND_OK);
            else { CHECK(b->ops->pause(b) == BACKEND_OK && b->ops->stop(b) == BACKEND_OK); }
            CHECK(drain(b, &s, 0) == BACKEND_END);
            Stats x = scan(&s, 0, &failures);
            /* attach at T0: STARTED, exec, 3 threads + names, 5 images = 13 records, all before the rest */
            size_t off = 0;
            for (int k = 0; k < 13; k++) {
                const RecordHeader *h = (const RecordHeader *)(s.data + off);
                if (k == 0) CHECK(h->type == EVENT_CAPTURE_STARTED);
                if (k == 1) CHECK(h->type == EVENT_PROCESS_EXEC);
                CHECK(h->type != EVENT_CAPTURE_STATE && h->type != EVENT_CAPTURE_STOPPED);
                off += h->size;
            }
            CHECK(x.mod_at_start == 5 && x.types[EVENT_THREAD_CREATED] == 3 && x.types[EVENT_PROCESS_EXEC] == 1);
            CHECK(x.types[EVENT_CAPTURE_STATE] == (pass == 1 ? 0 : 1));
            if (pass > 0) CHECK(x.last_type == EVENT_CAPTURE_STOPPED && x.last_time == FAKE_T0_NS);
            free(s.data);
            b->ops->destroy(b);
        }
    }

    /* More control calls between polls than the queue holds: the latest wins. */
    {
        CaptureConfig cfg = full_cfg();
        Backend *b = launched(&failures, &cfg);
        Stream s;
        stream_init(&s);
        poll_once(b, &s, 0, NULL);
        for (uint32_t i = 0; i < 40; i++) CHECK(b->ops->set_rate(b, 100 + i) == BACKEND_OK);
        CHECK(drain(b, &s, 0) == BACKEND_END);
        Stats x = scan(&s, 0, &failures);
        CHECK(x.types[EVENT_CAPTURE_STATE] == 16);
        const EventCaptureState *last = NULL;
        for (size_t off = 0; off < s.len;) {
            const RecordHeader *h = (const RecordHeader *)(s.data + off);
            if (h->type == EVENT_CAPTURE_STATE) last = (const EventCaptureState *)h;
            off += h->size;
        }
        CHECK(last && last->rate_hz == 139 && last->state == CAPTURE_RUNNING);
        free(s.data);
        b->ops->destroy(b);
    }

    /* Module and symbol lookups. */
    {
        CHECK(fake_module_by_path("/fake/bin/child", 15) == FAKE_MOD_CHILD);
        CHECK(fake_module_by_path("/fake/bin/chil", 14) == FAKE_MOD_COUNT);
        CHECK(fake_module_by_id(MODULE_ID_MACHO_UUID, 16, fake_modules[FAKE_MOD_LIBM].id) == FAKE_MOD_LIBM);
        CHECK(fake_stub_find(FAKE_MOD_TARGET, fake_modules[FAKE_MOD_TARGET].base + 0x805) == 0);
        CHECK(fake_stub_find(FAKE_MOD_TARGET, fake_modules[FAKE_MOD_TARGET].base + 0x900) == -1);
    }

    free(g_pollbuf);
    return failures;
}
