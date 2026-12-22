#ifndef CAPTURE_WINDOWS_WINDOWS_BACKEND_H
#define CAPTURE_WINDOWS_WINDOWS_BACKEND_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "capture/backend.h"
#include "capture/windows/decode.h"
#include "capture/windows/etw_session.h"
#include "capture/windows/etw_sys.h"

/* The Windows backend: BackendOps over the ETW session
 * (etw_session.h), the decoder (decode.h) and the process side (win_proc.h).
 * Plain C: no windows.h here or in windows_backend.c.
 *
 * Launch, in order: the session (etw_session_start: interval, StartTraceW,
 * stack walks, consumer), then a wait of up to WIN_FIRST_RECORD_MS for the
 * first record (tools/spike/etw_spike.c launched only once events flowed),
 * then the target created held as the user (win_proc_launch_held), then
 * EVENT_CAPTURE_STARTED (time: QPC before StartTraceW, rate in effect) and the
 * target's EVENT_PROCESS_EXEC inserted, etw_decode_set_target, and the target
 * released (win_proc_release). The time from CreateProcessW's return to
 * ResumeThread counts against the decoder's 100 ms wait for the exe and ntdll
 * loads: it is measured and logged at every launch.
 * Attach: the process opened and checked (win_proc_open, cfg->user), then the
 * session with the pid known to the decoder from the start, STARTED and exec
 * inserted before any record is fed.
 *
 * Poll drains the consumer's ring into the decoder, ticks it, hands it the
 * session counters (etw_decode_counters, every poll) and copies its output
 * out. The capture ends (finish) when the decoder reports the end, when the
 * target's handle has signalled and WIN_EXIT_GRACE_NS of polls with the ring
 * drained and the queue under a quarter full passed without the decoder
 * seeing its Process/End (an edge case; not with CAPTURE_FOLLOW_CHILDREN;
 * the backend then sends EVENT_PROCESS_EXITED with the handle's exit code),
 * when the consumer ends on its own or the counters query says the session is
 * gone (STOP_TAKEN), or on stop. finish stops the session (final counters,
 * interval restored), drains until ProcessTrace returned (at most
 * WIN_STOP_DRAIN_MS; if it did not, an EVENT_LOST LOST_IN_HELPER of unknown
 * count goes before the stop), tears the session down, flushes the decoder
 * and inserts the closing messages and EVENT_CAPTURE_STOPPED. A launch whose
 * consumer ended during the first-record wait creates nothing:
 * BACKEND_ERR_SYSTEM. The decoder's stats go to the
 * log at the end.
 *
 * Rate: a request above ETW_RATE_MAX_HZ is set as 8192 Hz and 8192 is what
 * EVENT_CAPTURE_STARTED and _STATE carry. Pause clears PROFILE and
 * the stack walks (etw_session_pause) and inserts the paused
 * EVENT_CAPTURE_STATE at the QPC of the call; the decoder drops by timestamp.
 *
 * Output queue: WIN_OUT_CAP bytes in an arena, the macOS backend's drop policy
 * (samples, switches and wake-ups dropped above 3/4 and counted as one
 * EVENT_LOST LOST_IN_HELPER; the last WIN_OUT_RESERVE kept for the closing
 * records). */

#define WIN_OUT_CAP         (32u << 20)
#define WIN_OUT_RESERVE     (64u << 10)
#define WIN_DRAIN_BATCH     4096u        /* ring records per etw_session_drain call */
#define WIN_DRAIN_CALLS     16u          /* calls per poll at most */
#define WIN_FIRST_RECORD_MS 5000u        /* launch: wait for the stream to flow */
#define WIN_STOP_DRAIN_MS   5000u        /* finish: wait for ProcessTrace to return */
#define WIN_EXIT_GRACE_NS   2000000000ull /* target handle signalled, no Process/End decoded */

/* The backend over a given system layer: backend_create_native passes
 * etw_sys_win32(); tests pass a fake. sys must outlive the backend. Logs go
 * to stderr until win_backend_set_log. */
Backend *win_backend_create(const EtwSys *sys, BackendStatus *status);

/* Where the backend's log lines go (session steps with a detail or an error,
 * launch timings, the decoder's stats at the end); NULL for none. */
void win_backend_set_log(Backend *b, FILE *log);

/* Before launch or attach: the consumer ring's size (0 = ETW_RING_BYTES_DEFAULT,
 * at least ETW_RING_BYTES_MIN), the ETW buffer size in KB (0 = 1024) and the
 * most ETW buffers (0 = the default; never under the session's minimum). The
 * selftest's forced-loss run makes all three small so a stalled reader
 * loses events in the kernel (EtwSession.ring_bytes, buffer_kb, max_buffers). */
void win_backend_set_buffers(Backend *b, uint32_t ring_bytes, uint32_t buffer_kb, uint32_t max_buffers);

/* Tests and the selfcheck without the process side: start capturing pid as
 * launch (mode CAPTURE_LAUNCHED: decoder without a pid, STARTED and exec
 * inserted, then set_target) or attach would, with no process opened or
 * created, so no exit watch and no belongs check of children (excluded).
 * exe_path is the inserted exec's path. cfg->user is not needed. */
BackendStatus win_backend_start(Backend *b, const CaptureConfig *cfg, uint32_t pid, CaptureMode mode,
                                const char *exe_path);

/* The session, for the selfcheck and tests (read only). */
const EtwSession *win_backend_session(const Backend *b);

/* The decoder's stats of the running or last capture (zeroed when none). */
void win_backend_stats(const Backend *b, EtwDecodeStats *out);

/* Launch timings of the last launch, ns (0 when none): the CreateProcessW
 * call (win_proc_launch_held), and from its return to ResumeThread's. */
void win_backend_launch_times(const Backend *b, uint64_t *create_ns, uint64_t *to_resume_ns);

#endif
