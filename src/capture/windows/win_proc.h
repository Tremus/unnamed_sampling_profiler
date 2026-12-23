#ifndef CAPTURE_WINDOWS_WIN_PROC_H
#define CAPTURE_WINDOWS_WIN_PROC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/os_proc.h"
#include "base/os_user.h"
#include "capture/backend.h"

/* The process side of the Windows backend: launching the target held as the user, releasing or discarding
 * it, opening a process to attach to, and the belongs checks. No ETW here.
 * Plain C types: handles are HANDLE values in intptr_t, 0 for none. Not an
 * ops table: everything here runs unelevated on the test's own processes, so
 * the tests call it for real (tests/capture/windows/test_win_proc.c).
 *
 * Launch, held (measured with tools/spike/launch_probe.c):
 *  1. The GUI's process (os_user_process(spec->user), opened at connect with
 *     PROCESS_CREATE_PROCESS) is the parent. Its token is read again and its
 *     user SID must be the connection's.
 *  2. Environment "variant B": CreateEnvironmentBlock on an impersonation
 *     duplicate of the GUI's token (the user's own variables, not the
 *     helper's), then every "NAME=value" of spec->envp replaces the entry of
 *     that name (names compared ignoring case, as Windows does) or is added.
 *     Directory: spec->cwd, or the user's profile directory when cwd is NULL
 *     or "".
 *  3. A job with JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE, so a held child dies with
 *     the helper.
 *  4. CreateProcessW(spec->path, command line from os_argv_to_cmdline(argv))
 *     with PROC_THREAD_ATTRIBUTE_PARENT_PROCESS and
 *     PROC_THREAD_ATTRIBUTE_JOB_LIST (in the job from creation),
 *     CREATE_SUSPENDED, CREATE_UNICODE_ENVIRONMENT,
 *     EXTENDED_STARTUPINFO_PRESENT, no handles inherited, no console flags (a
 *     console program shares the GUI's console, or gets its own when the GUI
 *     has none). The thread impersonates the user (SetThreadToken with the
 *     duplicate of step 2) around the call and reverts on every path, so the
 *     image and directory are opened with the user's rights, not the
 *     helper's: an Administrators-only executable is BACKEND_ERR_LAUNCH. The
 *     child's primary token is still the GUI's, through the parent attribute.
 *  5. Before anything runs, the held child's token: user SID the
 *     connection's, not elevated (TokenElevation), integrity not above
 *     os_user_integrity(user). Else BACKEND_ERR_PERMISSION and the child is
 *     terminated. A WoW64 child (IsWow64Process2) is BACKEND_ERR_UNSUPPORTED
 *     and terminated likewise.
 * On failure no process is left: a created child is terminated and waited
 * for (up to WIN_PROC_KILL_WAIT_MS).
 *
 * Release: ResumeThread, then the job's limit cleared (LimitFlags 0, read
 * back) before the job handle is closed, so the target outlives the helper as
 * on macOS (measured with launch_probe). If clearing fails the job handle is kept (job_kept) and
 * closed by win_proc_close: the target then dies with the helper, which is
 * reported but not an error. The process handle stays in WinHeld until
 * win_proc_close; win_proc_dup_process gives the helper its own (the owned
 * target, os_proc.h).
 *
 * Strings in are UTF-8; text that is not valid UTF-8 is BACKEND_ERR_INVALID.
 * spec->path and a non-empty spec->cwd must be absolute. Every function may
 * be called from any thread; one WinHeld or WinTarget is used by one thread at
 * a time. */

