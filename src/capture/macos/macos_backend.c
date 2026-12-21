/* macOS capture backend (plan 4.6, 5.2, 5.3): the Backend state machine, the
 * read loop and the output queue, over a KdSys system layer. The kernel side
 * is kd_session.c; turning kd_bufs into events is decode.c (T1e). */
#include "capture/macos/macos_backend.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "capture/macos/decode.h"
#include "capture/macos/kd_session.h"
#include "capture/macos/mac_proc.h"

#define READ_BELOW   (MAC_OUT_CAP / 4)     /* read the kernel only while the queue is under this */
#define DROP_ABOVE   (MAC_OUT_CAP / 4 * 3) /* samples, switches, wake-ups are dropped above this */
#define DRAIN_READS  64                    /* reads at most per drain (pause, stop) */
#define PUMP_READS   4                     /* reads at most per poll */

typedef enum { MB_NEW = 0, MB_RUNNING, MB_PAUSED, MB_STOPPED, MB_ENDED } MbState;

typedef struct {
    Backend     base;
    const KdSys *sys;
    KdSession   ks;
    Decoder    *dec;
    DecodeSink  sink;
    MbState     state;
    uint32_t    pid, rate_hz, flags, mode;
    uint32_t    numer, denom;
    bool        out_paused;   /* a paused EVENT_CAPTURE_STATE went out last */
    bool        overflow;     /* a record that must not be dropped did not fit */
    bool        closing;      /* finish is queuing the closing records: the reserve is open */
    uint8_t    *out;          /* output queue: records from out_off to out_len */
    size_t      out_off, out_len;
    KdBuf      *rd;
    uint64_t    last_ns;      /* time of the last queued record */
    uint64_t    dropped, dropped_ns;
    uint64_t    next_check_ns;
    /* T1g: the process side (mac_proc.h); NULL in the T1d tests and selfcheck. */
    const MacProc *proc;
    uint32_t    uid;          /* whose the target must stay (set-id check) */
    int         exit_h;       /* exit watch handle, -1 when none */
    bool        threads_listed; /* attach: the task port gave the threads (seed_attach) */
    bool        checks_on;    /* the periodic set-id check may run (the launched
                                 target has exec'd: before, it is our tainted fork) */
    bool        setid_backstop; /* STOP_SETID from the periodic check: finish says why */
} MacBackend;

static uint64_t now_ns(const MacBackend *m)
{
    return kd_ticks_to_ns(m->sys->now_ticks(m->sys->ctx), m->numer, m->denom);
}

static bool droppable(uint16_t type)
{
    return type == EVENT_SAMPLE || type == EVENT_CONTEXT_SWITCH || type == EVENT_WAKEUP;
}

/* ------------------------------------------------------------ output queue */

static void compact(MacBackend *m)
{
    if (m->out_off == 0) return;
    memmove(m->out, m->out + m->out_off, m->out_len - m->out_off);
    m->out_len -= m->out_off;
    m->out_off = 0;
}

static size_t queued(const MacBackend *m) { return m->out_len - m->out_off; }

static void put(MacBackend *m, const void *rec, size_t size)
{
    uint8_t *p = m->out + m->out_len;
    memcpy(p, rec, size);
    uint64_t t;
    memcpy(&t, p + sizeof(RecordHeader), 8);
    if (t < m->last_ns) { t = m->last_ns; memcpy(p + sizeof(RecordHeader), &t, 8); }
    m->last_ns = t;
    m->out_len += size;
}

/* The decoder's sink: every record reaches the queue through here. */
static void sink_emit(void *ctx, const RecordHeader *rec)
{
    MacBackend *m = ctx;
    if (rec->size < sizeof(RecordHeader) + 8 || rec->size > RECORD_SIZE_MAX || rec->size % RECORD_ALIGN) return;
    if (rec->type == EVENT_CAPTURE_STATE)
        m->out_paused = ((const EventCaptureState *)(const void *)rec)->state == CAPTURE_PAUSED;
    bool drop = droppable(rec->type);
    if (drop && m->out_paused) return; /* paused: not lost, just not taken */
    uint64_t t;
    memcpy(&t, (const uint8_t *)rec + sizeof(RecordHeader), 8);
    /* Only the closing records (finish) may use the reserve, so EVENT_CAPTURE_STOPPED
     * always fits however full decoded or state records made the queue. */
    size_t limit = m->closing ? MAC_OUT_CAP : MAC_OUT_CAP - MAC_OUT_RESERVE;
    if (m->out_len + rec->size + sizeof(EventLost) > limit) compact(m);
    if (drop && queued(m) + rec->size > DROP_ABOVE) {
        m->dropped++;
        if (t > m->dropped_ns) m->dropped_ns = t;
        return;
    }
    if (m->out_len + rec->size + sizeof(EventLost) > limit) {
        if (drop) { m->dropped++; if (t > m->dropped_ns) m->dropped_ns = t; }
        else m->overflow = true;
        return;
    }
    if (m->dropped) {
        EventLost l;
        memset(&l, 0, sizeof l);
        l.h.size = sizeof l;
        l.h.type = EVENT_LOST;
        l.time_ns = m->dropped_ns;
        l.count = m->dropped;
        l.cpu = UINT32_MAX;
        l.flags = LOST_IN_HELPER | LOST_COUNT_KNOWN;
        put(m, &l, sizeof l);
        m->dropped = 0;
        m->dropped_ns = 0;
    }
    put(m, rec, rec->size);
}

