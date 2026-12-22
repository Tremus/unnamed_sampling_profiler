/* Windows capture backend: the Backend state machine,
 * the poll loop and the output queue over the ETW session (etw_session.c),
 * the decoder (decode.c) and the process side (win_proc.c). See
 * windows_backend.h. No windows.h: every system call is behind EtwSys or
 * win_proc.h. The shape is src/capture/macos/macos_backend.c's. */
#include "capture/windows/windows_backend.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/arena.h"
#include "base/os_user.h"
#include "capture/windows/win_proc.h"

#define READ_BELOW (WIN_OUT_CAP / 4)     /* drain the ring only while the queue is under this */
#define DROP_ABOVE (WIN_OUT_CAP / 4 * 3) /* samples, switches, wake-ups are dropped above this */

typedef enum { WB_NEW = 0, WB_RUNNING, WB_PAUSED, WB_STOPPED, WB_ENDED } WbState;

typedef struct {
    Backend       base;
    const EtwSys *sys;
    EtwSession    es;
    EtwDecoder   *dec;
    EtwDecodeSink sink;
    EtwDecodeStats last_stats;   /* kept from the decoder at destroy time */
    WbState       state;
    uint32_t      pid, rate_hz, flags, mode;
    uint64_t      qpc_freq;
    FILE         *log;
    EtwDeviceMap  devices;
    WinBelongsCtx bctx;

    /* output queue: records from out_off to out_len */
    Arena    out_arena;
    uint8_t *out;
    size_t   out_off, out_len;
    uint64_t last_ns;
    uint64_t dropped, dropped_ns;
    bool     overflow;   /* a record that must not be dropped did not fit */
    bool     closing;    /* finish is queuing the closing records: the reserve is open */
    bool     refused_said; /* the pause-refused warning went out */

    /* process side: a launched target (held) or an attached one (target) */
    WinHeld      held;
    WinTarget    target;
    WinProcError perr;
    intptr_t     watch;        /* the target's process handle (one of the two above), 0 when none */
    uint64_t     exit_seen_ns; /* mono time the handle was first seen signalled */
    uint32_t     user_integrity;
    bool         launching;    /* the last start was a launch (start_error's elevated hint) */
    uint64_t     create_ns, to_resume_ns;
} WinBackend;

/* ------------------------------------------------------------------ log */

static void wlog(const WinBackend *m, const char *fmt, ...)
{
    if (!m->log) return;
    va_list ap;
    va_start(ap, fmt);
    fputs("etw backend: ", m->log);
    vfprintf(m->log, fmt, ap);
    fputc('\n', m->log);
    fflush(m->log);
    va_end(ap);
}

/* The session's steps: only the ones with something to say (an error, the
 * interval read-back, a stale session stopped), so a capture logs a few lines. */
static void step_log(void *ctx, const char *step, uint32_t err, const char *detail)
{
    const WinBackend *m = ctx;
    if (!err && !detail) return;
    if (err) wlog(m, "%s: error %u%s%s", step, err, detail ? ": " : "", detail ? detail : "");
    else wlog(m, "%s: %s", step, detail);
}

