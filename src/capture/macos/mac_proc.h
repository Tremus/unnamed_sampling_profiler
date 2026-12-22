#ifndef CAPTURE_MACOS_MAC_PROC_H
#define CAPTURE_MACOS_MAC_PROC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "capture/backend.h"

/* The process side of the macOS backend: launching
 * the target held and as the user, ownership checks, exit watching and the
 * thread list at attach. An ops table so tests can replace single calls; the
 * real one is mac_proc_real() (mac_proc.c), which needs no root for anything a
 * test does with it (launch as self, check its own processes).
 *
 * Launch, held. spawn_held forks a child that, before anything else, resets
 * every signal to its default (the helper's restore guard and its SIGPIPE
 * SIG_IGN must not reach the target), closes every inherited descriptor above
 * 2 except its two pipes at once (a held child holds nothing of the helper:
 * socket, listener, flock), drops to spec->user's uid and gid (os_user_uid,
 * os_user_gid, read before the fork) and the user's groups (as root:
 * setgroups, setgid, setuid, then checks that the real and effective ids are
 * the user's and that setuid(0) fails; not as root: the ids must already be
 * spec's), changes to spec->cwd as the user, reports "ready" and waits on its
 * release pipe. One byte releases it: it execve()s spec->path with spec->argv
 * and spec->envp exactly (no PATH search). EOF on the release pipe (the
 * backend gave up, or the helper died) makes it _exit(125) without executing,
 * so a held child never outlives a dead helper. A released target is never
 * reaped here: it stays the helper's child, and the helper's connection
 * SIGTERMs it on disconnect and then reaps it (helper.c). The child calls only
 * async-signal-safe functions; the group list is looked up before the fork.
 * Every failure is reported on the status pipe as (stage, errno) and the
 * child _exits; the status pipe is close-on-exec, so EOF after the release
 * means the exec happened. */

typedef enum {
    MAC_STAGE_READY = 0, /* held, waiting for the release */
    MAC_STAGE_SETUP = 1, /* pipes, fork, signals */
    MAC_STAGE_IDS   = 2, /* dropping to the user's uid, gid, groups */
    MAC_STAGE_CHDIR = 3, /* changing to the working directory */
    MAC_STAGE_EXEC  = 4  /* execve */
} MacLaunchStage;

typedef struct {
    int32_t pid;
    int     release_fd; /* write end; -1 once released or discarded */
    int     status_fd;  /* read end; -1 once closed */
} MacHeld;

typedef void (*MacThreadFn)(void *arg, uint64_t tid, const char *name);

typedef struct MacProc {
    /* Fork the target held. 0, or an errno with *stage saying where it failed;
     * on failure no child is left. */
    int  (*spawn_held)(const LaunchSpec *spec, MacHeld *h, int *stage);
    /* Release it and wait (up to MAC_EXEC_WAIT_MS) for the exec. 0 with
     * *stage MAC_STAGE_EXEC when it exec'd, 0 with MAC_STAGE_READY when it is
     * still in execve at the timeout; else the errno of the failed execve
     * (*stage MAC_STAGE_EXEC) and the child has been reaped. */
    int  (*release)(MacHeld *h, int *stage);
    /* Give up a held child: close the release pipe (it exits), reap it. */
    void (*discard)(MacHeld *h);
    /* 1: pid's real, effective and saved uids are all uid (nonzero) and it is
     * not set-id tainted (P_SUGID); 0: not, or it cannot be read (fail
     * closed); -1: no such process (zombies are still found). */
    int  (*belongs)(uint32_t pid, uint32_t uid);
    /* pid's real uid; 0 or an errno (ESRCH when gone). */
    int  (*owner)(uint32_t pid, uint32_t *ruid);
    /* Watch pid for its exit. 0 with *handle set, or an errno (ESRCH: gone). */
    int  (*watch)(uint32_t pid, int *handle);
    bool (*exited)(int handle); /* the watched process has exited (no wait) */
    void (*unwatch)(int handle);
    /* The executable's path; 0 or an errno. */
    int  (*exec_path)(uint32_t pid, char *buf, size_t cap);
    /* Every thread of pid, from its task port, with its name ("" when none).
     * 0, or an errno when the task port is refused (EPERM) or the process is
     * gone; fn is then not called. */
    int  (*threads)(uint32_t pid, MacThreadFn fn, void *arg);
} MacProc;

#define MAC_READY_WAIT_MS 5000u /* spawn_held: longest wait for "ready" */
#define MAC_EXEC_WAIT_MS  5000u /* release: longest wait for the exec */

const MacProc *mac_proc_real(void);

#endif