/* ------------------------------------------------- records made up here */

static void insert(MacBackend *m, const void *rec)
{
    decode_insert(m->dec, rec, &m->sink);
}

static void insert_state(MacBackend *m, uint64_t t)
{
    EventCaptureState e;
    memset(&e, 0, sizeof e);
    e.h.size = sizeof e;
    e.h.type = EVENT_CAPTURE_STATE;
    e.time_ns = t;
    e.state = m->state == MB_PAUSED ? CAPTURE_PAUSED : CAPTURE_RUNNING;
    e.rate_hz = m->rate_hz;
    insert(m, &e);
}

static void vinsert_message(MacBackend *m, uint64_t t, uint32_t pid, Severity sev, MessageCode code,
                            const char *fmt, va_list ap)
{
    uint64_t rec[(sizeof(EventMessage) + MESSAGE_LEN_MAX + 8) / 8];
    EventMessage *e = (EventMessage *)(void *)rec;
    memset(rec, 0, sizeof rec);
    int n = vsnprintf(e->text, MESSAGE_LEN_MAX + 1, fmt, ap);
    e->pid = pid;
    if (n < 0) n = 0;
    if (n > (int)MESSAGE_LEN_MAX) n = MESSAGE_LEN_MAX;
    memset(e->text + n, 0, sizeof rec - sizeof *e - (size_t)n); /* no NUL on the wire: zero padding */
    e->h.type = EVENT_MESSAGE;
    e->h.size = (uint32_t)RECORD_PAD(sizeof *e + (size_t)n);
    e->time_ns = t;
    e->severity = (uint16_t)sev;
    e->code = (uint16_t)code;
    e->text_len = (uint32_t)n;
    insert(m, e);
}

static void insert_message(MacBackend *m, uint64_t t, Severity sev, MessageCode code, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vinsert_message(m, t, 0, sev, code, fmt, ap);
    va_end(ap);
}

/* A message about one process (EventMessage.pid). */
static void insert_message_pid(MacBackend *m, uint64_t t, uint32_t pid, Severity sev, MessageCode code,
                               const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vinsert_message(m, t, pid, sev, code, fmt, ap);
    va_end(ap);
}

/* ---------------------------------------------------------------- reading */

static void finish(MacBackend *m, StopReason reason, uint64_t t, int read_err);

/* Hand n kd_bufs to the decoder; end the capture when it says so. False when
 * it ended. The set-id check at an exec, of the target and of followed
 * children, is the decoder's (T1f: decode.h "Set-id"); here an exec of the
 * target only turns on the periodic backstop check (pump) for a launched
 * target whose exec the launch did not see complete. */
static bool feed(MacBackend *m, const KdBuf *ev, size_t n)
{
    if (!m->checks_on)
        for (size_t i = 0; i < n; i++)
            if ((ev[i].debugid & KDBG_EVENTID_MASK) == KD_EV_EXEC && (uint32_t)ev[i].arg1 == m->pid)
                m->checks_on = true; /* exec'd: the fork's own taint is gone */
    if (n) decode_batch(m->dec, ev, n, &m->sink);
    uint32_t why = decode_ended(m->dec); /* T1f: the target and followed children exited, or set-id */
    if (why) {
        finish(m, (StopReason)why, now_ns(m), 0);
        return false;
    }
    return true;
}

/* Read everything the kernel has now (pause, stop), ignoring the queue limit:
 * the drop policy in sink_emit applies. The capture may end in here (feed):
 * callers check m->state afterwards. */
static KdsResult drain(MacBackend *m)
{
    for (int i = 0; i < DRAIN_READS; i++) {
        size_t n = 0;
        KdsResult r = kds_read(&m->ks, m->rd, MAC_READ_CAP, &n);
        if (r != KDS_OK) return r;
        if (!feed(m, m->rd, n)) return KDS_OK;
        if (n < MAC_READ_CAP) break;
    }
    return KDS_OK;
}

/* End the capture: restore the trace state (unless taken), flush the decoder,
 * then the messages and EVENT_CAPTURE_STOPPED at the call time t. */
