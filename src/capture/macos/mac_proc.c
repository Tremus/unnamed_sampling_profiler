/* The process side of the macOS backend: see mac_proc.h. macOS only
 * (libproc, Mach); no kperf or kdebug here. */
#define _DARWIN_C_SOURCE 1 /* getgrouplist, F_SETNOSIGPIPE, NSIG under -std=c99 */

#include "capture/macos/mac_proc.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <string.h>
#include <sys/event.h>
#include <sys/param.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <libproc.h>
#include <mach/mach.h>
#include <sys/proc_info.h>

/* ------------------------------------------------------------- reaping */

/* A child that never exec'd (discard, failed exec) is reaped here at once. A
 * released target is the helper's to reap (helper.c), after its SIGTERM. */
static void wait_child(int32_t pid)
{
    int st;
    while (waitpid((pid_t)pid, &st, 0) < 0 && errno == EINTR) {}
}

/* ------------------------------------------------------------- launch */

/* One report from the child: (stage, errno). 8 bytes, below PIPE_BUF, so a
 * read gets all of it or EOF. */
static void child_report(int fd, int stage, int err)
{
    int rep[2] = { stage, err };
    ssize_t w;
    do w = write(fd, rep, sizeof rep); while (w < 0 && errno == EINTR);
}

/* 1: a report was read; 0: EOF; -1: timeout or error. */
static int read_report(int fd, int rep[2], uint32_t timeout_ms)
{
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t spent = (int64_t)(now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000;
        if (spent >= (int64_t)timeout_ms) return -1;
        struct pollfd p = { fd, POLLIN, 0 };
        int r = poll(&p, 1, (int)((int64_t)timeout_ms - spent));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        ssize_t n = read(fd, rep, 2 * sizeof(int));
        if (n < 0 && errno == EINTR) continue;
        if (n == 0) return 0;
        return n == (ssize_t)(2 * sizeof(int)) ? 1 : -1;
    }
}

/* The forked child. Only async-signal-safe calls: the helper may have other
 * threads (kperf.framework), and nothing of the helper may run here: not its
 * restore guard (atexit, fatal-signal handlers), not stdio. */
static void child_main(const LaunchSpec *spec, uid_t uid, gid_t gid, bool root, const gid_t *groups, int ngroups,
                       int rel_fd, int st_fd)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    for (int s = 1; s < NSIG; s++)
        if (s != SIGKILL && s != SIGSTOP) sigaction(s, &sa, NULL);
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);

    /* Drop every descriptor of the helper now (socket, listener, flock, trace
     * state), not at exec: a held child must hold nothing of it. */
    int maxfd = getdtablesize();
    if (maxfd < 0 || maxfd > 65536) maxfd = 65536;
    for (int fd = 3; fd < maxfd; fd++)
        if (fd != rel_fd && fd != st_fd) close(fd);

    if (root) {
        if (setgroups(ngroups, groups) != 0) { child_report(st_fd, MAC_STAGE_IDS, errno); _exit(126); }
        if (setgid(gid) != 0) { child_report(st_fd, MAC_STAGE_IDS, errno); _exit(126); }
        if (setuid(uid) != 0) { child_report(st_fd, MAC_STAGE_IDS, errno); _exit(126); }
        /* Root must be gone for good: real, effective and saved uid. */
        if (setuid(0) == 0 || seteuid(0) == 0) { child_report(st_fd, MAC_STAGE_IDS, EPERM); _exit(126); }
    }
    if (getuid() != uid || geteuid() != uid || getgid() != gid || getegid() != gid) {
        child_report(st_fd, MAC_STAGE_IDS, EPERM);
        _exit(126);
    }
    if (chdir(spec->cwd) != 0) { child_report(st_fd, MAC_STAGE_CHDIR, errno); _exit(126); }

    child_report(st_fd, MAC_STAGE_READY, 0);
    char go = 0;
    ssize_t n;
    do n = read(rel_fd, &go, 1); while (n < 0 && errno == EINTR);
    if (n != 1) _exit(125); /* EOF: the backend gave up or the helper died */
    close(rel_fd);
    execve(spec->path, (char *const *)(uintptr_t)spec->argv, (char *const *)(uintptr_t)spec->envp);
    child_report(st_fd, MAC_STAGE_EXEC, errno);
    _exit(127);
}

static void real_discard(MacHeld *h)
{
    if (h->release_fd >= 0) close(h->release_fd); /* EOF: the child exits */
    if (h->status_fd >= 0) close(h->status_fd);
    h->release_fd = h->status_fd = -1;
    if (h->pid > 0) {
        kill((pid_t)h->pid, SIGKILL); /* never exec'd: nothing of the user's is lost */
        wait_child(h->pid);
    }
    h->pid = 0;
}

static void cloexec(int fd) { fcntl(fd, F_SETFD, FD_CLOEXEC); }