static void log_stats(const WinBackend *m, const EtwDecodeStats *s)
{
    if (!m->log) return;
#define U(x) (unsigned long long)(x)
    wlog(m, "decoder: %llu records, %llu out; samples %llu on-cpu, %llu wait (%llu unknown); switches %llu, "
            "wake-ups %llu (%llu in interrupt, %llu waker unknown)",
         U(s->records), U(s->emitted), U(s->samples_on_cpu), U(s->samples_wait), U(s->waits_unknown),
         U(s->switches), U(s->wakeups), U(s->wakeups_in_interrupt), U(s->wakers_unknown));
    wlog(m, "decoder: lost stacks %llu (stream %llu, quiet %llu, thread end %llu, full %llu, flush %llu, "
            "skipped %llu); stacks two-part %llu, shared %llu, truncated %llu, orphaned %llu; max user lag %.1f ms",
         U(s->lost_stacks), U(s->lost_stacks_stream), U(s->lost_stacks_quiet), U(s->lost_stacks_exit),
         U(s->lost_stacks_full), U(s->lost_stacks_flush), U(s->lost_stacks_skipped), U(s->stacks_two_part),
         U(s->stacks_shared), U(s->stacks_truncated), U(s->stacks_orphaned), (double)s->max_user_lag_ns / 1e6);
    wlog(m, "decoder: step-back loss records %llu, attach seeds from an End or UnLoad %llu, lost stacks not sent "
            "in a pause %llu, children gone before their check %llu",
         U(s->step_losses), U(s->seeded_from_end), U(s->lost_stacks_paused), U(s->children_gone));
    wlog(m, "decoder: children excluded %llu, wow64 skipped %llu, execs without path %llu; proc loads short %llu "
            "(stream %llu, quiet %llu, exit %llu, full %llu, flush %llu); pending kept %llu, forced %llu, "
            "dcstart dup %llu",
         U(s->children_excluded), U(s->wow64_skipped), U(s->execs_no_path), U(s->proc_loads_short),
         U(s->proc_loads_short_stream), U(s->proc_loads_short_quiet), U(s->proc_loads_short_exit),
         U(s->proc_loads_short_full), U(s->proc_loads_short_flush), U(s->pending_kept), U(s->pending_forced),
         U(s->dcstart_dup));
    wlog(m, "decoder: records out of order %llu (max %.3f ms), output raised after an early insert %llu (max %.3f "
            "ms); dropped in a pause by own time %llu on-CPU samples, %llu wait samples, %llu switches and "
            "wake-ups, by output order %llu; "
            "bad layout %llu, inserts forced %llu, dropped %llu; "
            "counter losses %llu, RT_LostEvent records %llu; processes %llu created, %llu exited; threads %llu, "
            "%llu exited, %llu named; modules %llu, %llu unloaded",
         U(s->steps_back), (double)s->max_step_back_ns / 1e6, U(s->emit_steps_back),
         (double)s->max_emit_step_back_ns / 1e6, U(s->samples_paused), U(s->waits_paused), U(s->events_paused),
         U(s->paused_by_order),
         U(s->bad_layout), U(s->inserts_forced),

         U(s->inserts_dropped), U(s->counter_losses), U(s->rt_lost_records), U(s->processes_created),
         U(s->process_exits), U(s->threads_created), U(s->threads_exited), U(s->threads_named),
         U(s->modules_loaded), U(s->modules_unloaded));
    if (m->bctx.checked)
        wlog(m, "children: %u checked, %u passed, %u gone, %u time mismatch, %u parent mismatch, %u token refused; "
                "largest creation-time difference %.3f ms",
             m->bctx.checked, m->bctx.passed, m->bctx.gone, m->bctx.time_mismatch, m->bctx.parent_mismatch,
             m->bctx.token_refused, (double)m->bctx.max_diff_ns / 1e6);
    wlog(m, "session: ring %llu records, peak %llu bytes, %llu waits, %llu dropped; events lost %llu, real-time "
            "buffers lost %llu, log buffers lost %llu; buffers of %u KB: %u (%u free), at most %u",
         U(m->es.ring_records), U(m->es.ring_peak), U(m->es.ring_waits), U(m->es.ring_dropped),
         U(m->es.counters.events_lost), U(m->es.counters.rt_buffers_lost), U(m->es.counters.log_buffers_lost),
         m->es.counters.buffer_kb, m->es.counters.buffers, m->es.counters.free_buffers, m->es.counters.max_buffers);
#undef U
}

/* ------------------------------------------------------------ clock */

static uint64_t qpc_ns(const WinBackend *m, uint64_t qpc) { return etw_qpc_to_ns(qpc, m->qpc_freq); }
static uint64_t now_ns(const WinBackend *m) { return qpc_ns(m, m->sys->qpc(m->sys->ctx)); }
static uint64_t mono_ns(const WinBackend *m) { return m->sys->mono_ns(m->sys->ctx); }

/* ------------------------------------------------------------ output queue */

static bool droppable(uint16_t type)
{
    return type == EVENT_SAMPLE || type == EVENT_CONTEXT_SWITCH || type == EVENT_WAKEUP;
}

static void compact(WinBackend *m)
{
    if (m->out_off == 0) return;
    memmove(m->out, m->out + m->out_off, m->out_len - m->out_off);
    m->out_len -= m->out_off;
    m->out_off = 0;
}

static size_t queued(const WinBackend *m) { return m->out_len - m->out_off; }

static void put(WinBackend *m, const void *rec, size_t size)
{
    uint8_t *p = m->out + m->out_len;
    memcpy(p, rec, size);
    uint64_t t;
    memcpy(&t, p + sizeof(RecordHeader), 8);
    if (t < m->last_ns) { t = m->last_ns; memcpy(p + sizeof(RecordHeader), &t, 8); }
    m->last_ns = t;
    m->out_len += size;
}

/* The decoder's sink: every record reaches the queue through here. Pause is
 * the decoder's (by timestamp), so nothing is filtered here. */
