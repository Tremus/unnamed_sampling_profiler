#include "posix_priv.h"

#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__
#include <libproc.h>
#include <mach-o/dyld.h>
#elif defined(__GLIBC__) && !__GLIBC_PREREQ(2, 34)
#error "os_proc_spawn needs posix_spawn_file_actions_addclosefrom_np (glibc 2.34)"
#endif

#include "base/os_proc.h"
#include "base/os_thread.h"
#include "base/os_time.h"

extern char **environ;

static void proc_clear(OsProc *p)
{
    p->h = -1;
    p->pid = 0;
}

/* From feed.c's posix_spawnp, with two deliberate changes: no PATH search, and every fd but 0, 1, 2 is closed in the child. */
OsError os_proc_spawn(OsProc *p, const char *path, const char *const *argv)
{
    proc_clear(p);
    if (!path || !*path || !argv || !argv[0]) return OS_ERR_BAD_PATH;
    posix_spawn_file_actions_t fa;
    int rc = posix_spawn_file_actions_init(&fa);
    if (rc != 0) return os_err_from_errno(rc);
#ifdef __APPLE__
    posix_spawnattr_t attr;
    rc = posix_spawnattr_init(&attr);
    if (rc != 0) { posix_spawn_file_actions_destroy(&fa); return os_err_from_errno(rc); }
    rc = posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
    for (int fd = 0; rc == 0 && fd <= 2; fd++) rc = posix_spawn_file_actions_addinherit_np(&fa, fd);
    pid_t pid = 0;
    if (rc == 0) rc = posix_spawn(&pid, path, &fa, &attr, (char *const *)argv, environ);
    posix_spawnattr_destroy(&attr);
#else
    rc = posix_spawn_file_actions_addclosefrom_np(&fa, 3);
    pid_t pid = 0;
    if (rc == 0) rc = posix_spawn(&pid, path, &fa, NULL, (char *const *)argv, environ);
#endif
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) return os_err_from_errno(rc);
    p->pid = (uint32_t)pid;
    return OS_OK;
}

OsError os_proc_adopt(uint32_t pid, OsProc *p)
{
    proc_clear(p);
    if (pid == 0 || pid > (uint32_t)INT32_MAX) return OS_ERR_IO;
    p->pid = pid;
    return OS_OK;
}

/* helper.c's try_reap (waitpid WNOHANG, EINTR retried, ECHILD is reaped), and
 * feed.c's blocking waitpid. Any other waitpid error counts as "still
 * running" for a finite wait, as try_reap did, and as gone for a wait with no
 * end, so that it cannot spin or hang. */
OsProcState os_proc_wait(OsProc *p, uint32_t timeout_ms, int *exit_code)
{
    if (exit_code) *exit_code = 0;
    if (p->pid == 0) return OS_PROC_GONE;   /* spent; pid 0 would mean "any child" */
    uint64_t start = timeout_ms == OS_WAIT_FOREVER || timeout_ms == 0 ? 0 : os_mono_ms();
    for (;;) {
        int st = 0;
        pid_t r = waitpid((pid_t)p->pid, &st, timeout_ms == OS_WAIT_FOREVER ? 0 : WNOHANG);
        if (r < 0 && errno == EINTR) continue;
        if (r == (pid_t)p->pid) {
            if (exit_code) {
                if (WIFEXITED(st)) *exit_code = WEXITSTATUS(st);
                else if (WIFSIGNALED(st)) *exit_code = 128 + WTERMSIG(st);
            }
            proc_clear(p);
            return OS_PROC_EXITED;
        }
        if (r < 0 && (errno == ECHILD || timeout_ms == OS_WAIT_FOREVER)) {
            proc_clear(p);
            return OS_PROC_GONE;
        }
        if (timeout_ms == 0 || os_mono_ms() - start >= timeout_ms) return OS_PROC_RUNNING;
        os_sleep_ms(1);
    }
}

/* kill(pid, SIGTERM) as feed.c and helper.c did; pid 0 is refused because
 * kill(0, ...) signals this process's whole group. */
