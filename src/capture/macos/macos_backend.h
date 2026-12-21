#ifndef CAPTURE_MACOS_MACOS_BACKEND_H
#define CAPTURE_MACOS_MACOS_BACKEND_H

#include "capture/backend.h"
#include "capture/macos/kd_sys.h"

/* The macOS backend over a given system layer. backend_create_native
 * (kd_sys_macos.c) passes the real one; tests pass a fake. sys must outlive
 * the backend. */
Backend *mac_backend_create(const KdSys *sys, BackendStatus *status);

/* Start tracing pid: what attach does, and what launch (T1g) calls between
 * creating the held target and releasing it. Queues EVENT_CAPTURE_STARTED and
 * the start messages. On failure the trace state is as before and the backend
 * can be destroyed. */
BackendStatus mac_backend_start(Backend *b, const CaptureConfig *cfg, uint32_t pid, CaptureMode mode);

/* The process layer (mac_proc.h) the backend launches, watches and inspects
 * with; set before launch or attach. backend_create_native sets the real one.
 * Without one (mac_backend_create's default: the T1d tests and the selfcheck)
 * launch is BACKEND_ERR_UNSUPPORTED, attach seeds nothing and watches no exit,
 * and an exec of the target fails the set-id check (closed). */
struct MacProc;
void mac_backend_set_proc(Backend *b, const struct MacProc *proc);

/* Why the last start failed: the step and errno, and the session holder's pid
 * when another tool had it (0 when unknown). For logs and the selfcheck. */
void mac_backend_start_error(const Backend *b, const char **step, int *err, int *holder_pid);

/* The selftest's forced loss (T5c): ask KERN_KDSETBUF for n events instead
 * of kds_buffer_events (0: the default again). The kernel rounds a small
 * request up to (ncpu + 16) * 4 * 2048 (R1, bsd/kern/kdebug.c). Set before
 * launch or attach. Never used by a GUI capture. */
void mac_backend_set_buffer_events(Backend *b, int n);

/* Sizes, exposed for tests. */
#define MAC_OUT_CAP        (16u << 20) /* backend output queue, bytes */
#define MAC_OUT_RESERVE    (64u << 10)  /* the end of the queue only the closing records (finish) may use */
#define MAC_READ_CAP       65536u      /* kd_bufs per KERN_KDREADTR */
#define MAC_CHECK_NS       250000000ull /* session ownership check interval */

#endif
