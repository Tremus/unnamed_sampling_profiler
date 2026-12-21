#ifndef CAPTURE_BACKEND_H
#define CAPTURE_BACKEND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "capture/events.h"

/* One capture backend per platform, plus a synthetic one for tests (plan 4.2,
 * 4.6). The helper drives it from a single thread: every call below is made
 * from the same thread and none is reentrant. Nothing here names a platform
 * type; a backend keeps its own state behind Backend.
 *
 * Life of one backend instance, which runs at most one capture:
 *
 *   create -> launch or attach -> RUNNING <-> PAUSED -> stop -> poll until
 *   BACKEND_END -> destroy
 *
 * The control calls are synchronous. Their visible effect reaches the stream
 * as events (EVENT_CAPTURE_STARTED, _STATE, _STOPPED), in order with the data
 * events, so the GUI never has to merge two channels. */

typedef enum {
    BACKEND_OK              = 0,
    BACKEND_END             = 1,  /* poll: capture stopped and every event delivered */
    BACKEND_ERR_INVALID     = -1, /* bad argument (rate out of range, empty path, ...) */
    BACKEND_ERR_STATE       = -2, /* call not allowed in the current state */
    BACKEND_ERR_PERMISSION  = -3, /* not privileged enough, or the target is not the user's */
    BACKEND_ERR_IN_USE      = -4, /* the system trace session is held by another tool */
    BACKEND_ERR_NO_PROCESS  = -5, /* attach: no such process */
    BACKEND_ERR_LAUNCH      = -6, /* the target could not be started (not found, not executable) */
    BACKEND_ERR_SYSTEM      = -7, /* any other OS failure; details in an EVENT_MESSAGE */
    BACKEND_ERR_UNSUPPORTED = -8  /* OS version not checked against, or feature missing */
} BackendStatus;

#define RATE_HZ_MIN     10u    /* a decision of plan 4.6, not in 3.2 */
#define RATE_HZ_MAX     10000u
#define RATE_HZ_DEFAULT 1000u

typedef struct {
    uint32_t rate_hz; /* RATE_HZ_MIN..RATE_HZ_MAX */
    uint32_t flags;   /* CaptureFlags (events.h); other bits: BACKEND_ERR_INVALID */
} CaptureConfig;

/* What to launch. All strings are owned by the caller and only read during
 * the call. The target runs as uid/gid, never as root: the backend drops to
 * that identity (groups included) before it changes directory or executes,
 * so every file access is checked as the user. uid and gid come from the
 * helper's knowledge of the invoking user, never from the GUI's command. */
typedef struct {
    const char        *path; /* executable */
    const char *const *argv; /* NULL-terminated, argv[0] included */
    const char *const *envp; /* NULL-terminated, the target's whole environment */
    const char        *cwd;  /* working directory */
    uint32_t           uid;  /* nonzero */
    uint32_t           gid;  /* nonzero */
} LaunchSpec;

typedef struct Backend Backend;

