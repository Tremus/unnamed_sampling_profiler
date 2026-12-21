/* T1f: the real KdSys proc_info (kd_sys_macos.c) on processes this test owns,
 * unprivileged: itself, and an exited child that is not reaped yet (a
 * zombie), which the set-id check must still be able to read. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "capture/macos/kd_sys.h"

static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

int test_macos_proc_info(void)
{
    failures = 0;
    const KdSys *sys = kd_sys_macos();
    CHECK(sys->proc_info != NULL && sys->kd_threadmap != NULL);
    if (!sys->proc_info) return failures;
    static KdProcInfo self, zombie;
    uint32_t me = (uint32_t)getuid();
    CHECK(sys->proc_info(sys->ctx, (int32_t)getpid(), &self) == 0);
    CHECK(self.ruid == me && self.euid == (uint32_t)geteuid() && self.svuid == me && self.uniqueid != 0);
    CHECK(self.path_len > 0 && self.path[0] == '/');

    pid_t pid = fork();
    if (pid == 0) {
        _exit(0);
    }
    CHECK(pid > 0);
    if (pid > 0) {
        /* wait until it is a zombie without reaping it */
        siginfo_t si;
        memset(&si, 0, sizeof si);
        CHECK(waitid(P_PID, (id_t)pid, &si, WEXITED | WNOWAIT) == 0);
        CHECK(sys->proc_info(sys->ctx, (int32_t)pid, &zombie) == 0);
        CHECK(zombie.ruid == me && zombie.svuid == me && zombie.uniqueid != 0 && zombie.uniqueid != self.uniqueid);
        CHECK(zombie.path_len == 0); /* proc_pidpath cannot read a zombie: left empty */
        int st;
        CHECK(waitpid(pid, &st, 0) == pid);
        CHECK(sys->proc_info(sys->ctx, (int32_t)pid, &zombie) == ESRCH); /* reaped: gone */
    }
    if (failures) fprintf(stderr, "proc_info test: %d check(s) failed\n", failures);
    return failures;
}
