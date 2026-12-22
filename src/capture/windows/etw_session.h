#ifndef CAPTURE_WINDOWS_ETW_SESSION_H
#define CAPTURE_WINDOWS_ETW_SESSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/arena.h"
#include "base/os_thread.h"
#include "capture/backend.h"
#include "capture/windows/etw_sys.h"

/* The ETW side of one Windows capture: the system-logger session, its stack walks,
 * the machine-wide profile interval, pause by group flags, the lost-event
 * counters, and the consumer thread with its record ring. Pure logic over
 * EtwSys, so tests drive it with a fake layer; the order of the calls is the
 * one tools/spike/etw_spike.c was seen to work with.
 *
 * Start, in order (etw_session_start):
 *   1. stale sessions: every running "profiler-<pid>-<n>" whose pid is not
 *      alive is stopped (the macOS takeover rule), and every one of our own
 *      pid but another name (an earlier capture whose stop failed). A failed
 *      listing or stop is logged, not fatal.
 *   2. the old profile interval is read; a failure leaves nothing to undo.
 *   3. the crash guard is armed (session name, old interval), then updated
 *      with interval_changed and the interval is set: a request above
 *      ETW_RATE_MAX_HZ as ETW_INTERVAL_AT_MAX, the rest as
 *      round(1e7 / hz). The read-back is logged, never taken as the rate in
 *      effect (rate_hz is). A refused interval is fatal.
 *   4. start_qpc = QPC, then StartTraceW with ETW_FLAGS_CAPTURE (CSwitch in
 *      every mode, no DPC or INTERRUPT), 1024 KB buffers, min 2 * ncpu + 16,
 *      max min + 256 (buffer_kb and max_buffers change the size and the
 *      max), flush 1 s. A session of our own name that already
 *      runs (a leak of this helper) is stopped and the start tried once
 *      more.
 *   5. stack walks: SampledProfile always, CSwitch only with wait_stacks.
 *   6. the ring, OpenTraceW and the consumer thread.
 * On any failure everything done so far is undone (etw_session_teardown) and
 * failed_step/err name the call: BACKEND_ERR_PERMISSION for
 * ETW_ERR_ACCESS_DENIED and ETW_ERR_PRIVILEGE_NOT_HELD, BACKEND_ERR_IN_USE for ETW_ERR_NO_SYSTEM_RESOURCES
 * (no free system-logger slot; the exact code is unverified),
 * BACKEND_ERR_SYSTEM otherwise.
 *
 * Threads. The consumer thread runs EtwSys.consumer_run and only copies each
 * record into the ring (header fields and payload); a full ring makes it
 * wait (ETW's own buffers absorb the stall, any loss shows in the counters).
 * etw_session_drain, on the caller's thread, hands the ring's records to a
 * function and frees their space. Every other call is made from one thread,
 * the backend's, as BackendOps says.
 *
 * Stop. etw_session_stop_trace stops the session (final counters) and puts
 * the interval back; ProcessTrace then delivers the last buffers and returns
 * by itself (etw_session_consumer_finished), and the caller drains until
 * then. etw_session_teardown ends what is left: stop and interval if not done
 * yet, then the consumer: abort flag set and the ring's not-full wait
 * released, CloseTrace, join (a full ring with no
 * drain left must not deadlock the join), then the guard disarmed. Records
 * still in the ring at teardown are lost: drain first.
 * A stop or restore that fails is not forgotten: may_run or interval_changed
 * stays set, the session stays configured, the guard stays armed with what is
 * left (stopped and restored at the helper's exit), and the next stop or
 * teardown tries again. */

/* Every configuring step and its result; detail is NULL or a line with the
 * values (the interval read-back, a stale session stopped). */
typedef void (*EtwStepLog)(void *ctx, const char *step, uint32_t err, const char *detail);

#define ETW_RING_BYTES_DEFAULT (32u << 20) /* ~3 s of the busiest spike run */
#define ETW_RING_BYTES_MIN     (1u << 20)

