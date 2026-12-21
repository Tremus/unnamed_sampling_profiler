/* Throwaway probe (needs root): force a kdebug buffer overflow and print the lost-events record.
 *   cc -o /tmp/kdebug_lost tools/spike/kdebug_lost.c && sudo /tmp/kdebug_lost
 * WARNING: the first KDREMOVE resets any running ktrace session (tailspin, kperf_spike, Instruments).
 * ktrace keeps running after its owner exits (kern_ktrace.c:37-38), so this probe removes on every exit
 * path and on SIGINT. "sudo /tmp/kdebug_lost cleanup" only does KDREMOVE, to recover a stuck session.
 * Optional argument: nowrap (KDBG_NOWRAP, expect NO lost record). Prints every event whose id is
 * in DBG_TRACE (0x07......) plus counts. Expected: id 0x07020008, arg1 0 or 1, cpuid set when arg1 is 1. */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <sys/sysctl.h>
#include <sys/kdebug.h>

typedef struct { uint64_t timestamp; uintptr_t arg1, arg2, arg3, arg4, arg5; uint32_t debugid, cpuid; uintptr_t unused; } kd_buf;

static int ctl(int op, int value)
{
    int mib[4] = { CTL_KERN, KERN_KDEBUG, op, value };
    return sysctl(mib, 4, NULL, NULL, NULL, 0);
}

static void cleanup(void) { ctl(KERN_KDENABLE, 0); ctl(KERN_KDREMOVE, 0); }
static void on_sigint(int sig) { (void)sig; cleanup(); _exit(130); }

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "cleanup")) { cleanup(); return 0; }
    int nowrap = argc > 1 && !strcmp(argv[1], "nowrap");
    if (geteuid() != 0) { fprintf(stderr, "run as root\n"); return 1; }
    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);
    ctl(KERN_KDREMOVE, 0);
    atexit(cleanup);
    int rc = 1;
    kd_buf *buf = NULL;
    if (nowrap) ctl(KERN_KDEFLAGS, 0x0002 /* KDBG_NOWRAP, kdebug_private.h */);
    /* The kernel rounds the request up to at least (kdebug cpus + 16 coprocs)*4*2048 events
     * (create_buffers_trace, kdebug.c:~542-548), so 4096 alone does not guarantee overflow:
     * the load loop below must produce more events than that. */
    if (ctl(KERN_KDSETBUF, 4096) != 0 || ctl(KERN_KDSETUP, 0) != 0) { perror("setbuf/setup"); goto out; }
    if (ctl(KERN_KDENABLE, 1) != 0) { perror("enable"); goto out; }
    /* Load: getppid() is a plain syscall stub (getpid() is cached in user space and logs nothing); it logs two events (EXCP_SC) because no typefilter is set,
     * so every class passes. */
    time_t end = time(NULL) + 2;
    while (time(NULL) < end) for (int i = 0; i < 100000; i++) (void)getppid();
    ctl(KERN_KDENABLE, 0);
    size_t cap = 1 << 18;
    buf = malloc(cap * sizeof *buf);
    if (!buf) goto out;
    unsigned long total = 0, lost = 0;
    for (;;) {
        int mib[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDREADTR };
        size_t size = cap * sizeof *buf;
        if (sysctl(mib, 3, buf, &size, NULL, 0) != 0) { perror("read"); break; }
        if (size == 0) break;
        for (size_t i = 0; i < size; i++) {
            total++;
            if ((buf[i].debugid & 0xfffffffcu) == TRACE_LOST_EVENTS) {
                lost++;
                printf("LOST debugid 0x%08x flags 0x%x arg1 %lu cpu %u time %llu\n", buf[i].debugid,
                       buf[i].debugid & 3, (unsigned long)buf[i].arg1, buf[i].cpuid,
                       (unsigned long long)buf[i].timestamp);
            }
        }
    }
    printf("%lu events read, %lu lost records (mode: %s)\n", total, lost, nowrap ? "nowrap" : "wrap");
    rc = 0;
out:
    free(buf);
    return rc; /* atexit(cleanup) runs KDENABLE 0 + KDREMOVE */
}