static void finish(MacBackend *m, StopReason reason, uint64_t t, int read_err)
{
    int rerr = 0;
    m->ks.failed_step = NULL; /* name the teardown step that fails, not an earlier one */
    if (reason == STOP_TAKEN) {
        kds_abandon(&m->ks);
    } else {
        rerr = kds_teardown(&m->ks);
    }
    decode_flush(m->dec, &m->sink);
    m->closing = true; /* from here on only the closing records: the reserve holds them */
    if (read_err)
        insert_message(m, t, SEVERITY_ERROR, MESSAGE_GENERIC, "reading the trace buffer failed (errno %d)", read_err);
    if (reason == STOP_TAKEN)
        insert_message(m, t, SEVERITY_WARNING, MESSAGE_SESSION_TAKEN,
                       "another tool took the system trace session; the capture has stopped");
    if (rerr)
        insert_message(m, t, SEVERITY_ERROR, MESSAGE_RESTORE_FAILED,
                       "the trace settings could not be restored (%s failed, errno %d); "
                       "another tracing tool may need restarting",
                       m->ks.failed_step ? m->ks.failed_step : "teardown", rerr);
    if (m->overflow)
        insert_message(m, t, SEVERITY_ERROR, MESSAGE_GENERIC, "the backend's event queue overflowed");
    if (reason == STOP_SETID && m->setid_backstop) /* the decoder sends its own at an exec */
        insert_message_pid(m, t, m->pid, SEVERITY_WARNING, MESSAGE_SETID_EXCLUDED,
                           "the target (pid %u) is no longer only yours (it ran a set-id program); nothing more "
                           "of it is shown and the capture has stopped",
                           m->pid);
    EventCaptureStopped e;
    memset(&e, 0, sizeof e);
    e.h.size = sizeof e;
    e.h.type = EVENT_CAPTURE_STOPPED;
    e.time_ns = t;
    e.reason = reason;
    insert(m, &e);
    m->state = MB_STOPPED;
    m->closing = false;
}

static void fail_read(MacBackend *m, KdsResult r, uint64_t t)
{
    if (r == KDS_TAKEN) {
        finish(m, STOP_TAKEN, t, 0);
        return;
    }
    finish(m, STOP_ERROR, t, m->ks.err ? m->ks.err : -1);
}

static void pump(MacBackend *m)
{
    if (m->state != MB_RUNNING && m->state != MB_PAUSED) return;
    uint64_t t = now_ns(m);
    if (m->overflow) {
        finish(m, STOP_ERROR, t, 0);
        return;
    }
    /* The target exited (exit watch): read what the kernel still has, its
     * last events and any exec of it, which the decoder checks while a
     * launched target is still unreaped. The backend never reaps a launched
     * target: the helper's connection does, after its SIGTERM on disconnect,
     * so that signal cannot reach a reused pid. The decoder ends
     * the capture when the target and every followed child have exited
     * (decode_ended, in feed). Without children to follow, or when its exit
     * record was lost, the watch ends it here. */
    if (m->exit_h >= 0 && m->proc->exited(m->exit_h)) {
        KdsResult r = drain(m);
        m->proc->unwatch(m->exit_h);
        m->exit_h = -1;
        m->checks_on = false; /* gone: nothing left to check */
        if (m->state != MB_RUNNING && m->state != MB_PAUSED) return;
        if (r != KDS_OK) { fail_read(m, r, t); return; }
        if (!(m->flags & CAPTURE_FOLLOW_CHILDREN)) {
            finish(m, STOP_TARGET_EXITED, t, 0);
            return;
        }
    }
    if (t >= m->next_check_ns) {
        m->next_check_ns = t + MAC_CHECK_NS;
        KdsResult r = kds_check(&m->ks);
        if (r == KDS_TAKEN) {
            finish(m, STOP_TAKEN, t, 0);
            return;
        }
        /* Backstop for an exec record lost in the kernel: the target must
         * still be the user's (gone: the exit watch sees it next time).
         * Nothing more is read: what the kernel holds may be the set-id
         * image's. */
        if (m->proc && m->checks_on && m->proc->belongs(m->pid, m->uid) == 0) {
            m->setid_backstop = true;
            finish(m, STOP_SETID, t, 0);
            return;
        }
    }
    for (int i = 0; i < PUMP_READS && queued(m) < READ_BELOW; i++) {
        size_t n = 0;
        KdsResult r = kds_read(&m->ks, m->rd, MAC_READ_CAP, &n);
        if (r != KDS_OK) {
            fail_read(m, r, t);
            return;
        }
        if (!feed(m, m->rd, n)) return;
        if (n < MAC_READ_CAP) break;
    }
}

/* ---------------------------------------------------------------- control */