typedef enum {
    WIN_STAGE_NONE = 0,
    WIN_STAGE_ARGS,          /* bad LaunchSpec (code 0) */
    WIN_STAGE_PARENT,        /* the GUI's process or token (no handle: code 0) */
    WIN_STAGE_ENV,           /* DuplicateTokenEx, CreateEnvironmentBlock */
    WIN_STAGE_CWD,           /* GetUserProfileDirectoryW */
    WIN_STAGE_JOB,           /* CreateJobObjectW, SetInformationJobObject */
    WIN_STAGE_CREATE,        /* CreateProcessW and its attribute list */
    WIN_STAGE_IMPERSONATE,   /* SetThreadToken or RevertToSelf around CreateProcessW */
    WIN_STAGE_TOKEN,         /* the held child's token: read failed (code), or
                                refused (code 0) */
    WIN_STAGE_WOW64,         /* a WoW64 process (code 0), or IsWow64Process2 failed */
    WIN_STAGE_RESUME,        /* ResumeThread */
    WIN_STAGE_OPEN           /* OpenProcess (attach) */
} WinProcStage;

/* Where a call failed and the Win32 error (GetLastError, 0 when the failure
 * is a refusal, not a system error). */
typedef struct {
    uint32_t stage; /* WinProcStage */
    uint32_t code;
} WinProcError;

/* One line for EVENT_MESSAGE and backend_native_start_error, e.g.
 * "CreateProcessW: error 2", "the target is a 32-bit (WoW64) program; only
 * x64 programs can be profiled". buf has cap bytes, cap at least 1. */
void win_proc_error_line(const WinProcError *e, char *buf, size_t cap);

typedef struct {
    uint32_t pid;
    uint32_t tid;       /* the main thread */
    intptr_t process;   /* HANDLE, full access; 0 when none */
    intptr_t thread;    /* HANDLE while held; 0 after release */
    intptr_t job;       /* HANDLE while held (and if job_kept); else 0 */
    bool     released;
    bool     job_kept;  /* release could not clear the kill limit */
} WinHeld;

#define WIN_PROC_KILL_WAIT_MS 5000u

/* Steps 1 to 5 above. BACKEND_OK with h filled and the child held;
 * BACKEND_ERR_INVALID (bad spec), _PERMISSION (no process handle in
 * spec->user, a parent of another user, or a child token refused),
 * _UNSUPPORTED (WoW64), _LAUNCH (CreateProcessW could not start the file:
 * not found, not an executable, access denied, bad directory), _SYSTEM
 * (anything else). err says where. h is zeroed on failure. */
BackendStatus win_proc_launch_held(const LaunchSpec *spec, WinHeld *h, WinProcError *err);

/* Resume the held child and clear the job's limit. On failure of
 * ResumeThread the child is discarded (BACKEND_ERR_SYSTEM). */
BackendStatus win_proc_release(WinHeld *h, WinProcError *err);

/* Give up a child that was not released: TerminateProcess (exit code 125, as
 * the macOS held child's), wait up to WIN_PROC_KILL_WAIT_MS, close every
 * handle. After release it terminates the target the same way. Safe on a
 * zeroed WinHeld. */
void win_proc_discard(WinHeld *h);

/* Close the handles of a released target, which keeps running (unless
 * job_kept). Safe on a zeroed WinHeld. */
void win_proc_close(WinHeld *h);

/* A second handle on a process (SYNCHRONIZE, PROCESS_TERMINATE,
 * PROCESS_QUERY_LIMITED_INFORMATION) as an OsProc for the helper's owned
 * target; it is the helper's to wait on and release. */
bool win_proc_dup_process(intptr_t process, uint32_t pid, OsProc *out);

/* The COFF TimeDateStamp of the image mapped at base in process pid, read
 * from its headers in the process's memory (a PROCESS_VM_READ handle opened
 * and closed in the call); 0 when it cannot be read. For the attach seed:
 * user-mode Image/DCStart records carry TimeDateStamp 0. The caller
 * holds the process open, so pid is not reused. Reads memory only, never a
 * file. */
uint32_t win_proc_image_tds(uint32_t pid, uint64_t base);

/* A process to attach to, held open by handle so its pid is not reused while
 * the capture runs. */