static int real_spawn_held(const LaunchSpec *spec, MacHeld *h, int *stage)
{
    *stage = MAC_STAGE_SETUP;
    h->pid = 0;
    h->release_fd = h->status_fd = -1;
    if (!spec || !spec->path || !spec->path[0] || !spec->argv || !spec->envp || !spec->cwd || !spec->cwd[0])
        return EINVAL;
    if (!spec->user) { *stage = MAC_STAGE_IDS; return EPERM; }
    /* The connection's user (base/os_user.h), read before the fork. */
    uint32_t suid = os_user_uid(spec->user), sgid = os_user_gid(spec->user);
    if (suid == 0 || sgid == 0) { *stage = MAC_STAGE_IDS; return EPERM; }

    /* The groups are looked up here, before the fork: directory services are
     * not safe in the child. */
    bool root = geteuid() == 0;
    gid_t groups[NGROUPS_MAX];
    int ngroups = 0;
    if (root) {
        struct passwd pw, *res = NULL;
        char buf[4096];
        if (getpwuid_r((uid_t)suid, &pw, buf, sizeof buf, &res) == 0 && res) {
            int gl[NGROUPS_MAX], n = NGROUPS_MAX;
            getgrouplist(res->pw_name, (int)sgid, gl, &n); /* -1 when cut short: keep what fits */
            if (n > NGROUPS_MAX) n = NGROUPS_MAX;
            for (int i = 0; i < n; i++) groups[ngroups++] = (gid_t)gl[i];
        }
        if (ngroups == 0) groups[ngroups++] = (gid_t)sgid;
    } else if (getuid() != (uid_t)suid || geteuid() != (uid_t)suid || getgid() != (gid_t)sgid ||
               getegid() != (gid_t)sgid) {
        *stage = MAC_STAGE_IDS; /* not root: only our own identity */
        return EPERM;
    }

    int rel[2], st[2];
    if (pipe(rel) != 0) return errno;
    if (pipe(st) != 0) {
        int e = errno;
        close(rel[0]);
        close(rel[1]);
        return e;
    }
    cloexec(rel[0]);
    cloexec(rel[1]);
    cloexec(st[0]);
    cloexec(st[1]);
    fcntl(rel[1], F_SETNOSIGPIPE, 1);
    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        close(rel[0]); close(rel[1]); close(st[0]); close(st[1]);
        return e;
    }
    if (pid == 0) {
        close(rel[1]); /* else the child would hold its own release pipe open */
        close(st[0]);
        child_main(spec, (uid_t)suid, (gid_t)sgid, root, groups, ngroups, rel[0], st[1]);
        _exit(127);
    }
    close(rel[0]);
    close(st[1]);
    h->pid = (int32_t)pid;
    h->release_fd = rel[1];
    h->status_fd = st[0];

    int rep[2] = { 0, 0 };
    int r = read_report(h->status_fd, rep, MAC_READY_WAIT_MS);
    if (r == 1 && rep[0] == MAC_STAGE_READY) {
        *stage = MAC_STAGE_READY;
        return 0;
    }
    int err = ETIMEDOUT;
    if (r == 1) {
        *stage = rep[0];
        err = rep[1] ? rep[1] : EIO;
    } else if (r == 0) {
        err = ECHILD; /* died before saying anything */
    }
    real_discard(h);
    return err;
}

static int real_release(MacHeld *h, int *stage)
{
    *stage = MAC_STAGE_READY;
    if (h->pid <= 0 || h->release_fd < 0) return EINVAL;
    char go = 'g';
    ssize_t w;
    do w = write(h->release_fd, &go, 1); while (w < 0 && errno == EINTR);
    int werr = w == 1 ? 0 : (errno ? errno : EPIPE);
    close(h->release_fd);
    h->release_fd = -1;
    if (werr) {
        *stage = MAC_STAGE_SETUP;
        real_discard(h);
        return werr;
    }
    int rep[2] = { 0, 0 };
    int r = read_report(h->status_fd, rep, MAC_EXEC_WAIT_MS);
    close(h->status_fd);
    h->status_fd = -1;
    if (r == 1) {
        *stage = rep[0] == MAC_STAGE_READY ? MAC_STAGE_EXEC : rep[0];
        wait_child(h->pid); /* it _exits right after the report */
        h->pid = 0;
        return rep[1] ? rep[1] : EIO;
    }
    /* EOF: execve closed the close-on-exec status pipe (or the child died,
     * which the exit watch sees). Timeout: still in execve, *stage stays
     * READY; the exit watch sees it if that fails. */
    if (r == 0) *stage = MAC_STAGE_EXEC;
    return 0;
}

/* -------------------------------------------------------- inspection */