static BackendStatus check_start(const MacBackend *m, const CaptureConfig *cfg, uint32_t pid)
{
    if (m->state != MB_NEW) return BACKEND_ERR_STATE;
    if (!cfg || cfg->rate_hz < RATE_HZ_MIN || cfg->rate_hz > RATE_HZ_MAX || (cfg->flags & ~(uint32_t)CAPTURE_FLAGS_ALL))
        return BACKEND_ERR_INVALID;
    if (pid == 0 || pid > 0x7fffffffu) return BACKEND_ERR_INVALID;
    return BACKEND_OK;
}

/* What follows EVENT_CAPTURE_STARTED directly, at its time (plan 4.6 "Order"):
 * the target's exec and, at attach, its threads. */
typedef void (*SeedFn)(MacBackend *m, uint64_t t, void *arg);

/* The kernel side and the decoder; no record yet. */
static BackendStatus start_trace(MacBackend *m, const CaptureConfig *cfg, uint32_t pid, CaptureMode mode)
{
    BackendStatus st = kds_start(&m->ks, (int32_t)pid, cfg->rate_hz, (cfg->flags & CAPTURE_WAIT_STACKS) != 0);
    if (st != BACKEND_OK) return st;

    m->pid = pid;
    m->rate_hz = cfg->rate_hz;
    m->flags = cfg->flags;
    if (m->ks.wait_refused) m->flags &= ~(uint32_t)CAPTURE_WAIT_STACKS;
    m->mode = mode;
    DecodeConfig dc;
    memset(&dc, 0, sizeof dc);
    dc.tb_numer = m->numer;
    dc.tb_denom = m->denom;
    dc.pid = pid;
    dc.flags = m->flags;
    dc.action_timer = KD_ACTION_TIMER;
    dc.action_wait = KD_ACTION_WAIT;
    dc.mode = mode;                        /* T1f: the set-id check of followed */
    dc.proc_info = m->sys->proc_info;      /* children; the uid follows with */
    dc.proc_ctx = m->sys->ctx;             /* decode_set_uid */
    if (m->sys->shared_cache && m->sys->shared_cache(m->sys->ctx, dc.cache_uuid, &dc.cache_size) != 0)
        dc.cache_size = 0; /* T1h: the length of a cache with our UUID; else unknown */
    m->dec = decode_create(&dc);
    if (!m->dec) {
        kds_teardown(&m->ks);
        return BACKEND_ERR_SYSTEM;
    }
    m->state = MB_RUNNING;
    return BACKEND_OK;
}

/* Undo start_trace before any record was polled (a failed launch or a refused
 * attach): the trace state is restored and the backend is new again. */
static void start_undo(MacBackend *m)
{
    kds_teardown(&m->ks);
    if (m->dec) decode_destroy(m->dec);
    m->dec = NULL;
    m->out_off = m->out_len = 0;
    m->last_ns = 0;
    m->dropped = m->dropped_ns = 0;
    m->out_paused = m->overflow = false;
    m->state = MB_NEW;
}

/* T1f: every thread that existed at KERN_KDENABLE, from KERN_KDTHRMAP (read
 * once; the kernel frees it), so the decoder knows the pid of threads that
 * were never seen created (wakers, the held launch child) and no longer
 * believes a kperf stack's pid. A launch announces the target's thread (the
 * held child's, ended at its exec); at attach the task port's list does. */
static void seed_thread_map(MacBackend *m, uint64_t t)
{
    KdBufInfo bi;
    if (!m->sys->kd_threadmap || m->sys->kd_getbuf(m->sys->ctx, &bi) != 0 || bi.nkdthreads <= 0) return;
    size_t cap = (size_t)bi.nkdthreads, n = 0;
    KdThreadMap *map = malloc(cap * sizeof *map); /* read once and freed here: not session data */
    if (!map) return;
    if (m->sys->kd_threadmap(m->sys->ctx, map, cap, &n) == 0 && n > 0) {
        for (size_t i = 0; i < n && i < cap; i++) {
            /* bsd/kern/kdebug.c _resolve_kernel_task: kernel threads are pid 1
             * with command "kernel_task" */
            bool kernel = strncmp(map[i].command, "kernel_task", sizeof map[i].command) == 0;
            uint32_t pid = kernel || map[i].valid <= 0 ? 0 : (uint32_t)map[i].valid;
            decode_seed_thread(m->dec, map[i].thread, pid, t,
                               m->mode == CAPTURE_LAUNCHED || !m->threads_listed ? &m->sink : NULL);
        }
        decode_seed_done(m->dec);
    }
    free(map);
}

/* T1f: the target's unique id, which the decoder's set-id check compares at
 * each exec (the stream gives it only with a NEWTHREAD of the target; an
 * attached target may have none). Unreadable: left unknown, so an exec of the
 * target then fails the check (fails closed). */