typedef struct {
    uint32_t pid;
    intptr_t process; /* SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION */
} WinTarget;

/* Open pid for an attach and make the belongs check of
 * backend_native_belongs again on the opened handle (the helper's own check
 * was on the bare pid). user is CaptureConfig.user (backend.h); NULL is
 * BACKEND_ERR_PERMISSION, so the backend's attach passes cfg->user as it is (and
 * refuses a NULL one before anything else, as launch does; it gives the same
 * user to win_proc_belongs_init, whose check then fails closed on NULL).
 * BACKEND_ERR_NO_PROCESS (no such pid), _PERMISSION (no user, cannot be
 * opened, or does not belong), _UNSUPPORTED (WoW64), _INVALID (pid 0). t is
 * zeroed on failure. */
BackendStatus win_proc_open(uint32_t pid, const OsUser *user, WinTarget *t, WinProcError *err);
void          win_proc_target_close(WinTarget *t);

/* The executable's Win32 path (QueryFullProcessImageNameW) in UTF-8. */
bool win_proc_exe_path(intptr_t process, char *buf, size_t cap);

/* Has the process ended? No wait. *code (may be NULL) its exit code. */
bool win_proc_exited(intptr_t process, uint32_t *code);

/* The belongs rule on a token's facts: true when the SID is
 * the user's and the integrity is not above bound; with need_unelevated (the
 * launch check) an elevated token is refused too. */
bool win_proc_token_ok(bool same_sid, bool elevated, uint32_t integrity, uint32_t bound, bool need_unelevated);

/* ---- Followed children (decode.h EtwDecodeConfig.belongs). The decoder asks once per child, up to 5 s after its
 * Process/Start, so the pid may have been reused. win_proc_belongs_at opens
 * the pid and requires, failing closed:
 *  - its creation time (GetProcessTimes), converted to QPC with a QPC and
 *    precise wall-clock pair taken at the call, within tolerance_ns of
 *    start_ts (the Process/Start's raw QPC). Measured, unelevated: the
 *    creation time lies inside the CreateProcessW call, 0.27 to 1.8 ms after a
 *    QPC read just before it, and the call takes 1.4 to 13 ms (40 runs). The
 *    gap to ETW's Process/Start stamp is not measured (it needs a session):
 *    max_diff_ns records it for an elevated run;
 *  - its parent pid (NtQueryInformationProcess ProcessBasicInformation,
 *    InheritedFromUniqueProcessId, read from the open handle) equal to
 *    parent_pid; a read failure fails closed, and parent_pid 0 never
 *    matches;
 *  - backend_native_belongs's token rule against user.
 * Returns 1 belongs, 0 not (or anything unreadable), -1 the process is gone
 * (cannot be opened: ERROR_INVALID_PARAMETER); the decoder excludes the child
 * on anything but 1. */
typedef struct {
    OsUser   user;          /* a copy of the connection's (borrows its handle) */
    uint64_t qpc_freq;      /* ticks per second */
    uint64_t tolerance_ns;  /* 0 = WIN_PROC_BIRTH_TOLERANCE_NS */
    /* Counters, for the helper's log and the selfcheck. */
    uint32_t checked, passed, gone, time_mismatch, parent_mismatch, token_refused;
    uint64_t max_diff_ns;   /* largest |creation - start_ts| among passes */
} WinBelongsCtx;

#define WIN_PROC_BIRTH_TOLERANCE_NS 50000000ull /* 50 ms */

void win_proc_belongs_init(WinBelongsCtx *c, const OsUser *user, uint64_t qpc_freq);
int  win_proc_belongs_at(void *ctx, uint32_t pid, uint32_t parent_pid, uint64_t start_ts);

/* The process's creation time as QPC (the conversion belongs_at uses). */
bool win_proc_birth_qpc(intptr_t process, uint64_t qpc_freq, uint64_t *qpc);

#endif
