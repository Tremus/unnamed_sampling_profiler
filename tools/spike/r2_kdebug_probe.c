/*
 * r2_kdebug_probe.c - throwaway (R2): which dyld and interrupt events does kdebug deliver?
 * Build: cc -O1 -Wall -o /tmp/r2p/kdprobe tools/spike/r2_kdebug_probe.c
 * Run (root): sudo /tmp/r2p/kdprobe /usr/bin/true
 * Prints every DBG_DYLD/DBG_DYLD_UUID event (decoded), reassembled path strings, and the number of
 * DBG_MACH_SCHED make-runnable events that fall between an interrupt START and END on their CPU.
 * Layouts follow xnu-12377.121.6 bsd/kern/kdebug.c (kernel_debug_string_internal) and
 * dyld-1378 dyld/Tracing.cpp (kdebug_trace_dyld_region).
 */
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    uint64_t timestamp; uint64_t arg1, arg2, arg3, arg4, arg5;
    uint32_t debugid, cpuid; uint64_t unused;
} kd_buf;
#define EVID(c, s, k) (((uint32_t)(c) << 24) | ((uint32_t)(s) << 16) | ((uint32_t)(k) << 2))
#define MASK 0xfffffffcu
#define TF_BYTES (256 * 256 / 8)
static void allow(uint8_t *b, unsigned c, unsigned s) { unsigned i = c << 8 | s; b[i / 8] |= (uint8_t)(1u << (i % 8)); }
static int ctl(int op, int v) { int m[4] = { CTL_KERN, KERN_KDEBUG, op, v }; return sysctl(m, 4, NULL, NULL, NULL, 0); }

typedef struct { uint64_t tid; uint64_t id; char s[1100]; size_t n; int open; } Str;
static Str strs[64];
static volatile sig_atomic_t g_owned; /* we set up a kdebug session and must remove it */
static void cleanup(void) { if (g_owned) { ctl(KERN_KDENABLE, 0); ctl(KERN_KDREMOVE, 0); g_owned = 0; } }
static void on_signal(int sig) { cleanup(); _exit(128 + sig); }
static Str *str_of(uint64_t tid) {
    for (int i = 0; i < 64; i++) if (strs[i].open && strs[i].tid == tid) return &strs[i];
    for (int i = 0; i < 64; i++) if (!strs[i].open) return &strs[i];
    return &strs[0];
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s cmd [args]\n", argv[0]); return 2; }
    /* No KDREMOVE up front: that would tear down another tool's session. EBUSY means one exists. */
    signal(SIGINT, on_signal); signal(SIGTERM, on_signal);
    if (ctl(KERN_KDSETBUF, 1 << 20)) { perror("kdebug setbuf (EPERM: need root; EBUSY: another session is active)"); return 1; }
    g_owned = 1;
    if (ctl(KERN_KDSETUP, 0)) { perror("kdebug setup"); cleanup(); return 1; }
    uint8_t tf[TF_BYTES]; memset(tf, 0, sizeof tf);
    allow(tf, 1, 0x05);   /* DBG_MACH, DBG_MACH_EXCP_INTR   */
    allow(tf, 1, 0x40);   /* DBG_MACH, DBG_MACH_SCHED       */
    allow(tf, 31, 5);     /* DBG_DYLD, DBG_DYLD_UUID        */
    allow(tf, 7, 0); allow(tf, 7, 1); /* DBG_TRACE data and string; the kernel always passes class 7 */
    int m[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDSET_TYPEFILTER }; size_t sz = TF_BYTES;
    if (sysctl(m, 3, tf, &sz, NULL, 0)) { perror("typefilter"); cleanup(); return 1; }
    ctl(KERN_KDENABLE, 1);
    pid_t pid = fork();
    if (pid == 0) { execv(argv[1], argv + 1); _exit(127); }
    int st; waitpid(pid, &st, 0);
    ctl(KERN_KDENABLE, 0);

    static kd_buf ev[1 << 20];
    int rm[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDREADTR }; size_t bytes = sizeof ev;
    if (sysctl(rm, 3, ev, &bytes, NULL, 0)) { perror("read"); cleanup(); return 1; }
    size_t n = bytes; /* event count out */
    printf("child pid %d, %zu events\n", pid, n);
    int in_intr[1024] = {0}; unsigned long intr_start = 0, intr_end = 0, mkr_total = 0, mkr_in = 0;
    for (size_t i = 0; i < n; i++) {
        kd_buf *e = &ev[i]; uint32_t id = e->debugid & MASK, cpu = e->cpuid & 1023;
        if (id == EVID(1, 5, 0)) {
            if (e->debugid & 1) { in_intr[cpu] = 1; intr_start++; } /* DBG_FUNC_START is bit 0 */
            else { in_intr[cpu] = 0; intr_end++; }
        } else if (id == EVID(1, 0x40, 0) || id == EVID(1, 0x40, 2) || id == EVID(7, 2, 2)) {
            in_intr[cpu] = 0; /* context switch, stack handoff, or lost-events record: reset this CPU */
        } else if (id == EVID(1, 0x40, 6)) { mkr_total++; mkr_in += in_intr[cpu]; }
        else if (id == EVID(7, 1, 0)) { /* TRACE_STRING_GLOBAL */
            /* START|END with arg3 == 0 is an invalidation (an empty string is never traced); START|END with
             * arg3 != 0 is a whole string of <= 16 bytes; START alone opens a longer one. */
            Str *s = str_of(e->arg5);
            int start = e->debugid & 1, end = e->debugid & 2;
            if (start && end && e->arg3 == 0) {
                printf("  string invalidated id=%#llx for debugid %#llx\n",
                       (unsigned long long)e->arg2, (unsigned long long)e->arg1);
            } else if (start) {
                s->open = 1; s->tid = e->arg5; s->id = e->arg2;
                memcpy(s->s, &e->arg3, 16); s->n = 16;
                if (end) { s->s[16] = 0; s->open = 0;
                    printf("  string id=%#llx tid=%llu \"%s\"\n", (unsigned long long)s->id,
                           (unsigned long long)e->arg5, s->s); }
            } else if (s->open) {
                if (s->n + 32 <= sizeof s->s - 1) { memcpy(s->s + s->n, &e->arg1, 32); s->n += 32; }
                if (end) { s->s[s->n] = 0; s->open = 0;
                    printf("  string id=%#llx tid=%llu \"%s\"\n", (unsigned long long)s->id,
                           (unsigned long long)e->arg5, s->s); }
            }
        } else if ((id >> 24) == 31 && ((id >> 16) & 0xff) == 5) {
            unsigned code = (id >> 2) & 0x3fff;
            printf("  DYLD code %2u t=%llu tid=%llu a1=%#llx a2=%#llx a3=%#llx a4=%#llx\n", code,
                   (unsigned long long)e->timestamp, (unsigned long long)e->arg5,
                   (unsigned long long)e->arg1, (unsigned long long)e->arg2,
                   (unsigned long long)e->arg3, (unsigned long long)e->arg4);
        }
    }
    printf("interrupt START %lu END %lu; make-runnable total %lu, inside an interrupt %lu\n",
           intr_start, intr_end, mkr_total, mkr_in);
    cleanup();
    return 0;
}