static void set_target_uniq(MacBackend *m)
{
    KdProcInfo pi;
    if (m->sys->proc_info && m->sys->proc_info(m->sys->ctx, (int32_t)m->pid, &pi) == 0)
        decode_set_target_uniq(m->dec, pi.uniqueid);
}

/* EVENT_CAPTURE_STARTED at t, the seed, then the start messages. */
static void start_events(MacBackend *m, uint64_t t, uint64_t wall, SeedFn seed, void *arg)
{
    uint32_t pid = m->pid;
    CaptureMode mode = (CaptureMode)m->mode;
    EventCaptureStarted e;
    memset(&e, 0, sizeof e);
    e.h.size = sizeof e;
    e.h.type = EVENT_CAPTURE_STARTED;
    e.time_ns = t;
    e.wall_ns = wall;
    e.pid = pid;
    e.rate_hz = m->rate_hz;
    e.mode = mode;
    e.flags = m->flags;
    insert(m, &e);
    if (seed) seed(m, t, arg);
    seed_thread_map(m, t); /* T1f */
    if (m->ks.held_before) {
        if (m->ks.holder_pid > 0)
            insert_message(m, t, SEVERITY_WARNING, MESSAGE_SESSION_IN_USE,
                           "another tool (pid %d) had the system trace session; the profiler took it over "
                           "and gives it back when the capture ends",
                           (int)m->ks.holder_pid);
        else
            insert_message(m, t, SEVERITY_WARNING, MESSAGE_SESSION_IN_USE,
                           "another tool had set up the system trace session; the profiler took it over "
                           "and gives it back when the capture ends");
    }
    if (m->ks.wait_refused)
        insert_message(m, t, SEVERITY_WARNING, MESSAGE_GENERIC,
                       "the kernel refused wait stacks; only on-CPU samples are taken");
    if (!m->ks.typefilter_ok)
        insert_message(m, t, SEVERITY_WARNING, MESSAGE_GENERIC,
                       "the kernel refused the event filter; every event class is traced, at a higher cost");
    m->next_check_ns = t + MAC_CHECK_NS;
}

BackendStatus mac_backend_start(Backend *b, const CaptureConfig *cfg, uint32_t pid, CaptureMode mode)
{
    MacBackend *m = (MacBackend *)b;
    BackendStatus st = check_start(m, cfg, pid);
    if (st == BACKEND_OK) st = start_trace(m, cfg, pid, mode);
    if (st != BACKEND_OK) return st;
    uint64_t wall = m->sys->wall_ns(m->sys->ctx);
    start_events(m, now_ns(m), wall, NULL, NULL);
    return BACKEND_OK;
}

void mac_backend_start_error(const Backend *b, const char **step, int *err, int *holder_pid)
{
    const MacBackend *m = (const MacBackend *)b;
    if (step) *step = m->ks.failed_step;
    if (err) *err = m->ks.err;
    if (holder_pid) *holder_pid = m->ks.holder_pid;
}

void backend_native_start_error(const Backend *b, char *buf, size_t cap)
{
    const char *step = NULL;
    int err = 0;
    mac_backend_start_error(b, &step, &err, NULL);
    buf[0] = 0;
    if (step && err) snprintf(buf, cap, "%s failed: errno %d (%s)", step, err, strerror(err));
}

void mac_backend_set_buffer_events(Backend *b, int n)
{
    ((MacBackend *)b)->ks.buf_events_req = n > 0 ? n : 0;
}

void mac_backend_set_proc(Backend *b, const MacProc *proc)
{
    ((MacBackend *)b)->proc = proc;
}

/* ------------------------------------------------------- launch, attach */

static void insert_exec(MacBackend *m, uint64_t t, const char *path)
{
    uint64_t rec[(sizeof(EventProcessExec) + PATH_LEN_MAX + 8) / 8];
    EventProcessExec *e = (EventProcessExec *)(void *)rec;
    memset(rec, 0, sizeof rec);
    size_t n = strlen(path);
    if (n > PATH_LEN_MAX) n = PATH_LEN_MAX;
    memcpy(e->path, path, n);
    e->h.type = EVENT_PROCESS_EXEC;
    e->h.size = (uint32_t)RECORD_PAD(sizeof *e + n);
    e->time_ns = t;
    e->pid = m->pid;
    e->path_len = (uint32_t)n;
    insert(m, e);
}

typedef struct {
    MacBackend *m;
    uint64_t    t;
} SeedCtx;

