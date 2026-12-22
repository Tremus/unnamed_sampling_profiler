#include "capture/fake/fake_backend.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "base/arena.h"
#include "capture/fake/fake_modules.h"

#define MS(n)   ((uint64_t)(n) * 1000000ull)
#define US(n)   ((uint64_t)(n) * 1000ull)
#define CTRL_MAX 16u
#define WIN_MAX  96u
#define STEP_MAX_NS  (100ull * 1000000ull)

typedef struct {
    uint64_t time_ns;
    uint64_t seq;
    void    *rec;
} Entry;

/* A system with a top rate (Windows: 8192 Hz) clamps a
 * request above it and reports the rate in effect. PROFILER_FAKE_TOP_RATE=<hz>
 * gives the fake that behaviour, so the GUI shows it without ETW; unset or 0:
 * no clamp. Read per launch or set_rate, so a test may change it between. */
static uint32_t effective_rate(uint32_t hz)
{
    const char *e = getenv("PROFILER_FAKE_TOP_RATE");
    unsigned long top = e ? strtoul(e, NULL, 10) : 0;
    return top >= RATE_HZ_MIN && hz > top ? (uint32_t)top : hz;
}

typedef enum { RUN_NEW = 0, RUN_RUNNING, RUN_PAUSED, RUN_STOPPED } RunState;

typedef struct { uint32_t pid, cpu; uint64_t tid; } Runner;
enum { R_CALLBACK, R_WAITER, R_CHILD, R_COUNT };
static const Runner runners[R_COUNT] = {
    { FAKE_PID_TARGET, 0, FAKE_TID_CALLBACK },
    { FAKE_PID_TARGET, 1, FAKE_TID_WAITER },
    { FAKE_PID_CHILD,  2, FAKE_TID_CHILD },
};

typedef struct { uint64_t start, end; uint32_t runner; } Window; /* on CPU over [start, end) */

typedef struct {
    Backend  base;
    Arena    recs;   /* the structural records, pointer-stable */
    Arena    idx;    /* Entry array, one block, sorted by (time, seq) */
    Entry   *entries;
    size_t   count;
    bool     failed;
    uint32_t rate_hz;
    uint32_t flags;
    bool     attached;
    Window   win[WIN_MAX];
    size_t   nwin;
    uint64_t nsamples[R_COUNT]; /* on-CPU samples sent per runner (sin/sqrt pattern) */

    RunState run;
    uint64_t now;        /* simulated clock: advances in poll */
    uint64_t next_tick;  /* next on-CPU sample time */
    size_t   next;       /* next entry to deliver */
    bool     started_out;
    EventCaptureState ctrl[CTRL_MAX]; /* queued by control calls, sent by the next poll */
    size_t   nctrl;
    uint64_t last_time;
    uint64_t stop_time;
    bool     stopping;
    bool     ended;      /* CAPTURE_STOPPED delivered */
} Fake;

/* ------------------------------------------------------------ building */

static void *rec_new(Fake *f, uint16_t type, size_t size, uint64_t time_ns)
{
    size = RECORD_PAD(size);
    RecordHeader *h = arena_push(&f->recs, size);
    Entry *e = arena_push(&f->idx, sizeof *e);
    if (!h || !e) { f->failed = true; return NULL; }
    memset(h, 0, size);
    h->size = (uint32_t)size;
    h->type = type;
    /* time_ns is the first field after the header in every event */
    memcpy((char *)h + sizeof *h, &time_ns, sizeof time_ns);
    if (f->count == 0) f->entries = e;
    e->time_ns = time_ns;
    e->seq = f->count++;
    e->rec = h;
    return h;
}