static int short_info(uint32_t pid, struct proc_bsdshortinfo *s)
{
    if (pid == 0 || pid > INT_MAX) return EINVAL;
    errno = 0;
    /* arg 1: zombies are found too (bsd/kern/proc_info.c, proc_pidinfo
     * "findzomb"), so a launched target that already exited can still be
     * checked until it is reaped. */
    int n = proc_pidinfo((int)pid, PROC_PIDT_SHORTBSDINFO, 1, s, (int)sizeof *s);
    if (n != (int)sizeof *s) return errno ? errno : EIO;
    if (s->pbsi_pid != pid) return EIO;
    return 0;
}

static int real_belongs(uint32_t pid, uint32_t uid)
{
    if (uid == 0) return 0;
    struct proc_bsdshortinfo s;
    int e = short_info(pid, &s);
    if (e) return e == ESRCH ? -1 : 0;
    if (s.pbsi_ruid != uid || s.pbsi_uid != uid || s.pbsi_svuid != uid) return 0;
    /* P_SUGID: set by a set-id exec or an id change, cleared by an exec of an
     * ordinary image (bsd/kern/kern_exec.c, exec_handle_sugid; reported as
     * PROC_FLAG_PSUGID by proc_pidshortbsdinfo). So a target we launched, which
     * changed its ids before its exec, is not tainted after it. */
    if (s.pbsi_flags & PROC_FLAG_PSUGID) return 0;
    return 1;
}

static int real_owner(uint32_t pid, uint32_t *ruid)
{
    struct proc_bsdshortinfo s;
    int e = short_info(pid, &s);
    if (e) return e;
    *ruid = s.pbsi_ruid;
    return 0;
}

static int real_watch(uint32_t pid, int *handle)
{
    if (pid == 0 || pid > INT_MAX) return EINVAL;
    int kq = kqueue();
    if (kq < 0) return errno;
    cloexec(kq);
    struct kevent ev;
    EV_SET(&ev, (uintptr_t)pid, EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, NULL);
    if (kevent(kq, &ev, 1, NULL, 0, NULL) < 0) {
        int e = errno;
        close(kq);
        return e;
    }
    *handle = kq;
    return 0;
}

static bool real_exited(int handle)
{
    struct kevent ev;
    struct timespec zero = { 0, 0 };
    int n = kevent(handle, NULL, 0, &ev, 1, &zero);
    return n > 0 && ((ev.fflags & NOTE_EXIT) || (ev.flags & EV_ERROR));
}

static void real_unwatch(int handle)
{
    if (handle >= 0) close(handle);
}

static int real_exec_path(uint32_t pid, char *buf, size_t cap)
{
    if (pid == 0 || pid > INT_MAX || cap < PROC_PIDPATHINFO_MAXSIZE) return EINVAL;
    errno = 0;
    int n = proc_pidpath((int)pid, buf, PROC_PIDPATHINFO_MAXSIZE); /* larger: EOVERFLOW */
    if (n <= 0) return errno ? errno : EIO;
    return 0;
}

static int real_threads(uint32_t pid, MacThreadFn fn, void *arg)
{
    if (pid == 0 || pid > INT_MAX) return EINVAL;
    mach_port_t task = MACH_PORT_NULL;
    if (task_for_pid(mach_task_self(), (int)pid, &task) != KERN_SUCCESS) return EPERM;
    thread_act_array_t list = NULL;
    mach_msg_type_number_t count = 0;
    if (task_threads(task, &list, &count) != KERN_SUCCESS) {
        mach_port_deallocate(mach_task_self(), task);
        return ESRCH;
    }
    /* As the spike's refresh_threads: thread_identifier_info's thread_id is
     * the 64-bit id kdebug logs (arg5). Names from proc_pidinfo. */
    for (mach_msg_type_number_t i = 0; i < count; i++) {
        thread_identifier_info_data_t info;
        mach_msg_type_number_t n = THREAD_IDENTIFIER_INFO_COUNT;
        if (thread_info(list[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&info, &n) == KERN_SUCCESS) {
            char name[MAXTHREADNAMESIZE + 1];
            name[0] = 0;
            struct proc_threadinfo ti;
            if (proc_pidinfo((int)pid, PROC_PIDTHREADID64INFO, info.thread_id, &ti, (int)sizeof ti) == (int)sizeof ti) {
                memcpy(name, ti.pth_name, MAXTHREADNAMESIZE);
                name[MAXTHREADNAMESIZE] = 0;
            }
            fn(arg, info.thread_id, name);
        }
        mach_port_deallocate(mach_task_self(), list[i]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)list, count * sizeof *list);
    mach_port_deallocate(mach_task_self(), task);
    return 0;
}

static const MacProc g_real = {
    real_spawn_held, real_release, real_discard, real_belongs, real_owner,
    real_watch, real_exited, real_unwatch, real_exec_path, real_threads,
};

const MacProc *mac_proc_real(void) { return &g_real; }

/* The uid check of real_belongs against the connection's user. */
bool backend_native_belongs(uint32_t pid, const OsUser *user)
{
    uint32_t uid = user ? os_user_uid(user) : 0;
    return uid != 0 && real_belongs(pid, uid) == 1;
}