typedef struct {
    const char *name; /* "macos", "fake", ... */

    /* Start the target held, enable tracing, then release it, so sampling
     * starts before its first instruction (plan 3.1). On BACKEND_OK *pid is
     * the target and EVENT_CAPTURE_STARTED is queued. On failure no process
     * is left running and the system trace state is as before. */
    BackendStatus (*launch)(Backend *b, const CaptureConfig *cfg, const LaunchSpec *spec,
                            uint32_t *pid);

    /* Capture an existing process. The helper has already checked that pid
     * belongs to the invoking user (ipc/protocol.h, "Belongs"). Seeds threads and modules from the process
     * when the OS allows (EVENT_THREAD_CREATED, EVENT_MODULE_LOADED with
     * MODULE_AT_START), else sends MESSAGE_NO_INSPECTION and carries on. */
    BackendStatus (*attach)(Backend *b, const CaptureConfig *cfg, uint32_t pid);

    /* Set-id. Whenever a traced process, the target or a followed child,
     * execs a set-id image or otherwise stops belonging to the user, the
     * backend forwards nothing more of it and sends MESSAGE_SETID_EXCLUDED;
     * if it is the target, the capture stops with STOP_SETID. The check is
     * made at the exec event, before anything of that process timed after it
     * is forwarded. A launch of a set-id executable therefore ends that way at
     * once. */

    /* Stop and restart sampling without ending the session or the target. */
    BackendStatus (*pause)(Backend *b);
    BackendStatus (*resume)(Backend *b);

    /* Change the on-CPU rate while running or paused. */
    BackendStatus (*set_rate)(Backend *b, uint32_t rate_hz);

    /* End the capture and restore the system trace state. Does not kill the
     * target. Events still buffered remain available to poll, followed by
     * EVENT_CAPTURE_STOPPED. Safe to call in any state, more than once. The
     * backend also stops by itself (target exit, session taken, no space). */
    BackendStatus (*stop)(Backend *b);

    /* Copy whole records into buf, never splitting one, waiting up to
     * timeout_ms for the first. *len is the bytes written (0 on timeout).
     * cap must be at least RECORD_SIZE_MAX. Returns BACKEND_OK, or BACKEND_END
     * once EVENT_CAPTURE_STOPPED has been delivered and nothing remains. */
    BackendStatus (*poll)(Backend *b, void *buf, size_t cap, size_t *len, uint32_t timeout_ms);

    /* Stop if needed, restore, free. b is invalid afterwards. */
    void (*destroy)(Backend *b);
} BackendOps;

/* Every backend's state starts with this. */
struct Backend {
    const BackendOps *ops;
};

/* The platform's real backend; NULL with *status set when it cannot be
 * created (BACKEND_ERR_PERMISSION when not root, BACKEND_ERR_UNSUPPORTED on an
 * OS version it has not been checked against). Defined in src/capture/<os>/.
 * Other backends (the synthetic one) declare their own constructor. */
Backend *backend_create_native(BackendStatus *status);

/* Does pid belong to uid (ipc/protocol.h, "Belongs")? Its real, effective and
 * saved uids are all uid (nonzero) and it is not set-id tainted. Fails closed:
 * false when anything cannot be read. The helper's HelperConfig.belongs for
 * the native backend. Defined in src/capture/<os>/ (macOS: mac_proc.c). */
bool backend_native_belongs(uint32_t pid, uint32_t uid);

/* Why the last launch or attach of b, a backend from backend_create_native,
 * failed in the platform's tracing setup: one line naming the failing call
 * and its errno (T5g), or "" when that is not known. buf has cap bytes, cap
 * at least 1. Defined in src/capture/<os>/. */
void backend_native_start_error(const Backend *b, char *buf, size_t cap);

/* `profiler-helper --selfcheck` (root): set up the platform's tracing with the
 * helper itself as the target, print every step and its result, sample briefly,
 * pause, resume, change the rate, tear down and check the system trace state
 * is released; then the same through the backend interface. Prints to stdout.
 * Returns 0 when every check passed, 3 when another tool holds the trace
 * session, 4 when the session was taken during the check (then left alone, not
 * restored), 1 otherwise. Defined in src/capture/<os>/ (macOS only so far). */
int backend_native_selfcheck(void);

/* `profiler-helper --selftest` (root; T5c, plan 5.3 "Private interfaces"): the
 * compatibility check of src/capture/selftest.h against the real backend:
 * launches a built-in workload of known shape as uid/gid (the invoking user,
 * never 0), captures it and prints PASS, FAIL or SKIP per claim of plan 5.1
 * with the OS version; then attaches to a process that refuses debuggers.
 * Returns 0 when no claim failed, 1 when one did, 2 when not root, 3 when
 * another tool holds the trace session. Defined in src/capture/<os>/ (macOS
 * only so far). */
int backend_native_selftest(uint32_t uid, uint32_t gid);

/* The selftest's workload: `profiler-helper --selftest-workload <mode> <ms>`,
 * argv being mode and ms. Runs as the user (refuses root), never returns on
 * success. Defined beside backend_native_selftest. */
int backend_native_selftest_workload(int argc, char **argv);

#endif