static void seed_thread(void *arg, uint64_t tid, const char *name)
{
    SeedCtx *c = arg;
    EventThreadCreated e;
    memset(&e, 0, sizeof e);
    e.h.size = sizeof e;
    e.h.type = EVENT_THREAD_CREATED;
    e.time_ns = c->t;
    e.tid = tid;
    e.pid = c->m->pid;
    insert(c->m, &e);
    decode_seed_thread(c->m->dec, tid, c->m->pid, c->t, NULL); /* T1f: its pid is the kernel's, not guessed */
    size_t n = 0;
    while (n < THREAD_NAME_MAX && name[n]) n++;
    if (n == 0) return;
    uint64_t rec[(sizeof(EventThreadNamed) + THREAD_NAME_MAX + 8) / 8];
    EventThreadNamed *nm = (EventThreadNamed *)(void *)rec;
    memset(rec, 0, sizeof rec);
    memcpy(nm->name, name, n);
    nm->h.type = EVENT_THREAD_NAMED;
    nm->h.size = (uint32_t)RECORD_PAD(sizeof *nm + n);
    nm->time_ns = c->t;
    nm->tid = tid;
    nm->pid = c->m->pid;
    nm->name_len = (uint32_t)n;
    insert(c->m, nm);
}

/* T1h: one module from the task's dyld image list (kd_sys.h images); the
 * decoder notes it (dyld_note) as it inserts it. */
static void seed_module(void *arg, const RecordHeader *rec)
{
    insert((MacBackend *)arg, rec);
}

/* Launch: the target's exec path (arg). Its threads all appear in the stream. */
static void seed_launch(MacBackend *m, uint64_t t, void *arg)
{
    insert_exec(m, t, arg);
}

/* Attach: exec path, then the threads from the task port, or
 * MESSAGE_NO_INSPECTION when it is refused (plan 5.4.4). T1h adds the modules
 * here (the dyld image list, from the task port as well). */
static void seed_attach(MacBackend *m, uint64_t t, void *arg)
{
    (void)arg;
    char path[PATH_LEN_MAX + 1];
    if (m->proc->exec_path(m->pid, path, sizeof path) != 0) path[0] = 0;
    insert_exec(m, t, path);
    if (m->sys->images) /* T1h: the modules in load order; a refused task port fails threads too */
        m->sys->images(m->sys->ctx, (int32_t)m->pid, t, seed_module, m);
    SeedCtx c = { m, t };
    int e = m->proc->threads(m->pid, seed_thread, &c);
    m->threads_listed = e == 0; /* else the thread map announces them, unnamed */
    if (e == 0) decode_seed_done(m->dec); /* T1f: every target thread is known: no pid guesses */
    if (e)
        insert_message_pid(m, t, m->pid, SEVERITY_WARNING, MESSAGE_NO_INSPECTION,
                           "the target (pid %u) does not allow inspection (errno %d): its threads and modules "
                           "are known only as they appear in the trace",
                           m->pid, e);
}

static BackendStatus launch_status(int stage, int err)
{
    if (err == EINVAL) return BACKEND_ERR_INVALID;
    if (stage == MAC_STAGE_IDS) return BACKEND_ERR_PERMISSION;
    if (stage == MAC_STAGE_CHDIR || stage == MAC_STAGE_EXEC) return BACKEND_ERR_LAUNCH;
    return BACKEND_ERR_SYSTEM;
}

/* Fork the target held as the user, set up tracing of its pid, then release
 * it, so sampling runs before its first instruction (plan 3.1). */
static BackendStatus mac_launch(Backend *b, const CaptureConfig *cfg, const LaunchSpec *spec, uint32_t *pid)
{
    MacBackend *m = (MacBackend *)b;
    if (pid) *pid = 0;
    if (!m->proc) return BACKEND_ERR_UNSUPPORTED;
    BackendStatus st = check_start(m, cfg, 1);
    if (st != BACKEND_OK) return st;
    if (!spec || !spec->path || !spec->path[0] || !spec->cwd || !spec->cwd[0] || !spec->argv || !spec->envp)
        return BACKEND_ERR_INVALID;
    if (spec->uid == 0 || spec->gid == 0) return BACKEND_ERR_PERMISSION; /* never root */

    MacHeld h;
    int stage = 0;
    int e = m->proc->spawn_held(spec, &h, &stage);
    if (e) return launch_status(stage, e);
    uint32_t tp = (uint32_t)h.pid;
    int wh = -1;
    e = m->proc->watch(tp, &wh);
    if (e) {
        m->proc->discard(&h);
        return BACKEND_ERR_SYSTEM;
    }
    st = start_trace(m, cfg, tp, CAPTURE_LAUNCHED);
    if (st != BACKEND_OK) {
        m->proc->unwatch(wh);
        m->proc->discard(&h);
        return st;
    }
    uint64_t wall = m->sys->wall_ns(m->sys->ctx);
    uint64_t t = now_ns(m); /* tracing runs: the capture starts here, before the target's exec */
    e = m->proc->release(&h, &stage);
    if (e) {
        start_undo(m);
        m->proc->unwatch(wh);
        m->proc->discard(&h); /* reaped already when its execve failed */
        return launch_status(stage, e);
    }
    m->uid = spec->uid;
    decode_set_uid(m->dec, m->uid); /* T1f */
    set_target_uniq(m);             /* T1f */
    m->exit_h = wh;
    /* Exec'd: the fork's taint (its own setuid) is gone, so the periodic check
     * may run. Still in execve: the exec record turns it on (feed). */
    m->checks_on = stage == MAC_STAGE_EXEC;
    char path[PATH_LEN_MAX + 1];
    if (stage != MAC_STAGE_EXEC || m->proc->exec_path(tp, path, sizeof path) != 0) {
        strncpy(path, spec->path, PATH_LEN_MAX);
        path[PATH_LEN_MAX] = 0;
    }
    start_events(m, t, wall, seed_launch, path);
    if (pid) *pid = tp;
    return BACKEND_OK;
}

