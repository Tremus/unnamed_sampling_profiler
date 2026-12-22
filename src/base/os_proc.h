#ifndef BASE_OS_PROC_H
#define BASE_OS_PROC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/os_file.h"

/* Child processes and process-wide state. POSIX in
 * src/base/posix/os_proc.c, Win32 in src/base/win32/os_proc.c.
 *
 * This is for the GUI starting the fake helper, the helper waiting on and
 * ending targets it owns, and tests. The helper's held launch of a target as
 * the user (fork and exec on macOS, CreateProcess with a parent attribute on
 * Windows) belongs to the capture backend, not here.
 *
 * Strings are UTF-8 in and out, as in os_file.h; errors are OsError with
 * out-values cleared on failure. Every function may be called from any thread
 * except os_chdir, which changes state the whole process shares. One OsProc is
 * used by one thread at a time. */

/* A child: the pid on POSIX; the process HANDLE (h) and pid on Windows. Owning
 * an OsProc keeps the pid from being reused (an unreaped child on POSIX, an
 * open handle on Windows) until os_proc_wait reports it gone. */
typedef struct { intptr_t h; uint32_t pid; } OsProc;

typedef enum {
    OS_PROC_RUNNING = 0,  /* still running after the timeout */
    OS_PROC_EXITED,       /* ended and reaped (POSIX) or its handle closed (Windows) */
    OS_PROC_GONE          /* not a child of ours (ECHILD), or already reaped: nothing to wait for */
} OsProcState;

#define OS_WAIT_FOREVER UINT32_MAX

/* Start path with argv (argv[0] first, NULL-ended), inheriting this process's
 * environment, working directory and standard handles; no other handle is
 * inherited. path is used as given: PATH is not searched, so pass an absolute
 * path (os_proc_self_path gives this program's). On Windows the command line
 * is argv joined by os_argv_to_cmdline. */
OsError os_proc_spawn(OsProc *p, const char *path, const char *const *argv);

#ifndef _WIN32
/* Take over a child that something else in this process forked (the macOS
 * backend): wraps the pid. Safe only because an unreaped child's pid cannot
 * be reused; the caller must know the pid is a live child it owns. POSIX only:
 * on Windows a bare pid can be reused at any time, and opening it could make
 * the elevated helper end an unrelated process, so the backend hands over the
 * process handle it created as an OsProc instead (W2). */
OsError os_proc_adopt(uint32_t pid, OsProc *p);
#endif

/* Wait up to timeout_ms (0: just look; OS_WAIT_FOREVER) for the child to end.
 * On OS_PROC_EXITED *exit_code (if not NULL) is its exit status (on POSIX the
 * status for a normal exit, 128 + the signal for a killed one) and p is spent:
 * it must not be waited on or ended again. Interrupts are retried. */
OsProcState os_proc_wait(OsProc *p, uint32_t timeout_ms, int *exit_code);

/* Ask the child to end: SIGTERM on POSIX (it may clean up), TerminateProcess
 * with exit code 1 on Windows (it cannot). Does not wait; follow with
 * os_proc_wait. False if the child could not be signalled (already gone). */
bool os_proc_terminate(OsProc *p);

/* Close a handle without waiting (Windows); nothing on POSIX, where the child
 * stays unreaped. For a child left running on purpose. */
void os_proc_release(OsProc *p);

/* The absolute path of this program's executable (_NSGetExecutablePath then
 * realpath, /proc/self/exe, GetModuleFileNameW). */
OsError os_proc_self_path(char *buf, size_t cap);

/* The absolute path of the program a running process executes, as UTF-8 (the
 * GUI names an external process with it). Windows:
 * QueryFullProcessImageNameW on a PROCESS_QUERY_LIMITED_INFORMATION handle.
 * macOS: proc_pidpath. Elsewhere: the target of /proc/<pid>/exe. A process that
 * is gone or may not be queried is OS_ERR_NOT_FOUND or OS_ERR_DENIED; buf is
 * "" on failure. */
OsError os_proc_image_path(uint32_t pid, char *buf, size_t cap);

/* Fill buf with n bytes from the system's cryptographic generator
 * (BCryptGenRandom on Windows, getentropy elsewhere). For names an attacker
 * must not guess. OS_ERR_IO on failure; buf is then zeroed. */
OsError os_random_bytes(void *buf, size_t n);

/* An environment variable as UTF-8 (GetEnvironmentVariableW on Windows, so
 * not the ANSI code page that getenv gives there). Missing or empty is
 * OS_ERR_NOT_FOUND. */
OsError os_getenv(const char *name, char *buf, size_t cap);

/* The working directory (absolute), and changing it. os_chdir is for tests:
 * no other thread may be using relative paths while it runs. */
OsError os_cwd(char *buf, size_t cap);
OsError os_chdir(const char *path);

#ifdef _WIN32
/* Start path elevated, in its own console with the window hidden (SW_HIDE:
 * the user never sees or types into it), with params as its command line
 * after the program (NULL: none) and its directory as the working directory:
 * ShellExecuteExW with verb "runas", one UAC prompt.
 * Returns when the prompt is answered and the process created, not when it has
 * finished starting. OS_ERR_DENIED if the user declined the prompt or the policy
 * refused; OS_ERR_NOT_FOUND if path is not there. The child is not waited on.
 * A path that is not
 * absolute (drive or UNC) is OS_ERR_BAD_PATH: an elevated start is never resolved
 * against the working directory or PATH. COM is initialised for the call and
 * released after it (the shell asks for it). Windows only. */
OsError os_proc_start_elevated(const char *path, const char *params);

/* argv as one command line that CommandLineToArgvW and the MSVC runtime split
 * back into exactly argv (quotes around an argument with a space, tab, or
 * quote, or an empty one; backslashes doubled only before a quote or the
 * closing quote). False, with buf "", if it does not fit. Windows only: on
 * POSIX argv is passed as it is. */
bool os_argv_to_cmdline(const char *const *argv, char *buf, size_t cap);
#endif

#endif
