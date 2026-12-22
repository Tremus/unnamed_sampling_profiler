#ifndef CAPTURE_BACKEND_H
#define CAPTURE_BACKEND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/os_proc.h"
#include "base/os_user.h"
#include "capture/events.h"

/* One capture backend per platform, plus a synthetic one for tests. The helper drives it from a single thread: every call below is made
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

#define RATE_HZ_MIN     10u    /* below this the stream is too sparse to be useful */
#define RATE_HZ_MAX     10000u
#define RATE_HZ_DEFAULT 1000u

/* user: the connection's user (ipc_peer_is_user), owned by the caller and
 * valid until the backend is destroyed (it is used for as long as the capture
 * runs: the belongs check of followed children, the attach target's re-check).
 * Never from the GUI's command. The helper sets it for launch and attach.
 * Backends that do not need it (fake, macOS, which takes LaunchSpec.user)
 * ignore it, so a {rate, flags} initialiser stays valid there. The Windows
 * backend needs it in both modes: NULL is BACKEND_ERR_PERMISSION. */
typedef struct {
    uint32_t      rate_hz; /* RATE_HZ_MIN..RATE_HZ_MAX */
    uint32_t      flags;   /* CaptureFlags (events.h); other bits: BACKEND_ERR_INVALID */
    const OsUser *user;    /* see above; NULL where the backend ignores it */
} CaptureConfig;

/* What to launch. All strings and user are owned by the caller and only read
 * during the call. The target runs as user, never as root or elevated, and
 * user comes from the connection (ipc_peer_is_user), never from the GUI's
 * command.
 *   POSIX: the backend drops to the user's uid, gid and groups before it
 *     changes directory or executes, so every file access is checked as the
 *     user. uid or gid 0 is BACKEND_ERR_PERMISSION.
 *   Windows: the target is created with the GUI's process
 *     (os_user_process) as its parent, so it takes the GUI's token; its
 *     environment block is the GUI token's (CreateEnvironmentBlock) with envp
 *     merged over it, its directory cwd. A user without a process handle is
 *     BACKEND_ERR_PERMISSION. */
typedef struct {
    const char        *path; /* executable */
    const char *const *argv; /* NULL-terminated, argv[0] included */
    const char *const *envp; /* NULL-terminated; POSIX: the target's whole environment;
                                Windows: merged over the user's own block */
    const char        *cwd;  /* working directory */
    const OsUser      *user; /* not NULL (base/os_user.h) */
} LaunchSpec;

typedef struct Backend Backend;

typedef struct {
    const char *name; /* "macos", "fake", ... */

    /* Start the target held, enable tracing, then release it, so sampling
     * starts before its first instruction. On BACKEND_OK *pid is
     * the target and EVENT_CAPTURE_STARTED is queued. On failure no process
     * is left running and the system trace state is as before. */
    BackendStatus (*launch)(Backend *b, const CaptureConfig *cfg, const LaunchSpec *spec,
                            uint32_t *pid);

    /* Capture an existing process. The helper has already checked that pid
     * belongs to the connected user (ipc/protocol.h, "Belongs"); the Windows
     * backend checks it again on the handle it opens (cfg->user, required
     * there). Seeds threads and modules from the process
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
 * created (BACKEND_ERR_PERMISSION when not root or not elevated, BACKEND_ERR_UNSUPPORTED on an
 * OS version it has not been checked against). Defined in src/capture/<os>/.
 * Other backends (the synthetic one) declare their own constructor. */
Backend *backend_create_native(BackendStatus *status);

/* Does pid belong to user (ipc/protocol.h, "Belongs")? POSIX: its real,
 * effective and saved uids are all the user's uid (nonzero) and it is not
 * set-id tainted. Windows: its token's user SID is the user's and its
 * integrity is not above os_user_integrity(user) (the connected GUI's).
 * Fails closed: false when anything cannot be read. The helper's
 * HelperConfig.belongs for the native backend, given the connection's user.
 * Defined in src/capture/<os>/ (macOS: mac_proc.c). */
bool backend_native_belongs(uint32_t pid, const OsUser *user);

/* Why the last launch or attach of b, a backend from backend_create_native,
 * failed in the platform's tracing setup: one line naming the failing call
 * and its errno, or "" when that is not known. buf has cap bytes, cap
 * at least 1. Defined in src/capture/<os>/. */
void backend_native_start_error(const Backend *b, char *buf, size_t cap);

/* The target b (from backend_create_native) just launched, pid, as an OsProc
 * the helper owns: a process handle of its own with SYNCHRONIZE,
 * PROCESS_TERMINATE and PROCESS_QUERY_LIMITED_INFORMATION, valid after b is
 * destroyed (HelperConfig.target_proc). False,
 * with *out zeroed, when pid is not b's launched target. Windows only
 * (src/capture/windows/windows_backend.c); POSIX helpers adopt the child. */
bool backend_native_target_proc(Backend *b, uint32_t pid, OsProc *out);

/* `profiler-helper --selfcheck` (root, or elevated on Windows): set up the
 * platform's tracing with the helper itself as the target, print every step
 * and its result, sample briefly, pause, resume, change the rate, tear down
 * and check the system trace state is released; then the same through the
 * backend interface. Prints to stdout. Returns 0 when every check passed, 3
 * when another tool holds the trace session, 4 when the session was taken
 * during the check (then left alone, not restored; on Windows the session is
 * already gone and only the machine-wide profile interval, ours, is put
 * back), 1 otherwise. Defined in
 * src/capture/<os>/ (macos/selfcheck.c, windows/selfcheck_win.c). */
int backend_native_selfcheck(void);

/* The Windows selfcheck's burner child: `profiler-helper --selfcheck-burn
 * <ms>` keeps one thread on the CPU for ms and exits 0 (the backend part of
 * the selfcheck attaches to it, so its target is not the process consuming
 * the trace). `--selfcheck-burn <ms> <parent pid>`: it also exits (1) when
 * the selfcheck, parent_pid, is gone. Windows only
 * (src/capture/windows/selfcheck_win.c). */
int backend_native_selfcheck_burn(uint32_t ms, uint32_t parent_pid);



/* `profiler-helper --selftest` (root, or elevated on Windows): the compatibility check of src/capture/selftest.h
 * against the real backend: launches a built-in workload of known shape as
 * user (the invoking user, never root or elevated), captures it and prints
 * PASS, FAIL or SKIP per claim (selftest.h) with the OS version; then attaches
 * to a running workload (macOS: one that refuses debuggers). On Windows user
 * is only compared with the launch parent, an unelevated explorer.exe of the
 * same account. Returns 0 when no claim failed, 1 when one
 * did, 2 when not root or not elevated, 3 when another tool holds the trace
 * session. Defined in src/capture/<os>/ (macos/selftest_macos.c,
 * windows/selftest_windows.c). */
int backend_native_selftest(const OsUser *user);

/* The selftest's workload: `profiler-helper --selftest-workload <mode> <ms>`,
 * argv being mode and ms. Runs as the user (refuses root, and elevation on
 * Windows), never returns on success. Defined beside backend_native_selftest. */
int backend_native_selftest_workload(int argc, char **argv);

#endif