/* Trace an existing process. The helper checked that it belongs to the user
 * and checks again when this returns (pid reuse); here the process found
 * after tracing is set up must be consistent with that: untainted, with all
 * three uids equal, and its real uid becomes the one later checks hold it to. */
static BackendStatus mac_attach(Backend *b, const CaptureConfig *cfg, uint32_t pid)
{
    MacBackend *m = (MacBackend *)b;
    if (!m->proc) return mac_backend_start(b, cfg, pid, CAPTURE_ATTACHED); /* T1d tests, selfcheck */
    BackendStatus st = check_start(m, cfg, pid);
    if (st != BACKEND_OK) return st;
    int wh = -1;
    int e = m->proc->watch(pid, &wh);
    if (e) return e == ESRCH ? BACKEND_ERR_NO_PROCESS : e == EPERM ? BACKEND_ERR_PERMISSION : BACKEND_ERR_SYSTEM;
    st = start_trace(m, cfg, pid, CAPTURE_ATTACHED);
    if (st != BACKEND_OK) {
        m->proc->unwatch(wh);
        return st;
    }
    uint32_t ruid = 0;
    int oe = m->proc->owner(pid, &ruid);
    bool gone = oe == ESRCH || m->proc->exited(wh);
    if (gone || oe != 0 || ruid == 0 || m->proc->belongs(pid, ruid) != 1) {
        start_undo(m);
        m->proc->unwatch(wh);
        return gone ? BACKEND_ERR_NO_PROCESS : BACKEND_ERR_PERMISSION;
    }
    m->uid = ruid;
    decode_set_uid(m->dec, m->uid); /* T1f */
    set_target_uniq(m);             /* T1f */
    m->exit_h = wh;
    m->checks_on = true;
    uint64_t wall = m->sys->wall_ns(m->sys->ctx);
    start_events(m, now_ns(m), wall, seed_attach, NULL);
    return BACKEND_OK;
}

static BackendStatus mac_pause(Backend *b)
{
    MacBackend *m = (MacBackend *)b;
    if (m->state != MB_RUNNING) return BACKEND_ERR_STATE;
    BackendStatus st = kds_sampling(&m->ks, false);
    if (st != BACKEND_OK) return st;
    uint64_t t = now_ns(m); /* every sample is timed before this */
    KdsResult r = drain(m);
    if (m->state == MB_STOPPED) return BACKEND_OK; /* ended in the drain (set-id exec) */
    if (r != KDS_OK) {
        fail_read(m, r, t);
        return BACKEND_OK;
    }
    m->state = MB_PAUSED;
    insert_state(m, t);
    return BACKEND_OK;
}

static BackendStatus mac_resume(Backend *b)
{
    MacBackend *m = (MacBackend *)b;
    if (m->state != MB_PAUSED) return BACKEND_ERR_STATE;
    uint64_t t = now_ns(m); /* every sample is timed after this */
    BackendStatus st = kds_sampling(&m->ks, true);
    if (st != BACKEND_OK) return st;
    KdsResult r = drain(m);
    if (m->state == MB_STOPPED) return BACKEND_OK;
    if (r != KDS_OK) {
        fail_read(m, r, t);
        return BACKEND_OK;
    }
    m->state = MB_RUNNING;
    insert_state(m, t);
    return BACKEND_OK;
}

static BackendStatus mac_set_rate(Backend *b, uint32_t rate_hz)
{
    MacBackend *m = (MacBackend *)b;
    if (m->state != MB_RUNNING && m->state != MB_PAUSED) return BACKEND_ERR_STATE;
    if (rate_hz < RATE_HZ_MIN || rate_hz > RATE_HZ_MAX) return BACKEND_ERR_INVALID;
    BackendStatus st = kds_set_rate(&m->ks, rate_hz);
    /* The period may be set while sampling could not be turned back on: then the
     * capture is paused at the new rate, so that resume can try again. */
    bool stalled = st != BACKEND_OK && m->ks.rate_hz == rate_hz && m->state == MB_RUNNING && !m->ks.sampling;
    if (st != BACKEND_OK && !stalled) return st;
    m->rate_hz = rate_hz;
    uint64_t t = now_ns(m);
    KdsResult r = drain(m);
    if (m->state == MB_STOPPED) return st;
    if (r != KDS_OK) {
        fail_read(m, r, t);
        return st;
    }
    if (stalled) {
        m->state = MB_PAUSED;
        insert_state(m, t);
        insert_message(m, t, SEVERITY_WARNING, MESSAGE_GENERIC,
                       "the new rate is set but sampling could not be restarted (errno %d); the capture is "
                       "paused, resume to try again", m->ks.err);
        return st;
    }
    insert_state(m, t);
    return BACKEND_OK;
}

