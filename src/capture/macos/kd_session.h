#ifndef CAPTURE_MACOS_KD_SESSION_H
#define CAPTURE_MACOS_KD_SESSION_H

#include <stdbool.h>
#include <stdint.h>

#include "capture/backend.h"
#include "capture/macos/kd_sys.h"

/* The kernel side of one macOS capture: kperf timer and lazy
 * wait actions filtered to one pid, the kdebug buffer and type filter, enable,
 * read, pause, rate change and teardown, in the order of tools/spike/
 * kperf_spike.c (its STEP sequence and teardown). Pure logic over KdSys, so
 * tests drive it with a fake layer.
 *
 * Session in use. kdebug and kperf are one system-wide session owned by one
 * process (ktrace, bsd/kern/kern_ktrace.c). Before configuring anything,
 * kds_start reads KERN_KDGETBUF: a buffer that exists, or a ktrace owner
 * other than us, means another tool had the session (held_before). The first
 * configuring call then tells whether we may take it: EBUSY means a live
 * foreground owner (fs_usage, Instruments, ktrace) and kds_start returns
 * BACKEND_ERR_IN_USE having changed nothing. Otherwise (background tracing
 * such as tailspin, or a session left by a dead process) the session is taken
 * over and held_before tells the caller to say so.
 *
 * Restore. Teardown turns sampling and logging off, resets kperf and removes
 * the kdebug buffer, which releases ktrace ownership; the kernel then hands
 * the session back to a background tool. A foreground tool's settings are
 * never touched, because a start refused with EBUSY configured nothing. */

typedef void (*KdStepLog)(void *ctx, const char *step, int err);

typedef enum {
    KDS_OK    = 0,
    KDS_TAKEN = 1, /* another tool took the session: do not tear it down */
    KDS_ERROR = 2  /* err holds the errno */
} KdsResult;

typedef struct {
    const KdSys *sys;
    KdStepLog    log;          /* optional: every configuring step and its result */
    void        *log_ctx;

    int32_t  pid;              /* the kperf actions' pid filter */
    uint32_t rate_hz;
    int32_t  self_pid;
    int      buf_events;       /* asked of KERN_KDSETBUF */
    int      buf_events_req;   /* > 0: ask this instead of kds_buffer_events (the
                                  selftest's forced loss); kept by kds_start */

    KdBufInfo before;          /* KERN_KDGETBUF before we changed anything */
    bool     held_before;      /* another tool had the session */
    int32_t  holder_pid;       /* its ktrace owner when known, else 0 */

    bool     configured;       /* kernel state changed: teardown needed */
    bool     sampling;         /* kperf sampling on */
    bool     wait_stacks;      /* lazy wait action in effect */
    bool     wait_refused;     /* asked for, refused by the kernel */
    bool     typefilter_ok;    /* false: every class is traced (spike fallback) */
    bool     owner_known;      /* KERN_KDGETBUF's bufid was our pid after setup */
    uint32_t action_count;     /* the kperf action count in effect (>= 2) */

    const char *failed_step;   /* the step that failed, for messages */
    int         err;           /* its errno */
} KdSession;

void kds_init(KdSession *s, const KdSys *sys);

/* Trace buffer size in events. At least the kernel's own minimum,
 * (ncpu + 16) * 4 * 2048 (bsd/kern/kdebug.c rounds KERN_KDSETBUF up to
 * that), at least the spike's 1 << 20, and 65536 per CPU for the interrupt
 * brackets (two records per interrupt per CPU, not filtered by pid). */
int kds_buffer_events(uint32_t ncpu);

/* The (class, subclass) pairs the backend traces: the spike's set (MACH_SCHED,
 * MACH_EXCP_INTR, DYLD_UUID, TRACE_DATA, PERF_GENERIC, PERF_CALLSTACK,
 * PERF_LAZY) and the lifecycle classes (TRACE_STRING, TRACE_INFO, BSD_PROC;
 * docs/research/kdebug-lifecycle.md). No BSD_EXCP_SC. */
void kds_build_typefilter(uint8_t bits[KD_TYPEFILTER_BYTES]);
bool kds_typefilter_has(const uint8_t bits[KD_TYPEFILTER_BYTES], unsigned cls, unsigned sub);

/* Configure and enable, sampling on. On failure nothing stays configured and
 * failed_step/err tell why: BACKEND_ERR_IN_USE (EBUSY), _PERMISSION (EPERM,
 * EACCES), _SYSTEM. Wait stacks refused by the kernel are not fatal
 * (wait_refused), as in the spike; neither is a refused type filter. */
BackendStatus kds_start(KdSession *s, int32_t pid, uint32_t rate_hz, bool wait_stacks);

/* kperf sampling on or off; kdebug keeps logging (pause, resume). */
BackendStatus kds_sampling(KdSession *s, bool on);

/* New timer period. Sampling is turned off around the change and back on if it
 * was on; on failure the old period is put back. */
BackendStatus kds_set_rate(KdSession *s, uint32_t rate_hz);

/* KERN_KDREADTR. KDS_TAKEN when the session is no longer ours. */
KdsResult kds_read(KdSession *s, KdBuf *buf, size_t cap, size_t *n);

/* Periodic check that the session is still ours (KERN_KDGETBUF). */
KdsResult kds_check(KdSession *s);

/* Restore: sampling off, logging off, kperf reset, buffer removed. Every step
 * runs even if one fails; returns the first errno, 0 when all worked. Does
 * nothing when not configured. Safe to call more than once. */
int kds_teardown(KdSession *s);

/* The session was taken: forget it without touching the new owner's state. */
void kds_abandon(KdSession *s);

#endif