bool os_proc_terminate(OsProc *p)
{
    if (p->pid == 0) return false;
    return kill((pid_t)p->pid, SIGTERM) == 0;
}

void os_proc_release(OsProc *p)
{
    (void)p;   /* nothing to close: the child stays unreaped */
}

OsError os_proc_image_path(uint32_t pid, char *buf, size_t cap)
{
    char path[PATH_MAX];
    if (cap == 0) return OS_ERR_TOO_LONG;
    buf[0] = 0;
#ifdef __APPLE__
    int n = proc_pidpath((int)pid, path, sizeof path);
    if (n <= 0) return errno == ESRCH || errno == 0 ? OS_ERR_NOT_FOUND : os_err_from_errno(errno);
    path[n < (int)sizeof path ? n : (int)sizeof path - 1] = 0;
#elif defined(__linux__)
    char link[64];
    snprintf(link, sizeof link, "/proc/%u/exe", (unsigned)pid);
    ssize_t n = readlink(link, path, sizeof path);
    if (n < 0) return os_err_from_errno(errno);
    if ((size_t)n >= sizeof path) return OS_ERR_TOO_LONG;
    path[n] = 0;
#else
    (void)pid;
    (void)path;
    return OS_ERR_UNSUPPORTED;
#endif
    size_t len = strlen(path);
    if (len + 1 > cap) return OS_ERR_TOO_LONG;
    memcpy(buf, path, len + 1);
    return OS_OK;
}

OsError os_random_bytes(void *buf, size_t n)
{
    unsigned char *p = (unsigned char *)buf;
    size_t total = n;
    while (n > 0) {
        size_t chunk = n > 256 ? 256 : n; /* getentropy's limit */
        if (getentropy(p, chunk) != 0) {
            memset(buf, 0, total);
            return OS_ERR_IO;
        }
        p += chunk;
        n -= chunk;
    }
    return OS_OK;
}

OsError os_proc_self_path(char *buf, size_t cap)
{
    char path[PATH_MAX];
    if (cap == 0) return OS_ERR_TOO_LONG;
    buf[0] = 0;
#ifdef __APPLE__
    char raw[PATH_MAX];
    uint32_t size = sizeof raw;
    if (_NSGetExecutablePath(raw, &size) != 0) return OS_ERR_TOO_LONG;
    if (!realpath(raw, path)) return os_err_from_errno(errno);
#elif defined(__linux__)
    ssize_t n = readlink("/proc/self/exe", path, sizeof path);
    if (n < 0) return os_err_from_errno(errno);
    if ((size_t)n >= sizeof path) return OS_ERR_TOO_LONG;
    path[n] = 0;
#else
    (void)path;
    return OS_ERR_UNSUPPORTED;
#endif
    size_t len = strlen(path);
    if (len >= cap) return OS_ERR_TOO_LONG;
    memcpy(buf, path, len + 1);
    return OS_OK;
}

OsError os_getenv(const char *name, char *buf, size_t cap)
{
    if (cap == 0) return OS_ERR_TOO_LONG;
    buf[0] = 0;
    if (!name || !*name) return OS_ERR_BAD_PATH;
    const char *v = getenv(name);
    if (!v || !*v) return OS_ERR_NOT_FOUND;
    size_t len = strlen(v);
    if (len >= cap) return OS_ERR_TOO_LONG;
    memcpy(buf, v, len + 1);
    return OS_OK;
}

OsError os_cwd(char *buf, size_t cap)
{
    if (cap == 0) return OS_ERR_TOO_LONG;
    buf[0] = 0;
    if (!getcwd(buf, cap)) {
        buf[0] = 0;
        return errno == ERANGE ? OS_ERR_TOO_LONG : os_err_from_errno(errno);
    }
    return OS_OK;
}

OsError os_chdir(const char *path)
{
    if (!path || !*path) return OS_ERR_BAD_PATH;
    return chdir(path) == 0 ? OS_OK : os_err_from_errno(errno);
}