static int entry_cmp(const void *a, const void *b)
{
    const Entry *x = a, *y = b;
    if (x->time_ns != y->time_ns) return x->time_ns < y->time_ns ? -1 : 1;
    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

static void emit_sample(Fake *f, uint64_t t, uint32_t pid, uint64_t tid, uint32_t cpu,
                        SampleKind kind, uint64_t wait_ns, uint32_t flags, uint64_t lr,
                        const uint64_t *frames, uint32_t n)
{
    EventSample *s = rec_new(f, EVENT_SAMPLE, sizeof *s + n * sizeof(uint64_t), t);
    if (!s) return;
    s->tid = tid; s->pid = pid; s->cpu = cpu; s->kind = kind;
    s->wait_ns = wait_ns; s->flags = (uint16_t)flags; s->lr = lr;
    s->frame_count = n;
    memcpy(s->frames, frames, n * sizeof(uint64_t));
}

static void emit_switch(Fake *f, uint64_t t, uint64_t out_tid, uint64_t in_tid, uint32_t cpu,
                        SwitchReason why)
{
    EventContextSwitch *e = rec_new(f, EVENT_CONTEXT_SWITCH, sizeof *e, t);
    if (!e) return;
    e->out_tid = out_tid; e->in_tid = in_tid; e->cpu = cpu; e->reason = (uint16_t)why;
}

static void emit_wakeup(Fake *f, uint64_t t, uint64_t woken, uint32_t woken_pid,
                        uint64_t waker, uint32_t waker_pid, uint32_t cpu, uint32_t flags)
{
    EventWakeup *e = rec_new(f, EVENT_WAKEUP, sizeof *e, t);
    if (!e) return;
    e->woken_tid = woken; e->woken_pid = woken_pid;
    e->waker_tid = waker; e->waker_pid = waker_pid;
    e->cpu = cpu; e->flags = (uint16_t)flags;
}

static void emit_process_created(Fake *f, uint64_t t, uint32_t pid, uint32_t parent)
{
    EventProcessCreated *e = rec_new(f, EVENT_PROCESS_CREATED, sizeof *e, t);
    if (e) { e->pid = pid; e->parent_pid = parent; }
}

static void emit_exec(Fake *f, uint64_t t, uint32_t pid, const char *path)
{
    size_t n = strlen(path);
    EventProcessExec *e = rec_new(f, EVENT_PROCESS_EXEC, sizeof *e + n, t);
    if (!e) return;
    e->pid = pid; e->path_len = (uint32_t)n;
    memcpy(e->path, path, n);
}

static void emit_exited(Fake *f, uint64_t t, uint32_t pid)
{
    EventProcessExited *e = rec_new(f, EVENT_PROCESS_EXITED, sizeof *e, t);
    if (e) { e->pid = pid; e->status = 0; e->flags = EXIT_STATUS_KNOWN; }
}

static void emit_thread(Fake *f, uint16_t type, uint64_t t, uint32_t pid, uint64_t tid)
{
    EventThreadCreated *e = rec_new(f, type, sizeof *e, t);
    if (e) { e->pid = pid; e->tid = tid; }
}

static void emit_thread_name(Fake *f, uint64_t t, uint32_t pid, uint64_t tid, const char *name)
{
    size_t n = strlen(name);
    EventThreadNamed *e = rec_new(f, EVENT_THREAD_NAMED, sizeof *e + n, t);
    if (!e) return;
    e->pid = pid; e->tid = tid; e->name_len = (uint32_t)n;
    memcpy(e->name, name, n);
}

static void emit_module(Fake *f, uint16_t type, uint64_t t, uint32_t pid, FakeModuleId m,
                        uint32_t extra_flags)
{
    const FakeModule *fm = &fake_modules[m];
    size_t n = strlen(fm->path);
    EventModule *e = rec_new(f, type, sizeof *e + n, t);
    if (!e) return;
    e->base = fm->base; e->size = fm->size; e->pid = pid;
    e->flags = extra_flags;
    e->path_len = (uint32_t)n;
    memcpy(e->id, fm->id, 16);
    e->id_kind = MODULE_ID_MACHO_UUID;
    e->id_len = 16;
    memcpy(e->path, fm->path, n);
}

/* Frames of one on-CPU or wait sample; returns the count. */
typedef enum { STACK_SIN_SQRT, STACK_WAITER, STACK_CHILD } StackKind;

static uint32_t stack_for(StackKind kind, uint64_t n, uint64_t *fr, uint64_t *lr)
{
    switch (kind) {
    case STACK_SIN_SQRT:
        if (n % 4 == 3) {
            /* frameless leaf: the real caller is only in lr */
            fr[0] = fake_func_addr(FAKE_FUNC_BURN_SQRT, 0x4);
            fr[1] = fake_func_addr(FAKE_FUNC_PTHREAD_START, 0x24);
            fr[2] = fake_func_addr(FAKE_FUNC_THREAD_START, 0x8);
            *lr = fake_func_addr(FAKE_FUNC_CALLBACK_THREAD, 0x24);
            return 3;
        }
        fr[0] = fake_func_addr(FAKE_FUNC_BURN_SIN, 0x10);
        fr[1] = fake_func_addr(FAKE_FUNC_CALLBACK_THREAD, 0x24);
        fr[2] = fake_func_addr(FAKE_FUNC_PTHREAD_START, 0x24);
        fr[3] = fake_func_addr(FAKE_FUNC_THREAD_START, 0x8);
        *lr = fr[1];
        return 4;
    case STACK_WAITER:
        fr[0] = fake_func_addr(FAKE_FUNC_HANDLE_BLOCK, 0x10);
        fr[1] = fake_func_addr(FAKE_FUNC_WAITER_THREAD, 0x30);
        fr[2] = fake_func_addr(FAKE_FUNC_PTHREAD_START, 0x24);
        fr[3] = fake_func_addr(FAKE_FUNC_THREAD_START, 0x8);
        *lr = fr[1];
        return 4;
    default:
        fr[0] = fake_func_addr(FAKE_FUNC_CHILD_WORK, 0x10);
        fr[1] = fake_func_addr(FAKE_FUNC_CHILD_MAIN, 0x20);
        fr[2] = fake_func_addr(FAKE_FUNC_START, 0x8);
        *lr = fr[1];
        return 3;
    }
}

static const StackKind runner_stack[R_COUNT] = { STACK_SIN_SQRT, STACK_WAITER, STACK_CHILD };

static void add_window(Fake *f, uint32_t runner, uint64_t a, uint64_t b)
{
    if (f->nwin >= WIN_MAX) { f->failed = true; return; }
    f->win[f->nwin].start = a; f->win[f->nwin].end = b; f->win[f->nwin].runner = runner;
    f->nwin++;
}

/* Write the on-CPU samples due at tick time t into buf[*w..]; false if full. */
static bool tick_samples(Fake *f, uint64_t t, uint8_t *buf, size_t cap, size_t *w)
{
    size_t need = 0;
    for (size_t i = 0; i < f->nwin; i++) { /* all or nothing, so a retry never resends */
        const Window *wd = &f->win[i];
        if (t < wd->start || t >= wd->end) continue;
        uint64_t fr[4], lr;
        need += RECORD_PAD(sizeof(EventSample) +
                           stack_for(runner_stack[wd->runner], f->nsamples[wd->runner], fr, &lr) * sizeof(uint64_t));
    }
    if (*w + need > cap) return false;
    for (size_t i = 0; i < f->nwin; i++) {
        const Window *wd = &f->win[i];
        if (t < wd->start || t >= wd->end) continue;
        uint64_t fr[4], lr = 0;
        uint32_t n = stack_for(runner_stack[wd->runner], f->nsamples[wd->runner], fr, &lr);
        size_t size = RECORD_PAD(sizeof(EventSample) + n * sizeof(uint64_t));
        EventSample *s = (EventSample *)(buf + *w);
        memset(s, 0, size);
        s->h.size = (uint32_t)size; s->h.type = EVENT_SAMPLE; s->time_ns = t;
        s->tid = runners[wd->runner].tid; s->pid = runners[wd->runner].pid;
        s->cpu = runners[wd->runner].cpu; s->kind = SAMPLE_ON_CPU; s->lr = lr;
        s->frame_count = n;
        memcpy(s->frames, fr, n * sizeof(uint64_t));
        f->nsamples[wd->runner]++;
        *w += size;
    }
    return true;
}

static void wait_sample(Fake *f, uint64_t t, uint32_t pid, uint64_t tid, uint32_t cpu,
                        FakeFuncId leaf, FakeFuncId owner, uint64_t wait_ns, bool unknown)
{
    uint64_t fr[4] = {
        fake_func_addr(leaf, 0x10), fake_func_addr(owner, 0x20),
        fake_func_addr(FAKE_FUNC_PTHREAD_START, 0x24), fake_func_addr(FAKE_FUNC_THREAD_START, 0x8)
    };
    emit_sample(f, t, pid, tid, cpu, SAMPLE_WAIT, unknown ? 0 : wait_ns,
                unknown ? SAMPLE_WAIT_UNKNOWN : 0, fr[1], fr, 4);
}

/* A process's images in dyld load order: the executable, the cache region
 * (at the position of its first image), then the images inside it. */
static void load_images(Fake *f, uint64_t t, uint32_t pid, FakeModuleId exe, uint32_t flags)
{
    emit_module(f, EVENT_MODULE_LOADED, t, pid, exe, flags);
    emit_module(f, EVENT_MODULE_LOADED, t, pid, FAKE_MOD_CACHE, flags | MODULE_SHARED_CACHE);
    emit_module(f, EVENT_MODULE_LOADED, t, pid, FAKE_MOD_SYSTEM, flags);
    emit_module(f, EVENT_MODULE_LOADED, t, pid, FAKE_MOD_PTHREAD, flags);
    emit_module(f, EVENT_MODULE_LOADED, t, pid, FAKE_MOD_LIBM, flags);
}

static void build(Fake *f)
{
    const uint64_t T0 = FAKE_T0_NS;
    const bool follow = (f->flags & CAPTURE_FOLLOW_CHILDREN) != 0;
    const bool waits = (f->flags & CAPTURE_WAIT_STACKS) != 0;
    const uint32_t mflag = f->attached ? MODULE_AT_START : 0;
    const uint64_t t_threads = f->attached ? T0 : T0 + MS(1);

    EventCaptureStarted *st = rec_new(f, EVENT_CAPTURE_STARTED, sizeof *st, T0);
    if (st) {
        st->wall_ns = FAKE_WALL0_NS; st->pid = FAKE_PID_TARGET; st->rate_hz = f->rate_hz;
        st->mode = f->attached ? CAPTURE_ATTACHED : CAPTURE_LAUNCHED; st->flags = f->flags;
    }
    emit_exec(f, T0, FAKE_PID_TARGET, fake_modules[FAKE_MOD_TARGET].path);
    emit_thread(f, EVENT_THREAD_CREATED, T0, FAKE_PID_TARGET, FAKE_TID_MAIN);
    emit_thread_name(f, T0, FAKE_PID_TARGET, FAKE_TID_MAIN, "main");
    load_images(f, T0, FAKE_PID_TARGET, FAKE_MOD_TARGET, mflag);
    emit_thread(f, EVENT_THREAD_CREATED, t_threads, FAKE_PID_TARGET, FAKE_TID_CALLBACK);
    emit_thread_name(f, t_threads, FAKE_PID_TARGET, FAKE_TID_CALLBACK, "callback");
    emit_thread(f, EVENT_THREAD_CREATED, t_threads, FAKE_PID_TARGET, FAKE_TID_WAITER);
    emit_thread_name(f, t_threads, FAKE_PID_TARGET, FAKE_TID_WAITER, "waiter");

    emit_module(f, EVENT_MODULE_LOADED, T0 + MS(50), FAKE_PID_TARGET, FAKE_MOD_PLUGIN, 0);
    emit_module(f, EVENT_MODULE_UNLOADED, T0 + MS(150), FAKE_PID_TARGET, FAKE_MOD_PLUGIN, 0);

    EventLost *lost = rec_new(f, EVENT_LOST, sizeof *lost, T0 + MS(100));
    if (lost) {
        lost->count = 7; lost->cpu = UINT32_MAX; lost->flags = LOST_COUNT_KNOWN | LOST_IN_KERNEL;
    }

    if (follow) {
        /* fork at 20 ms: two threads and the parent's images, then the exec at
         * 21 ms ends all of them (THREAD_EXITED for each, the caller too; no
         * unloads) and the caller continues under a new tid. */
        emit_process_created(f, T0 + MS(20), FAKE_PID_CHILD, FAKE_PID_TARGET);
        emit_thread(f, EVENT_THREAD_CREATED, T0 + MS(20), FAKE_PID_CHILD, FAKE_TID_CHILD0);
        load_images(f, T0 + MS(20) + US(200), FAKE_PID_CHILD, FAKE_MOD_TARGET, 0);
        emit_thread(f, EVENT_THREAD_CREATED, T0 + MS(20) + US(500), FAKE_PID_CHILD, FAKE_TID_CHILD2);
        emit_thread(f, EVENT_THREAD_EXITED, T0 + MS(21), FAKE_PID_CHILD, FAKE_TID_CHILD2);
        emit_thread(f, EVENT_THREAD_EXITED, T0 + MS(21), FAKE_PID_CHILD, FAKE_TID_CHILD0);
        emit_exec(f, T0 + MS(21), FAKE_PID_CHILD, fake_modules[FAKE_MOD_CHILD].path);
        emit_thread(f, EVENT_THREAD_CREATED, T0 + MS(21), FAKE_PID_CHILD, FAKE_TID_CHILD);
        emit_thread_name(f, T0 + MS(21), FAKE_PID_CHILD, FAKE_TID_CHILD, "child-main");
        load_images(f, T0 + MS(21), FAKE_PID_CHILD, FAKE_MOD_CHILD, 0);
        emit_switch(f, T0 + MS(22), 0, FAKE_TID_CHILD, 2, SWITCH_UNKNOWN);
        add_window(f, R_CHILD, T0 + MS(22), T0 + MS(32));
        emit_switch(f, T0 + MS(32), FAKE_TID_CHILD, 0, 2, SWITCH_VOLUNTARY);
        emit_thread(f, EVENT_THREAD_EXITED, T0 + MS(33), FAKE_PID_CHILD, FAKE_TID_CHILD);
        emit_exited(f, T0 + MS(34), FAKE_PID_CHILD);
    }

    uint64_t cb_off = 0; /* when the callback thread last went off CPU */
    uint64_t wt_off = 0;
    for (uint32_t k = 0; k < FAKE_CYCLES; k++) {
        uint64_t s = T0 + MS(10) + k * FAKE_CYCLE_NS;
        /* cpu 0 runs FAKE_TID_OTHER whenever the callback thread is not there
         * (after the first cycle), so the interrupt below really interrupts it */
        emit_switch(f, s, k ? FAKE_TID_OTHER : 0, FAKE_TID_CALLBACK, 0, k ? SWITCH_VOLUNTARY : SWITCH_UNKNOWN);
        if (k > 0 && waits)
            wait_sample(f, s, FAKE_PID_TARGET, FAKE_TID_CALLBACK, 0, FAKE_FUNC_NANOSLEEP_WAIT,
                        FAKE_FUNC_CALLBACK_THREAD, s - cb_off, false);
        if (k % 10 == 3) {
            add_window(f, R_CALLBACK, s, s + US(1900));
            emit_switch(f, s + US(1900), FAKE_TID_CALLBACK, FAKE_TID_OTHER, 0, SWITCH_PREEMPTED);
            emit_switch(f, s + US(2200), FAKE_TID_OTHER, FAKE_TID_CALLBACK, 0, SWITCH_VOLUNTARY);
            add_window(f, R_CALLBACK, s + US(2200), s + MS(4));
        } else {
            add_window(f, R_CALLBACK, s, s + MS(4));
        }
        emit_wakeup(f, s + MS(4), FAKE_TID_WAITER, FAKE_PID_TARGET, FAKE_TID_CALLBACK,
                    FAKE_PID_TARGET, 0, 0);
        cb_off = s + MS(4) + US(10);
        emit_switch(f, cb_off, FAKE_TID_CALLBACK, FAKE_TID_OTHER, 0, SWITCH_VOLUNTARY);
        emit_switch(f, s + MS(4) + US(20), 0, FAKE_TID_WAITER, 1, SWITCH_UNKNOWN);
        if (waits)
            wait_sample(f, s + MS(4) + US(20), FAKE_PID_TARGET, FAKE_TID_WAITER, 1,
                        FAKE_FUNC_PSYNCH_CVWAIT, FAKE_FUNC_WAITER_THREAD,
                        k == 0 ? 0 : s + MS(4) + US(20) - wt_off, k == 0);
        add_window(f, R_WAITER, s + MS(4) + US(20), s + MS(5) - US(10));
        wt_off = s + MS(5) - US(10);
        emit_switch(f, wt_off, FAKE_TID_WAITER, 0, 1, SWITCH_VOLUNTARY);
        if (k + 1 < FAKE_CYCLES)
            emit_wakeup(f, s + MS(5) - US(20), FAKE_TID_CALLBACK, FAKE_PID_TARGET,
                        FAKE_TID_OTHER, FAKE_PID_OTHER, 0, WAKEUP_IN_INTERRUPT);
    }

    const uint64_t tend = T0 + MS(195);
    emit_thread(f, EVENT_THREAD_EXITED, tend, FAKE_PID_TARGET, FAKE_TID_CALLBACK);
    emit_thread(f, EVENT_THREAD_EXITED, tend, FAKE_PID_TARGET, FAKE_TID_WAITER);
    emit_thread(f, EVENT_THREAD_EXITED, tend, FAKE_PID_TARGET, FAKE_TID_MAIN);
    emit_exited(f, T0 + MS(196), FAKE_PID_TARGET);
    EventCaptureStopped *sp = rec_new(f, EVENT_CAPTURE_STOPPED, sizeof *sp, T0 + FAKE_DURATION_NS);
    if (sp) sp->reason = STOP_TARGET_EXITED;
}

static void reset_build(Fake *f)
{
    arena_reset(&f->recs);
    arena_reset(&f->idx);
    f->entries = NULL; f->count = 0; f->failed = false; f->nwin = 0;
    memset(f->nsamples, 0, sizeof f->nsamples);
}

/* Build the whole deterministic structure; on-CPU samples are made later, per
 * poll step, from the windows and the rate then in effect. A failure leaves
 * the instance as new, so a second launch starts clean. */
static BackendStatus start(Fake *f, const CaptureConfig *cfg, bool attached)
{
    if (!cfg || cfg->rate_hz < RATE_HZ_MIN || cfg->rate_hz > RATE_HZ_MAX ||
        (cfg->flags & ~CAPTURE_FLAGS_ALL))
        return BACKEND_ERR_INVALID;
    if (f->run != RUN_NEW) return BACKEND_ERR_STATE;
    reset_build(f);
    f->rate_hz = effective_rate(cfg->rate_hz);
    f->flags = cfg->flags;
    f->attached = attached;
    build(f);
    if (f->failed || f->idx.blocks != 1) { reset_build(f); return BACKEND_ERR_SYSTEM; }
    qsort(f->entries, f->count, sizeof(Entry), entry_cmp);
    f->run = RUN_RUNNING;
    f->now = FAKE_T0_NS;
    f->last_time = FAKE_T0_NS;
    f->next_tick = FAKE_T0_NS + 500000000ull / f->rate_hz;
    return BACKEND_OK;
}

/* ----------------------------------------------------------------- ops */

static BackendStatus fake_launch(Backend *b, const CaptureConfig *cfg, const LaunchSpec *spec,
                                 uint32_t *pid)
{
    Fake *f = (Fake *)b;
    if (!spec || !spec->path || !spec->path[0] || !spec->argv || !spec->user)
        return BACKEND_ERR_INVALID;
    BackendStatus st = start(f, cfg, false);
    if (st == BACKEND_OK && pid) *pid = FAKE_PID_TARGET;
    return st;
}

static BackendStatus fake_attach(Backend *b, const CaptureConfig *cfg, uint32_t pid)
{
    Fake *f = (Fake *)b;
    if (pid != FAKE_PID_TARGET) return BACKEND_ERR_NO_PROCESS;
    return start(f, cfg, true);
}

/* Queue a state event stamped with the simulated clock; the next poll sends it. */
static BackendStatus ctrl_push(Fake *f, CaptureState state)
{
    /* queue full: the newest state and rate replace the last queued event */
    EventCaptureState *c = &f->ctrl[f->nctrl < CTRL_MAX ? f->nctrl++ : CTRL_MAX - 1];
    memset(c, 0, sizeof *c);
    c->h.size = sizeof *c;
    c->h.type = EVENT_CAPTURE_STATE;
    c->time_ns = f->now;
    c->state = state;
    c->rate_hz = f->rate_hz;
    return BACKEND_OK;
}

static bool is_running(const Fake *f) { return f->run == RUN_RUNNING || f->run == RUN_PAUSED; }

static uint64_t tick_after(const Fake *f) { return f->now + 500000000ull / f->rate_hz; }

static BackendStatus fake_pause(Backend *b)
{
    Fake *f = (Fake *)b;
    if (f->run != RUN_RUNNING || f->ended) return BACKEND_ERR_STATE;
    BackendStatus st = ctrl_push(f, CAPTURE_PAUSED);
    if (st == BACKEND_OK) f->run = RUN_PAUSED;
    return st;
}

static BackendStatus fake_resume(Backend *b)
{
    Fake *f = (Fake *)b;
    if (f->run != RUN_PAUSED || f->ended) return BACKEND_ERR_STATE;
    BackendStatus st = ctrl_push(f, CAPTURE_RUNNING);
    if (st == BACKEND_OK) { f->run = RUN_RUNNING; f->next_tick = tick_after(f); }
    return st;
}

static BackendStatus fake_set_rate(Backend *b, uint32_t hz)
{
    Fake *f = (Fake *)b;
    if (!is_running(f) || f->ended) return BACKEND_ERR_STATE;
    if (hz < RATE_HZ_MIN || hz > RATE_HZ_MAX) return BACKEND_ERR_INVALID;
    f->rate_hz = effective_rate(hz);
    BackendStatus st = ctrl_push(f, f->run == RUN_PAUSED ? CAPTURE_PAUSED : CAPTURE_RUNNING);
    if (st == BACKEND_OK && f->run == RUN_RUNNING) f->next_tick = tick_after(f);
    return st;
}

static BackendStatus fake_stop(Backend *b)
{
    Fake *f = (Fake *)b;
    if (is_running(f)) { f->run = RUN_STOPPED; f->stopping = true; f->stop_time = f->now; }
    return BACKEND_OK;
}

static bool droppable(uint16_t type)
{
    return type == EVENT_SAMPLE || type == EVENT_CONTEXT_SWITCH || type == EVENT_WAKEUP;
}

static void put(Fake *f, uint8_t *buf, size_t *w, const void *rec)
{
    const RecordHeader *h = rec;
    uint64_t t;
    memcpy(buf + *w, rec, h->size);
    *w += h->size;
    memcpy(&t, (const char *)rec + sizeof *h, sizeof t);
    if (t > f->last_time) f->last_time = t;
}

/* One poll is one step of the simulated clock (timeout_ms milliseconds, at
 * most 100, or FAKE_STEP_NS when 0); it delivers what is due by the new time.
 * A step that has nothing due returns BACKEND_OK with *len == 0. The step cap
 * keeps a poll's output under RECORD_SIZE_MAX at every legal rate. */
static BackendStatus fake_poll(Backend *b, void *vbuf, size_t cap, size_t *len, uint32_t timeout_ms)
{
    Fake *f = (Fake *)b;
    uint8_t *buf = vbuf;
    *len = 0;
    if (cap < RECORD_SIZE_MAX) return BACKEND_ERR_INVALID;
    if (f->run == RUN_NEW) return BACKEND_ERR_STATE;
    if (f->ended) return BACKEND_END;

    size_t w = 0;
    if (!f->started_out) {
        /* STARTED and everything else timed at T0 (the target's exec, threads
         * and at-start modules) come before any control record or stop */
        while (f->next < f->count && f->entries[f->next].time_ns <= FAKE_T0_NS)
            put(f, buf, &w, f->entries[f->next++].rec);
        f->started_out = true;
    }
    for (size_t i = 0; i < f->nctrl; i++) put(f, buf, &w, &f->ctrl[i]);
    f->nctrl = 0;
    if (f->stopping) {
        EventCaptureStopped sp;
        memset(&sp, 0, sizeof sp);
        sp.h.size = sizeof sp; sp.h.type = EVENT_CAPTURE_STOPPED;
        sp.time_ns = f->stop_time > f->last_time ? f->stop_time : f->last_time;
        sp.reason = STOP_REQUESTED;
        put(f, buf, &w, &sp);
        f->ended = true;
        *len = w;
        return BACKEND_OK;
    }

    uint64_t step = timeout_ms ? (uint64_t)timeout_ms * 1000000ull : FAKE_STEP_NS;
    if (step > STEP_MAX_NS) step = STEP_MAX_NS;
    f->now += step;
    const uint64_t until = f->now;
    const bool running = f->run == RUN_RUNNING;

    while (!f->ended) {
        uint64_t te = f->next < f->count ? f->entries[f->next].time_ns : UINT64_MAX;
        uint64_t tt = running ? f->next_tick : UINT64_MAX;
        if (te > until && tt > until) break;
        if (te <= tt) {
            const RecordHeader *e = f->entries[f->next++].rec;
            if (!running && droppable(e->type)) continue;
            put(f, buf, &w, e);
            if (e->type == EVENT_CAPTURE_STOPPED) f->ended = true;
        } else {
            if (!tick_samples(f, tt, buf, cap, &w)) break;
            f->last_time = tt > f->last_time ? tt : f->last_time;
            f->next_tick = tt + 1000000000ull / f->rate_hz;
        }
    }
    *len = w;
    return BACKEND_OK;
}

static void fake_destroy(Backend *b)
{
    Fake *f = (Fake *)b;
    arena_release(&f->recs);
    arena_release(&f->idx);
    free(f);
}

static const BackendOps fake_ops = {
    "fake", fake_launch, fake_attach, fake_pause, fake_resume, fake_set_rate, fake_stop,
    fake_poll, fake_destroy
};

Backend *backend_create_fake(BackendStatus *status)
{
    BackendStatus dummy;
    if (!status) status = &dummy;
    Fake *f = calloc(1, sizeof *f);
    if (!f) { *status = BACKEND_ERR_SYSTEM; return NULL; }
    bool ok = arena_init(&f->recs, (size_t)8 << 20);
    if (ok && !arena_init(&f->idx, (size_t)8 << 20)) { arena_release(&f->recs); ok = false; }
    if (!ok) {
        free(f);
        *status = BACKEND_ERR_SYSTEM;
        return NULL;
    }
    f->base.ops = &fake_ops;
    *status = BACKEND_OK;
    return &f->base;
}