static void sink_emit(void *ctx, const RecordHeader *rec)
{
    WinBackend *m = ctx;
    if (rec->size < sizeof(RecordHeader) + 8 || rec->size > RECORD_SIZE_MAX || rec->size % RECORD_ALIGN) return;
    bool drop = droppable(rec->type);
    uint64_t t;
    memcpy(&t, (const uint8_t *)rec + sizeof(RecordHeader), 8);
    /* Only the closing records may use the reserve, so EVENT_CAPTURE_STOPPED
     * always fits. */
    size_t limit = m->closing ? WIN_OUT_CAP : WIN_OUT_CAP - WIN_OUT_RESERVE;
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

static void insert(WinBackend *m, const void *rec)
{
    etw_decode_insert(m->dec, rec, &m->sink);
}

static void insert_state(WinBackend *m, uint64_t t)
{
    EventCaptureState e;
    memset(&e, 0, sizeof e);
    e.h.size = sizeof e;
    e.h.type = EVENT_CAPTURE_STATE;
    e.time_ns = t;
    e.state = m->state == WB_PAUSED ? CAPTURE_PAUSED : CAPTURE_RUNNING;
    e.rate_hz = m->rate_hz;
    insert(m, &e);
}

static void insert_message(WinBackend *m, uint64_t t, Severity sev, MessageCode code, const char *fmt, ...)
{
    uint64_t rec[(sizeof(EventMessage) + MESSAGE_LEN_MAX + 8) / 8];
    EventMessage *e = (EventMessage *)(void *)rec;
    memset(rec, 0, sizeof rec);
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(e->text, MESSAGE_LEN_MAX + 1, fmt, ap);
    va_end(ap);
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

/* EVENT_CAPTURE_STARTED and the target's exec, both at the capture start
 * (QPC before StartTraceW), before any record is decoded (decode.h). */
static void insert_start(WinBackend *m, const char *path)
{
    uint64_t t0 = qpc_ns(m, m->es.start_qpc);
    /* wall_ns is the same instant as time_ns: the wall clock now, less the
     * time since the start. */
    uint64_t qn = now_ns(m), wall = m->sys->wall_ns(m->sys->ctx);
    uint64_t back = qn > t0 ? qn - t0 : 0;
    EventCaptureStarted e;
    memset(&e, 0, sizeof e);
    e.h.size = sizeof e;
    e.h.type = EVENT_CAPTURE_STARTED;
    e.time_ns = t0;
    e.wall_ns = wall > back ? wall - back : wall;
    e.pid = m->pid;
    e.rate_hz = m->rate_hz;
    e.mode = m->mode;
    e.flags = m->flags;
    insert(m, &e);

    uint64_t rec[(sizeof(EventProcessExec) + PATH_LEN_MAX + 8) / 8];
    EventProcessExec *x = (EventProcessExec *)(void *)rec;
    memset(rec, 0, sizeof rec);
    size_t n = path ? strlen(path) : 0;
    if (n > PATH_LEN_MAX) n = PATH_LEN_MAX;
    if (n) memcpy(x->path, path, n);
    x->h.type = EVENT_PROCESS_EXEC;
    x->h.size = (uint32_t)RECORD_PAD(sizeof *x + n);
    x->time_ns = t0;
    x->pid = m->pid;
    x->path_len = (uint32_t)n;
    insert(m, x);
}

/* ---------------------------------------------------------------- reading */

static void on_record(void *arg, const EtwRecord *rec)
{
    WinBackend *m = arg;
    etw_decode_record(m->dec, rec, &m->sink);
}

/* Hand ring records to the decoder: while the queue is under READ_BELOW, or
 * everything there now when all is set (finish). True when the ring was
 * emptied (the last call took less than a batch). */
static bool drain(WinBackend *m, bool all)
{
    for (uint32_t i = 0; all || (i < WIN_DRAIN_CALLS && queued(m) < READ_BELOW); i++) {
        size_t n = etw_session_drain(&m->es, on_record, m, WIN_DRAIN_BATCH);
        if (n < WIN_DRAIN_BATCH) return true;
    }
    return false;
}

/* End the capture: stop the session (final counters, interval restored),
 * deliver what ProcessTrace still has, tear down, flush the decoder, then the
 * messages and EVENT_CAPTURE_STOPPED at the call time t. */
static void finish(WinBackend *m, StopReason reason, uint64_t t, const char *why)
{
    const char *fs = NULL;
    m->es.failed_step = NULL; /* name the stop step that fails, not an earlier one */
    uint32_t serr = etw_session_stop_trace(&m->es, NULL);
    if (serr) fs = m->es.failed_step;
    uint64_t t0 = mono_ns(m);
    bool ended = false;
    for (;;) {
        uint32_t run = 0;
        ended = etw_session_consumer_finished(&m->es, &run);
        drain(m, true);
        if (ended) break;
        if (mono_ns(m) - t0 > (uint64_t)WIN_STOP_DRAIN_MS * 1000000ull) break;
        m->sys->sleep_ms(m->sys->ctx, 2);
    }
    if (!ended) wlog(m, "ProcessTrace did not return within %u ms of the stop: the rest is dropped", WIN_STOP_DRAIN_MS);
    etw_decode_counters(m->dec, m->sys->qpc(m->sys->ctx), &m->es.counters, &m->sink);
    m->es.failed_step = NULL;
    uint32_t terr = etw_session_teardown(&m->es);
    if (terr && !fs) fs = m->es.failed_step;
    etw_decode_flush(m->dec, &m->sink);
    m->closing = true; /* from here on only the closing records: the reserve holds them */
    if (why) insert_message(m, t, SEVERITY_ERROR, MESSAGE_GENERIC, "%s", why);
    if (reason == STOP_TAKEN)
        insert_message(m, t, SEVERITY_WARNING, MESSAGE_SESSION_TAKEN,
                       "the trace session was stopped by another tool; the capture has stopped");
    if (serr || terr) {
        uint32_t e = serr ? serr : terr;
        insert_message(m, t, SEVERITY_ERROR, MESSAGE_RESTORE_FAILED,
                       "the trace settings could not be restored (%s failed, error %u); the helper retries when it "
                       "exits", fs ? fs : "teardown", e);
        wlog(m, "restore: %s failed, error %u", fs ? fs : "teardown", e);
    }
    if (m->overflow)
        insert_message(m, t, SEVERITY_ERROR, MESSAGE_GENERIC, "the backend's event queue overflowed");
    if (!ended) {
        /* Teardown dropped what the ring still held and what came after:
         * a loss of unknown size at the end. */
        EventLost l;
        memset(&l, 0, sizeof l);
        l.h.size = sizeof l;
        l.h.type = EVENT_LOST;
        l.time_ns = t;
        l.cpu = UINT32_MAX;
        l.flags = LOST_IN_HELPER;
        insert(m, &l);
    }
    EventCaptureStopped e;
    memset(&e, 0, sizeof e);
    e.h.size = sizeof e;
    e.h.type = EVENT_CAPTURE_STOPPED;
    e.time_ns = t;
    e.reason = reason;
    insert(m, &e);
    m->state = WB_STOPPED;
    m->closing = false;
    etw_decode_stats(m->dec, &m->last_stats);
    wlog(m, "capture of pid %u stopped (reason %u)", m->pid, (unsigned)reason);
    log_stats(m, &m->last_stats);
}

static void pump(WinBackend *m)
{
    if (m->state != WB_RUNNING && m->state != WB_PAUSED) return;
    uint64_t t = now_ns(m), mono = mono_ns(m);
    if (m->overflow) {
        finish(m, STOP_ERROR, t, NULL);
        return;
    }
    /* Seen before the drain: every record of the target is then already in
     * ETW's buffers, at most FlushTimer away. */
    if (m->watch && !m->exit_seen_ns && win_proc_exited(m->watch, NULL)) m->exit_seen_ns = mono ? mono : 1;
    uint32_t run_err = 0;
    bool consumer_done = etw_session_consumer_finished(&m->es, &run_err);
    bool caught_up = drain(m, consumer_done) && queued(m) < READ_BELOW;
    /* The exit fallback's clock runs only while nothing is backed up: a
     * backlog may still hold the target's last records and its Process/End. */
    if (m->exit_seen_ns && !caught_up) m->exit_seen_ns = mono ? mono : 1;
    etw_decode_tick(m->dec, mono, &m->sink);
    uint64_t inc = 0;
    uint32_t qe = etw_session_query(&m->es, &inc);
    if (qe == 0) etw_decode_counters(m->dec, m->sys->qpc(m->sys->ctx), &m->es.counters, &m->sink);
    uint32_t why = etw_decode_ended(m->dec);
    if (why) {
        finish(m, (StopReason)why, t, NULL);
        return;
    }
    if (consumer_done || qe == ETW_ERR_NOT_FOUND) {
        /* The session ended under us: stopped by another tool (ProcessTrace
         * returned 0, or the query no longer finds it), or the consumer
         * failed. */
        if (consumer_done && run_err != 0 && qe != ETW_ERR_NOT_FOUND) {
            char line[96];
            snprintf(line, sizeof line, "reading the trace session failed (ProcessTrace error %u)", run_err);
            finish(m, STOP_ERROR, t, line);
        } else {
            finish(m, STOP_TAKEN, t, NULL);
        }
        return;
    }
    if (m->exit_seen_ns && !(m->flags & CAPTURE_FOLLOW_CHILDREN) && mono - m->exit_seen_ns >= WIN_EXIT_GRACE_NS) {
        uint32_t code = 0;
        win_proc_exited(m->watch, &code);
        wlog(m, "the target (pid %u) ended (code %u) but its Process/End was not decoded within %llu ms of the "
                "stream catching up: stopping", m->pid, code, (unsigned long long)(WIN_EXIT_GRACE_NS / 1000000ull));
        EventProcessExited x;
        memset(&x, 0, sizeof x);
        x.h.size = sizeof x;
        x.h.type = EVENT_PROCESS_EXITED;
        x.time_ns = t;
        x.pid = m->pid;
        x.status = (int32_t)code;
        x.flags = EXIT_STATUS_KNOWN;
        insert(m, &x);
        finish(m, STOP_TARGET_EXITED, t, NULL);
    }
}

/* ---------------------------------------------------------------- control */

static BackendStatus check_start(const WinBackend *m, const CaptureConfig *cfg)
{
    if (m->state != WB_NEW || m->es.configured) return BACKEND_ERR_STATE;
    if (!cfg || cfg->rate_hz < RATE_HZ_MIN || cfg->rate_hz > RATE_HZ_MAX || (cfg->flags & ~(uint32_t)CAPTURE_FLAGS_ALL))
        return BACKEND_ERR_INVALID;
    return BACKEND_OK;
}

static uint32_t attach_image_tds(void *ctx, uint32_t pid, uint64_t base)
{
    (void)ctx;
    return win_proc_image_tds(pid, base);
}

/* The session and the decoder; no record yet. dec_pid 0 in a launch (the pid
 * comes by set_target). Children are checked with cfg->user when it is set,
 * else excluded. */
static BackendStatus start_trace(WinBackend *m, const CaptureConfig *cfg, uint32_t dec_pid, CaptureMode mode)
{
    BackendStatus st = etw_session_start(&m->es, cfg->rate_hz, (cfg->flags & CAPTURE_WAIT_STACKS) != 0);
    if (st != BACKEND_OK) return st;
    m->rate_hz = m->es.rate_hz; /* clamped to 8192 above it */
    m->flags = cfg->flags;
    m->mode = mode;
    memset(&m->devices, 0, sizeof m->devices);
    if (m->sys->devices && m->sys->devices(m->sys->ctx, &m->devices) != 0) memset(&m->devices, 0, sizeof m->devices);
    EtwDecodeConfig dc;
    memset(&dc, 0, sizeof dc);
    dc.qpc_freq = m->qpc_freq;
    dc.start_qpc = m->es.start_qpc;
    dc.pid = dec_pid;
    dc.mode = mode;
    dc.flags = m->flags;
    dc.devices = &m->devices;
    if (mode == CAPTURE_ATTACHED) dc.image_tds = attach_image_tds; /* DCStart images lack it */
    if (cfg->user) {
        win_proc_belongs_init(&m->bctx, cfg->user, m->qpc_freq);
        dc.belongs = win_proc_belongs_at;
        dc.belongs_ctx = &m->bctx;
    }
    m->dec = etw_decode_create(&dc);
    if (!m->dec) {
        etw_session_teardown(&m->es);
        return BACKEND_ERR_SYSTEM;
    }
    m->state = WB_RUNNING;
    return BACKEND_OK;
}

/* Undo start_trace before any record was polled (a failed launch or attach):
 * the trace state is restored and the backend is new again. */
static void start_undo(WinBackend *m)
{
    uint32_t e = etw_session_teardown(&m->es);
    if (e) wlog(m, "teardown after a failed start: error %u (retried at destroy)", e);
    if (m->dec) etw_decode_destroy(m->dec);
    m->dec = NULL;
    m->out_off = m->out_len = 0;
    m->last_ns = 0;
    m->dropped = m->dropped_ns = 0;
    m->overflow = false;
    m->state = WB_NEW;
}

/* The start messages, after STARTED and exec. */
static void start_messages(WinBackend *m)
{
    uint64_t t0 = qpc_ns(m, m->es.start_qpc);
    if (m->es.stale_stopped)
        insert_message(m, t0, SEVERITY_INFO, MESSAGE_GENERIC,
                       "%u trace session(s) left by an earlier helper that ended were stopped", m->es.stale_stopped);
}

BackendStatus win_backend_start(Backend *b, const CaptureConfig *cfg, uint32_t pid, CaptureMode mode,
                                const char *exe_path)
{
    WinBackend *m = (WinBackend *)b;
    BackendStatus st = check_start(m, cfg);
    if (st != BACKEND_OK) return st;
    if (pid == 0) return BACKEND_ERR_INVALID;
    st = start_trace(m, cfg, mode == CAPTURE_ATTACHED ? pid : 0, mode);
    if (st != BACKEND_OK) return st;
    m->pid = pid;
    insert_start(m, exe_path);
    if (mode == CAPTURE_LAUNCHED) etw_decode_set_target(m->dec, pid, &m->sink);
    start_messages(m);
    return BACKEND_OK;
}

/* ------------------------------------------------------- launch, attach */

static BackendStatus win_launch(Backend *b, const CaptureConfig *cfg, const LaunchSpec *spec, uint32_t *pid)
{
    WinBackend *m = (WinBackend *)b;
    if (pid) *pid = 0;
    memset(&m->perr, 0, sizeof m->perr);
    m->launching = true;
    m->create_ns = m->to_resume_ns = 0;
    BackendStatus st = check_start(m, cfg);
    if (st != BACKEND_OK) return st;
    if (!spec || !spec->path || !spec->path[0] || !spec->argv) return BACKEND_ERR_INVALID;
    if (!cfg->user || !spec->user) return BACKEND_ERR_PERMISSION; /* the connection's, required here */
    m->user_integrity = os_user_integrity(spec->user);

    /* 1. The session, and the stream flowing (as the spike launched). */
    st = start_trace(m, cfg, 0, CAPTURE_LAUNCHED);
    if (st != BACKEND_OK) return st;
    uint64_t w0 = mono_ns(m);
    while (etw_session_records(&m->es) == 0 && !etw_session_consumer_finished(&m->es, NULL) &&
           mono_ns(m) - w0 < (uint64_t)WIN_FIRST_RECORD_MS * 1000000ull)
        m->sys->sleep_ms(m->sys->ctx, 1);
    uint64_t waited = mono_ns(m) - w0;
    uint32_t run_err = 0;
    if (etw_session_consumer_finished(&m->es, &run_err)) {
        /* ProcessTrace ended before anything was created: no target. */
        start_undo(m);
        m->es.failed_step = "ProcessTrace (it returned before the target was created)";
        m->es.err = run_err;
        wlog(m, "%s: error %u", m->es.failed_step, run_err);
        return BACKEND_ERR_SYSTEM;
    }
    if (etw_session_records(&m->es) == 0)
        wlog(m, "no record within %u ms of the session start: launching anyway", WIN_FIRST_RECORD_MS);

    /* 2. The target, held. */
    uint64_t q0 = m->sys->qpc(m->sys->ctx);
    st = win_proc_launch_held(spec, &m->held, &m->perr);
    uint64_t q1 = m->sys->qpc(m->sys->ctx);
    if (st != BACKEND_OK) {
        start_undo(m);
        return st;
    }

    /* 3. STARTED and exec, then the pid to the decoder. */
    m->pid = m->held.pid;
    char path[PATH_LEN_MAX + 1];
    if (!win_proc_exe_path(m->held.process, path, sizeof path)) {
        strncpy(path, spec->path, PATH_LEN_MAX);
        path[PATH_LEN_MAX] = 0;
    }
    insert_start(m, path);
    etw_decode_set_target(m->dec, m->pid, &m->sink);

    /* 4. Release. */
    uint64_t q2 = m->sys->qpc(m->sys->ctx);
    st = win_proc_release(&m->held, &m->perr);
    uint64_t q3 = m->sys->qpc(m->sys->ctx);
    if (st != BACKEND_OK) {
        start_undo(m);
        win_proc_discard(&m->held); /* release discards on its own failure, not on a refusal */
        m->pid = 0;
        return st;
    }
    m->create_ns = qpc_ns(m, q1) - qpc_ns(m, q0);
    m->to_resume_ns = qpc_ns(m, q3) - qpc_ns(m, q1);
    wlog(m, "launch pid %u: first record after %.1f ms; CreateProcessW (held) %.2f ms; its return to ResumeThread "
            "%.2f ms (of which ResumeThread and the job limit %.2f ms)%s",
         m->pid, (double)waited / 1e6, (double)m->create_ns / 1e6, (double)m->to_resume_ns / 1e6,
         (double)(qpc_ns(m, q3) - qpc_ns(m, q2)) / 1e6,
         m->held.job_kept ? "; the job's kill limit could not be cleared: the target ends with the helper" : "");
    if (m->held.job_kept)
        insert_message(m, qpc_ns(m, m->es.start_qpc), SEVERITY_WARNING, MESSAGE_GENERIC,
                       "the target (pid %u) could not be detached from the helper's job: it ends when the helper does",
                       m->pid);
    m->watch = m->held.process;
    start_messages(m);
    if (pid) *pid = m->pid;
    return BACKEND_OK;
}

static BackendStatus win_attach(Backend *b, const CaptureConfig *cfg, uint32_t pid)
{
    WinBackend *m = (WinBackend *)b;
    memset(&m->perr, 0, sizeof m->perr);
    m->launching = false;
    BackendStatus st = check_start(m, cfg);
    if (st != BACKEND_OK) return st;
    if (pid == 0) return BACKEND_ERR_INVALID;
    if (!cfg->user) return BACKEND_ERR_PERMISSION;
    m->user_integrity = os_user_integrity(cfg->user);
    st = win_proc_open(pid, cfg->user, &m->target, &m->perr);
    if (st != BACKEND_OK) return st;
    st = start_trace(m, cfg, pid, CAPTURE_ATTACHED);
    if (st != BACKEND_OK) {
        win_proc_target_close(&m->target);
        return st;
    }
    if (win_proc_exited(m->target.process, NULL)) {
        start_undo(m);
        win_proc_target_close(&m->target);
        return BACKEND_ERR_NO_PROCESS;
    }
    m->pid = pid;
    char path[PATH_LEN_MAX + 1];
    if (!win_proc_exe_path(m->target.process, path, sizeof path)) path[0] = 0;
    insert_start(m, path);
    m->watch = m->target.process;
    start_messages(m);
    return BACKEND_OK;
}

static BackendStatus win_pause(Backend *b)
{
    WinBackend *m = (WinBackend *)b;
    if (m->state != WB_RUNNING) return BACKEND_ERR_STATE;
    uint64_t t = now_ns(m); /* every sample timed after this is dropped by the decoder */
    BackendStatus st = etw_session_pause(&m->es);
    if (st != BACKEND_OK) return st;
    m->state = WB_PAUSED;
    insert_state(m, t);
    if (m->es.pause_refused && !m->refused_said) {
        m->refused_said = true;
        insert_message(m, t, SEVERITY_INFO, MESSAGE_GENERIC,
                       "the trace session did not accept turning sampling off; samples are dropped while paused");
    }
    return BACKEND_OK;
}

static BackendStatus win_resume(Backend *b)
{
    WinBackend *m = (WinBackend *)b;
    if (m->state != WB_PAUSED) return BACKEND_ERR_STATE;
    BackendStatus st = etw_session_resume(&m->es);
    if (st == BACKEND_ERR_STATE) return st;
    /* After the call: samples taken while stack walks were being turned back
     * on (no stack) fall in the pause and are dropped, not given up as lost. */
    uint64_t t = now_ns(m);
    m->state = WB_RUNNING;
    insert_state(m, t);
    if (st != BACKEND_OK)
        insert_message(m, t, SEVERITY_WARNING, MESSAGE_GENERIC,
                       "the trace session did not accept turning sampling back on (%s, error %u); samples may not "
                       "arrive", m->es.refused_step ? m->es.refused_step : "TraceSetInformation", m->es.refused_err);
    return BACKEND_OK;
}

static BackendStatus win_set_rate(Backend *b, uint32_t rate_hz)
{
    WinBackend *m = (WinBackend *)b;
    if (m->state != WB_RUNNING && m->state != WB_PAUSED) return BACKEND_ERR_STATE;
    if (rate_hz < RATE_HZ_MIN || rate_hz > RATE_HZ_MAX) return BACKEND_ERR_INVALID;
    uint64_t t = now_ns(m);
    BackendStatus st = etw_session_set_rate(&m->es, rate_hz);
    if (st != BACKEND_OK) return st;
    m->rate_hz = m->es.rate_hz; /* the rate in effect: 8192 for anything above */
    insert_state(m, t);
    return BACKEND_OK;
}

static BackendStatus win_stop(Backend *b)
{
    WinBackend *m = (WinBackend *)b;
    if (m->state == WB_NEW) {
        m->state = WB_ENDED; /* nothing was started, nothing to send */
        return BACKEND_OK;
    }
    if (m->state != WB_RUNNING && m->state != WB_PAUSED) return BACKEND_OK;
    finish(m, STOP_REQUESTED, now_ns(m), NULL);
    return BACKEND_OK;
}

static BackendStatus win_poll(Backend *b, void *buf, size_t cap, size_t *len, uint32_t timeout_ms)
{
    WinBackend *m = (WinBackend *)b;
    *len = 0;
    if (!buf || cap < RECORD_SIZE_MAX) return BACKEND_ERR_INVALID;
    uint32_t waited = 0;
    for (;;) {
        if (m->state == WB_ENDED) return BACKEND_END;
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
        else if (m->out_off > WIN_OUT_CAP / 2) compact(m);
        if (w) {
            *len = w;
            return BACKEND_OK;
        }
        if (m->state == WB_STOPPED || m->state == WB_NEW) {
            if (m->state == WB_STOPPED) m->state = WB_ENDED;
            return m->state == WB_ENDED ? BACKEND_END : BACKEND_OK;
        }
        if (waited >= timeout_ms) return BACKEND_OK;
        uint32_t step = timeout_ms - waited < 5 ? timeout_ms - waited : 5;
        m->sys->sleep_ms(m->sys->ctx, step);
        waited += step;
    }
}

static void win_destroy(Backend *b)
{
    WinBackend *m = (WinBackend *)b;
    if (m->state == WB_RUNNING || m->state == WB_PAUSED) win_stop(b);
    if (m->es.configured) {
        /* A stop or restore that failed: try once more. */
        uint32_t e = etw_session_teardown(&m->es);
        if (e) wlog(m, "teardown at destroy failed again (error %u); the guard retries at the helper's exit", e);
    }
    if (m->dec) etw_decode_destroy(m->dec);
    /* A launched target keeps running: the helper owns its own handle
     * (backend_native_target_proc) and ends it on stop or disconnect. */
    win_proc_close(&m->held);
    win_proc_target_close(&m->target);
    arena_release(&m->out_arena);
    free(m);
}

static const BackendOps win_ops = {
    "windows", win_launch, win_attach, win_pause, win_resume, win_set_rate, win_stop, win_poll, win_destroy,
};

Backend *win_backend_create(const EtwSys *sys, BackendStatus *status)
{
    WinBackend *m = calloc(1, sizeof *m);
    if (!m || !arena_init(&m->out_arena, WIN_OUT_CAP) || !(m->out = arena_push(&m->out_arena, WIN_OUT_CAP))) {
        if (m) arena_release(&m->out_arena);
        free(m);
        if (status) *status = BACKEND_ERR_SYSTEM;
        return NULL;
    }
    m->base.ops = &win_ops;
    m->sys = sys;
    m->qpc_freq = sys->qpc_freq(sys->ctx);
    if (m->qpc_freq == 0) m->qpc_freq = 10000000;
    etw_session_init(&m->es, sys);
    m->es.log = step_log;
    m->es.log_ctx = m;
    m->sink.emit = sink_emit;
    m->sink.ctx = m;
    m->log = stderr;
    if (status) *status = BACKEND_OK;
    return &m->base;
}

void win_backend_set_log(Backend *b, FILE *log) { ((WinBackend *)b)->log = log; }

void win_backend_set_buffers(Backend *b, uint32_t ring_bytes, uint32_t buffer_kb, uint32_t max_buffers)
{
    WinBackend *m = (WinBackend *)b;
    m->es.ring_bytes = ring_bytes;
    m->es.buffer_kb = buffer_kb;
    m->es.max_buffers = max_buffers;
}

const EtwSession *win_backend_session(const Backend *b) { return &((const WinBackend *)b)->es; }

void win_backend_stats(const Backend *b, EtwDecodeStats *out)
{
    const WinBackend *m = (const WinBackend *)b;
    if (m->dec) etw_decode_stats(m->dec, out);
    else memset(out, 0, sizeof *out);
}

void win_backend_launch_times(const Backend *b, uint64_t *create_ns, uint64_t *to_resume_ns)
{
    const WinBackend *m = (const WinBackend *)b;
    if (create_ns) *create_ns = m->create_ns;
    if (to_resume_ns) *to_resume_ns = m->to_resume_ns;
}

/* ------------------------------------------------------- backend.h entry points */

Backend *backend_create_native(BackendStatus *status)
{
    return win_backend_create(etw_sys_win32(), status);
}

void backend_native_start_error(const Backend *b, char *buf, size_t cap)
{
    const WinBackend *m = (const WinBackend *)b;
    if (cap == 0) return;
    buf[0] = 0;
    if (m->perr.stage != WIN_STAGE_NONE) {
        win_proc_error_line(&m->perr, buf, cap);
        /* An elevated GUI's child would be elevated, so it is always
         * refused; say why. */
        if (m->launching && m->perr.stage == WIN_STAGE_TOKEN && m->perr.code == 0 && m->user_integrity >= 0x3000u) {
            size_t n = strlen(buf);
            snprintf(buf + n, cap - n, " (the profiler GUI runs elevated; run it unelevated to launch programs)");
        }
        return;
    }
    etw_session_error_line(&m->es, buf, cap);
}

bool backend_native_target_proc(Backend *b, uint32_t pid, OsProc *out)
{
    const WinBackend *m = (const WinBackend *)b;
    memset(out, 0, sizeof *out);
    if (!m->held.process || m->held.pid != pid) return false;
    return win_proc_dup_process(m->held.process, pid, out);
}