static BackendStatus mac_stop(Backend *b)
{
    MacBackend *m = (MacBackend *)b;
    if (m->state == MB_NEW) {
        m->state = MB_ENDED; /* nothing was started, nothing to send */
        return BACKEND_OK;
    }
    if (m->state != MB_RUNNING && m->state != MB_PAUSED) return BACKEND_OK;
    kds_sampling(&m->ks, false);
    uint64_t t = now_ns(m);
    KdsResult r = drain(m);
    if (m->state == MB_STOPPED) return BACKEND_OK;
    if (r != KDS_OK) {
        fail_read(m, r, t);
        return BACKEND_OK;
    }
    finish(m, STOP_REQUESTED, t, 0);
    return BACKEND_OK;
}

static BackendStatus mac_poll(Backend *b, void *buf, size_t cap, size_t *len, uint32_t timeout_ms)
{
    MacBackend *m = (MacBackend *)b;
    *len = 0;
    if (!buf || cap < RECORD_SIZE_MAX) return BACKEND_ERR_INVALID;
    uint32_t waited = 0;
    for (;;) {
        if (m->state == MB_ENDED) return BACKEND_END;
        pump(m);
        uint8_t *dst = buf;
        size_t w = 0;
        while (m->out_off < m->out_len) {
            RecordHeader h;
            memcpy(&h, m->out + m->out_off, sizeof h);
            if (w + h.size > cap) break;
            memcpy(dst + w, m->out + m->out_off, h.size);
            w += h.size;
            m->out_off += h.size;
        }
        if (m->out_off == m->out_len) m->out_off = m->out_len = 0;
        else if (m->out_off > MAC_OUT_CAP / 2) compact(m);
        if (w) {
            *len = w;
            return BACKEND_OK;
        }
        if (m->state == MB_STOPPED || m->state == MB_NEW) {
            if (m->state == MB_STOPPED) m->state = MB_ENDED;
            return m->state == MB_ENDED ? BACKEND_END : BACKEND_OK;
        }
        if (waited >= timeout_ms) return BACKEND_OK;
        uint32_t step = timeout_ms - waited < 5 ? timeout_ms - waited : 5;
        m->sys->sleep_ms(m->sys->ctx, step);
        waited += step;
    }
}

static void mac_destroy(Backend *b)
{
    MacBackend *m = (MacBackend *)b;
    if (m->state == MB_RUNNING || m->state == MB_PAUSED) mac_stop(b);
    kds_teardown(&m->ks); /* no-op unless a failure left it configured */
    if (m->dec) decode_destroy(m->dec);
    /* A launched target is left unreaped: it belongs to the helper's
     * connection, which SIGTERMs it on disconnect and then reaps it (plan 4.6
     * "Disconnect"); until then the zombie keeps its pid from reuse. */
    if (m->proc && m->exit_h >= 0) m->proc->unwatch(m->exit_h);
    free(m->rd);
    free(m->out);
    free(m);
}

static const BackendOps mac_ops = {
    "macos", mac_launch, mac_attach, mac_pause, mac_resume, mac_set_rate, mac_stop, mac_poll, mac_destroy,
};

Backend *mac_backend_create(const KdSys *sys, BackendStatus *status)
{
    MacBackend *m = calloc(1, sizeof *m);
    if (m) {
        m->out = malloc(MAC_OUT_CAP);
        m->rd = malloc((size_t)MAC_READ_CAP * sizeof *m->rd);
    }
    if (!m || !m->out || !m->rd) {
        if (m) { free(m->out); free(m->rd); free(m); }
        if (status) *status = BACKEND_ERR_SYSTEM;
        return NULL;
    }
    m->base.ops = &mac_ops;
    m->sys = sys;
    kds_init(&m->ks, sys);
    sys->timebase(sys->ctx, &m->numer, &m->denom);
    if (m->numer == 0 || m->denom == 0) m->numer = m->denom = 1;
    m->sink.emit = sink_emit;
    m->sink.ctx = m;
    m->exit_h = -1; /* no process layer until mac_backend_set_proc */
    if (status) *status = BACKEND_OK;
    return &m->base;
}