typedef struct EtwSession {
    const EtwSys *sys;
    EtwStepLog    log;            /* optional */
    void         *log_ctx;
    uint32_t      ring_bytes;     /* 0 = ETW_RING_BYTES_DEFAULT; set before start */
    uint32_t      buffer_kb;      /* ETW buffer size, 0 = 1024 KB; set before start */
    uint32_t      max_buffers;    /* 0 = the minimum + 256; else this, raised to
                                     the minimum (2 * ncpu + 16); set before
                                     start. Small buffers force a kernel loss
                                     (the selftest's forced-loss run) */

    char     name[ETW_SESSION_NAME_MAX]; /* "profiler-<pid>-<n>" */
    uint64_t handle;              /* the session's TRACEHANDLE */
    uint32_t self_pid;
    uint32_t enable_flags;        /* asked of StartTraceW */
    bool     wait_stacks;         /* CSwitch stack walks on */
    uint32_t stale_stopped;       /* dead helpers' sessions stopped at start */

    uint32_t rate_hz;             /* in effect: the request, clamped to 8192 */
    uint32_t interval;            /* set, 100 ns units */
    uint32_t interval_read;       /* read back after setting it: logged only */
    uint32_t old_interval;        /* before the start, put back at stop */
    uint64_t start_qpc;           /* QPC just before StartTraceW */

    bool     started;             /* StartTraceW succeeded, stop not yet asked:
                                     control calls allowed */
    bool     may_run;             /* StartTraceW succeeded and no stop has
                                     worked yet (a failed stop keeps it) */
    bool     started_once;        /* StartTraceW succeeded in this start */
    bool     configured;          /* anything to undo: teardown needed */
    bool     interval_changed;    /* old_interval must be put back (kept
                                     while a restore fails) */
    bool     paused;
    bool     pause_updated;       /* paused by ControlTraceW(UPDATE) without PROFILE */
    bool     pause_groups_cleared;/* PROFILE cleared in the group masks (no UPDATE) */
    bool     pause_stacks_cleared;/* stack walks turned off */
    bool     pause_refused;       /* the session refused a flag change: the
                                     decoder's drop alone pauses */
    const char *refused_step;     /* the last pause or resume: the step the
                                     session refused, NULL when none (not kept
                                     in failed_step, which names start errors) */
    uint32_t    refused_err;      /* its Win32 error */

    EtwCounters counters;         /* the last query, or the final ones at stop */
    uint64_t    lost_seen;        /* events_lost + rt_buffers_lost + log_buffers_lost reported so far */

    EtwGuardState guard;

    /* consumer */
    uint64_t consumer;            /* OpenTraceW handle */
    bool     consumer_open;
    bool     thread_started;
    OsThread thread;
    OsMutex  mu;
    OsCond   not_full;
    bool     sync_init;
    Arena    ring_arena;          /* one push: the ring */
    uint8_t *ring;
    uint64_t ring_cap;
    /* under mu */
    uint64_t head, tail;          /* byte counters, ring offset = value % ring_cap */
    bool     abort;               /* teardown: drop what comes, never wait */
    bool     finished;            /* consumer_run returned */
    uint32_t run_err;             /* its result (0, ETW_ERR_CANCELLED, ...) */
    uint64_t ring_records;        /* copied into the ring */
    uint64_t ring_waits;          /* times the consumer found the ring full */
    uint64_t ring_dropped;        /* records dropped after abort, or larger than the ring */
    uint64_t ring_peak;           /* most bytes in use */

    const char *failed_step;      /* the call that failed, for messages */
    uint32_t    err;              /* its Win32 error code */
} EtwSession;

void etw_session_init(EtwSession *s, const EtwSys *sys);

/* The rate in effect for a request: hz, or ETW_RATE_MAX_HZ above it. */
uint32_t etw_rate_in_effect(uint32_t hz);
/* The profile interval, 100 ns units, set for a request (clamped first):
 * 1000 Hz 10000, 8192 Hz and above ETW_INTERVAL_AT_MAX (1221). */
uint32_t etw_interval_for(uint32_t hz);

/* "profiler-<pid>-<n>": true and *pid set when name is one of ours. */
bool etw_session_name_parse(const char *name, uint32_t *pid);

/* Steps 1 to 6 above. rate_hz above 0. */
BackendStatus etw_session_start(EtwSession *s, uint32_t rate_hz, bool wait_stacks);

/* Pause: ControlTraceW(UPDATE) with the capture flags less PROFILE (the
 * only way seen to stop SampledProfile; without EtwSys.update_flags,
 * PROFILE cleared in the group masks, which does not stop it), then stack
 * walks off. Resume: UPDATE back to the capture flags, then stack walks on
 * and PROFILE set in the group masks again (UPDATE may reset both). A
 * refused change is not an error: the decoder drops by timestamp anyway,
 * pause_refused is set, the step logged and named in refused_step and
 * refused_err (failed_step is left as it was). BACKEND_ERR_STATE when not
 * started or already in that state. */
BackendStatus etw_session_pause(EtwSession *s);
BackendStatus etw_session_resume(EtwSession *s);

/* A new interval for rate_hz (clamped). On failure the old one is put back
 * and rate_hz stays. Allowed while paused (the interval is machine-wide). */
BackendStatus etw_session_set_rate(EtwSession *s, uint32_t rate_hz);

/* ControlTraceW(QUERY): *increase is the rise of events_lost +
 * rt_buffers_lost since the last report (one EVENT_LOST, LOST_IN_KERNEL, when
 * not 0). Returns the Win32 error, 0 on success. */
uint32_t etw_session_query(EtwSession *s, uint64_t *increase);

/* Stop the session (final counters, *increase as above; may be NULL) and put
 * the interval back. The consumer keeps delivering until ProcessTrace
 * returns. Returns the first Win32 error, 0 when all worked. Safe to call
 * more than once. */
uint32_t etw_session_stop_trace(EtwSession *s, uint64_t *increase);

/* Hands up to max records from the ring (0 = all there now) to fn on the
 * calling thread, in delivery order; rec is valid during the call only.
 * Returns the number handed over. */
size_t etw_session_drain(EtwSession *s, EtwRecordFn fn, void *arg, size_t max);

/* True once consumer_run returned (session stopped, closed or failed);
 * *err (may be NULL) its result. Records may still be in the ring. */
bool etw_session_consumer_finished(EtwSession *s, uint32_t *err);

/* Records copied into the ring so far: a caller may wait for the first one
 * before it launches the target, as the spike did. */
uint64_t etw_session_records(EtwSession *s);

/* Stop if needed, put the interval back, end the consumer (abort, close,
 * join), free the ring, disarm the guard. Every step runs even if one fails;
 * returns the first Win32 error, 0 when all worked. When the stop or the
 * restore failed the session stays configured and the guard armed with what
 * is left; calling again retries. Does nothing when not configured. */
uint32_t etw_session_teardown(EtwSession *s);

/* One line naming the failed step and its error, with a hint for the known
 * ones ("" when nothing failed): backend_native_start_error's text. */
void etw_session_error_line(const EtwSession *s, char *buf, size_t cap);

#endif
