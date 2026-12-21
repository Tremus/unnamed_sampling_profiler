/*
 * r7_probe.c - throwaway (R7): what does it cost to get stack samples for more than one process?
 *
 * Build: cc -O1 -g -Wall -Wextra -o /tmp/r7/r7_probe tools/spike/r7_children/r7_probe.c
 * Run (root, via run.sh):  r7_probe <mode> <hz> <seconds> [nproc [nowait]]
 *
 * It forks <nproc> spinner processes (default 4; dropped to SUDO_UID when set), starts kdebug with the
 * same type filter as the product and the same kperf set-up as the spike, and counts what comes out.
 *
 * modes
 *   off      kdebug on, kperf sampling never started: baseline for spinner throughput and CPU.
 *   single   both actions filtered to spinner 0 (the spike's set-up).
 *   all      both actions filtered to -1 (every process).
 *   task     both actions filtered with kperf_action_filter_set_by_task(spinner 0's task port).
 *   multi    one timer + one action per spinner (filter pid i); the lazy wait action (only one exists)
 *            stays on -1.
 *   rotate   one timer, its action's filter moved to the next spinner every read (about 10 ms) while
 *            sampling runs; the wait action stays on -1.
 *   limits   no capture: asks the kernel what it allows (counts, changes while sampling).
 *   reset    kperf_reset, kdebug off, remove the buffer (clean-up after a killed run).
 * nowait: leave the lazy wait stacks off.
 *
 * Output: one block of "key value" lines, nothing else on stdout.
 * Private interfaces: xnu osfmk/kperf (kperfbsd.c, action.c, kptimer.c), bsd/kern/kdebug.c.
 */
#include <dlfcn.h>
#include <errno.h>
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    uint64_t timestamp, arg1, arg2, arg3, arg4, arg5;
    uint32_t debugid, cpuid;
    uint64_t unused;
} kd_buf;
typedef struct {
    int nkdbufs, nolog;
    unsigned int flags;
    int nkdthreads, bufid;
} kbufinfo_t;
typedef struct {
    uint64_t thread;
    int32_t  valid;
    char     command[20];
} kd_threadmap;

#define EVID(c, s, k) (((uint32_t)(c) << 24) | ((uint32_t)(s) << 16) | ((uint32_t)(k) << 2))
#define MASK 0xfffffffcu
#define TF_BYTES (256 * 256 / 8)
#define EV_NEWTHREAD EVID(7, 0, 1)
#define EV_LOST      EVID(7, 2, 2)
#define EV_GEN       EVID(37, 0, 0)
#define EV_UHDR      EVID(37, 2, 6)
#define EV_LZ_WAIT   EVID(37, 9, 1)

static int      (*k_action_count_set)(uint32_t);
static int      (*k_action_samplers_set)(uint32_t, uint32_t);
static int      (*k_filter_pid)(uint32_t, int32_t);
static int      (*k_filter_task)(uint32_t, int32_t);
static int      (*k_timer_count_set)(uint32_t);
static int      (*k_timer_period_set)(uint32_t, uint64_t);
static int      (*k_timer_action_set)(uint32_t, uint32_t);
static int      (*k_lazy_wait_action_set)(uint32_t);
static int      (*k_lazy_wait_threshold_set)(uint64_t);
static int      (*k_sample_set)(uint32_t);
static int      (*k_reset)(void);
static uint64_t (*k_ns_to_ticks)(uint64_t);

static volatile sig_atomic_t g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }

static bool load_kperf(void)
{
    void *h = dlopen("/System/Library/PrivateFrameworks/kperf.framework/kperf", RTLD_LAZY);
    if (!h) return false;
    struct { const char *n; void **f; } s[] = {
        { "kperf_action_count_set", (void **)&k_action_count_set },
        { "kperf_action_samplers_set", (void **)&k_action_samplers_set },
        { "kperf_action_filter_set_by_pid", (void **)&k_filter_pid },
        { "kperf_action_filter_set_by_task", (void **)&k_filter_task },
        { "kperf_timer_count_set", (void **)&k_timer_count_set },
        { "kperf_timer_period_set", (void **)&k_timer_period_set },
        { "kperf_timer_action_set", (void **)&k_timer_action_set },
        { "kperf_lazy_wait_action_set", (void **)&k_lazy_wait_action_set },
        { "kperf_lazy_wait_time_threshold_set", (void **)&k_lazy_wait_threshold_set },
        { "kperf_sample_set", (void **)&k_sample_set },
        { "kperf_reset", (void **)&k_reset },
        { "kperf_ns_to_ticks", (void **)&k_ns_to_ticks },
    };
    for (size_t i = 0; i < sizeof s / sizeof s[0]; i++)
        if (!(*s[i].f = dlsym(h, s[i].n))) { fprintf(stderr, "missing %s\n", s[i].n); return false; }
    return true;
}

static int kd_ctl(int op, int v) { int m[4] = { CTL_KERN, KERN_KDEBUG, op, v }; return sysctl(m, 4, NULL, NULL, NULL, 0); }
static int kd_getbuf(kbufinfo_t *i)
{
    int m[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDGETBUF };
    size_t sz = sizeof *i;
    return sysctl(m, 3, i, &sz, NULL, 0);
}
static void allow(uint8_t *b, unsigned c, unsigned s) { unsigned i = c << 8 | s; b[i / 8] |= (uint8_t)(1u << (i % 8)); }
/* xnu action.c kperf_action_set_count: EINVAL when count < the current count (shrinking is a TODO), and
 * kperf_reset does not shrink it. So the count only ever grows until reboot: ask for max(wanted, current). */
static int cur_actions(void)
{
    int v = -1;
    size_t sz = sizeof v;
    if (sysctlbyname("kperf.action.count", &v, &sz, NULL, 0) != 0) return -1;
    return v;
}
static int set_actions(int wanted, int *used)
{
    /* kperf.action.count is hidden from sysctl(8) and may not read, so find the count by trying upward. */
    int cur = cur_actions(), rc = -1;
    for (int n = cur > wanted ? cur : wanted; n <= 32; n++) {
        rc = k_action_count_set((uint32_t)n);
        *used = n;
        if (rc == 0) return 0;
    }
    return rc;
}
static void kd_off(void)
{
    if (k_sample_set) k_sample_set(0);
    kd_ctl(KERN_KDENABLE, 0);
    if (k_reset) k_reset();
    kd_ctl(KERN_KDREMOVE, 0);
}

/* ---- spinners ---------------------------------------------------------------------------------- */
#define MAXP 8
static volatile uint64_t *g_count; /* shared: one counter per spinner */
static pid_t g_pid[MAXP];

static volatile double g_sink;
static double work(int depth, double x)
{
    if (depth == 0) {
        for (int i = 0; i < 2000; i++) x += (double)i * 1.0000001;
        return x;
    }
    return work(depth - 1, x) + 1.0;
}

static void spinner(int idx)
{
    const char *su = getenv("SUDO_UID"), *sg = getenv("SUDO_GID");
    if (su && sg && getuid() == 0) {
        if (setgid((gid_t)strtoul(sg, NULL, 10)) != 0 || setuid((uid_t)strtoul(su, NULL, 10)) != 0) _exit(3);
    }
    alarm(40);
    for (;;) {
        if (getppid() == 1) _exit(0);
        double x = 0;
        for (int i = 0; i < 200; i++) x += work(8, x);
        g_sink += x;
        g_count[idx]++;
    }
}

/* ---- tid -> pid -------------------------------------------------------------------------------- */
#define TM (1u << 17)
static uint64_t tm_tid[TM];
static int32_t  tm_pid[TM];
static void tm_put(uint64_t tid, int32_t pid)
{
    uint32_t h = (uint32_t)((tid * 0x9E3779B97F4A7C15ull) >> 40) & (TM - 1);
    for (uint32_t n = 0; n < TM; n++, h = (h + 1) & (TM - 1)) {
        if (tm_tid[h] == tid || tm_tid[h] == 0) { tm_tid[h] = tid; tm_pid[h] = pid; return; }
    }
}
static int32_t tm_get(uint64_t tid)
{
    uint32_t h = (uint32_t)((tid * 0x9E3779B97F4A7C15ull) >> 40) & (TM - 1);
    for (uint32_t n = 0; n < TM && tm_tid[h]; n++, h = (h + 1) & (TM - 1))
        if (tm_tid[h] == tid) return tm_pid[h];
    return -1;
}

/* ---- samples by pid ---------------------------------------------------------------------------- */
typedef struct { int32_t pid; int cls; uint64_t n; } PidCount; /* cls 0 spinner, 1 same uid, 2 root, 3 other uid */
#define MAXSEEN 4096
static PidCount seen[MAXSEEN];
static int nseen;
static uint64_t unmapped_samples;
static uid_t g_uid;

static void count_sample(int32_t pid)
{
    for (int i = 0; i < nseen; i++)
        if (seen[i].pid == pid) { seen[i].n++; return; }
    if (nseen == MAXSEEN) return;
    int cls = 3;
    for (int i = 0; i < MAXP; i++) if (g_pid[i] == pid && pid > 0) cls = 0;
    if (cls == 3) {
        struct proc_bsdshortinfo bi;
        if (proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 1, &bi, sizeof bi) == (int)sizeof bi)
            cls = bi.pbsi_uid == g_uid ? 1 : bi.pbsi_uid == 0 ? 2 : 3;
    }
    seen[nseen++] = (PidCount){ pid, cls, 1 };
}

static double now_s(void) { static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb); return (double)mach_absolute_time() * tb.numer / tb.denom / 1e9; }

static void cpu_ticks(uint64_t *busy, uint64_t *total)
{
    host_cpu_load_info_data_t l;
    mach_msg_type_number_t n = HOST_CPU_LOAD_INFO_COUNT;
    host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, (host_info_t)&l, &n);
    *busy = (uint64_t)l.cpu_ticks[CPU_STATE_USER] + l.cpu_ticks[CPU_STATE_SYSTEM] + l.cpu_ticks[CPU_STATE_NICE];
    *total = *busy + l.cpu_ticks[CPU_STATE_IDLE];
}

static int do_limits(void)
{
    int r;
    kd_off();
    printf("limits kperf.action.count now %d (only grows until reboot)\n", cur_actions());
    r = k_action_count_set(33);
    printf("limits action_count_set(33) %d errno %d\n", r, r ? errno : 0);
    k_reset();
    printf("limits timer_count_set(8) %d\n", k_timer_count_set(8));
    k_reset();
    r = k_timer_count_set(9);
    printf("limits timer_count_set(9) %d errno %d\n", r, r ? errno : 0);
    k_reset();
    { int u; r = set_actions(2, &u); printf("limits set_actions(2) -> count %d rc %d\n", u, r); }
    printf("limits filter_by_pid(-1) %d\n", k_filter_pid(1, -1));
    printf("limits filter_by_pid(action 0) %d\n", k_filter_pid(0, 1));
    printf("limits filter_by_pid(action beyond count) %d\n", k_filter_pid((uint32_t)cur_actions() + 1, 1));
    printf("limits filter_by_task(bad port) %d\n", k_filter_task(1, 0xdeadbeef));
    k_timer_count_set(1);
    k_action_samplers_set(1, 1u << 3);
    k_timer_period_set(0, k_ns_to_ticks(1000000));
    k_timer_action_set(0, 1);
    uint8_t tf[TF_BYTES] = { 0 };
    allow(tf, 37, 0);
    kd_ctl(KERN_KDSETBUF, 1 << 16);
    kd_ctl(KERN_KDSETUP, 0);
    int m[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDSET_TYPEFILTER };
    size_t sz = TF_BYTES;
    sysctl(m, 3, tf, &sz, NULL, 0);
    kd_ctl(KERN_KDENABLE, 1);
    k_sample_set(1);
    printf("while sampling: filter_by_pid(1, 12345) %d\n", k_filter_pid(1, 12345));
    printf("while sampling: filter_by_pid(1, -1) %d\n", k_filter_pid(1, -1));
    r = k_timer_count_set(3);
    printf("while sampling: timer_count_set(3) %d errno %d\n", r, r ? errno : 0);
    r = k_timer_period_set(0, k_ns_to_ticks(2000000));
    printf("while sampling: timer_period_set %d errno %d\n", r, r ? errno : 0);
    r = k_timer_action_set(0, 2);
    printf("while sampling: timer_action_set %d errno %d\n", r, r ? errno : 0);
    kd_off();
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: r7_probe mode hz secs [nproc [nowait]]\n"); return 2; }
    const char *mode = argv[1];
    unsigned hz = argc > 2 ? (unsigned)atoi(argv[2]) : 1000;
    double secs = argc > 3 ? atof(argv[3]) : 4;
    int np = argc > 4 ? atoi(argv[4]) : 4;
    bool wait = !(argc > 5 && !strcmp(argv[5], "nowait"));
    if (np < 1 || np > MAXP || hz < 1 || hz > 100000) return 2;
    if (geteuid() != 0) { fprintf(stderr, "needs root\n"); return 2; }
    if (!load_kperf()) return 1;
    if (!strcmp(mode, "reset")) { kd_off(); puts("reset done"); return 0; }
    if (!strcmp(mode, "limits")) return do_limits();
    g_uid = getenv("SUDO_UID") ? (uid_t)strtoul(getenv("SUDO_UID"), NULL, 10) : 0;

    signal(SIGALRM, on_sig);
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    g_count = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (g_count == MAP_FAILED) return 1;
    for (int i = 0; i < np; i++) {
        pid_t p = fork();
        if (p == 0) spinner(i);
        g_pid[i] = p;
    }
    usleep(300000);

    bool off = !strcmp(mode, "off"), single = !strcmp(mode, "single"), all = !strcmp(mode, "all"),
         task = !strcmp(mode, "task"), multi = !strcmp(mode, "multi"), rotate = !strcmp(mode, "rotate");
    if (!(off || single || all || task || multi || rotate)) { fprintf(stderr, "bad mode\n"); return 2; }
    int rc = 0;
    int nact = multi ? np + 1 : 2;      /* multi: actions 1..np are the timers', np+1 is the wait action */
    int wact = nact;                    /* the wait action is the last one */
    kbufinfo_t before = { 0 }, info = { 0 };
    kd_getbuf(&before);
    kd_ctl(KERN_KDREMOVE, 0);
    k_reset();
    int er;
#define S(x) do { er = (x); if (er) { fprintf(stderr, "FAILED %s -> %d errno %d\n", #x, er, errno); rc = 1; goto done; } } while (0)
    int act_used = 0;
    er = set_actions(nact, &act_used);
    if (er) { fprintf(stderr, "FAILED action_count_set(%d) -> %d errno %d; kperf.action.count before %d, bufid before %d\n", act_used, er, errno, cur_actions(), before.bufid); rc = 1; goto done; }
    printf("actions wanted %d set %d\n", nact, act_used);
    int ntimers = multi ? np : 1;
    for (int a = 1; a <= nact; a++) S(k_action_samplers_set((uint32_t)a, 1u << 3));
    if (single) { S(k_filter_pid(1, g_pid[0])); S(k_filter_pid((uint32_t)wact, g_pid[0])); }
    else if (all) { S(k_filter_pid(1, -1)); S(k_filter_pid((uint32_t)wact, -1)); }
    else if (task) {
        task_t t = MACH_PORT_NULL;
        if (task_for_pid(mach_task_self(), g_pid[0], &t) != KERN_SUCCESS) { fprintf(stderr, "task_for_pid failed\n"); rc = 1; goto done; }
        S(k_filter_task(1, (int32_t)t)); S(k_filter_task((uint32_t)wact, (int32_t)t));
    } else if (multi) {
        for (int i = 0; i < np; i++) S(k_filter_pid((uint32_t)(i + 1), g_pid[i]));
        S(k_filter_pid((uint32_t)wact, -1));
    } else if (rotate) { S(k_filter_pid(1, g_pid[0])); S(k_filter_pid((uint32_t)wact, -1)); }
    if (!off) {
        S(k_timer_count_set((uint32_t)ntimers));
        for (int t = 0; t < ntimers; t++) {
            S(k_timer_period_set((uint32_t)t, k_ns_to_ticks(1000000000ull / hz)));
            S(k_timer_action_set((uint32_t)t, (uint32_t)(t + 1)));
        }
        if (wait) {
            int a = k_lazy_wait_threshold_set(k_ns_to_ticks(0)), b = k_lazy_wait_action_set((uint32_t)wact);
            if (a || b) { printf("wait_stacks refused %d %d\n", a, b); wait = false; }
        }
    }
    S(kd_ctl(KERN_KDSETBUF, 1 << 20));
    S(kd_ctl(KERN_KDSETUP, 0));
    {
        uint8_t tf[TF_BYTES] = { 0 };
        allow(tf, 1, 0x40); allow(tf, 1, 0x05); allow(tf, 31, 5); allow(tf, 7, 0); allow(tf, 7, 1);
        allow(tf, 7, 2); allow(tf, 4, 1); allow(tf, 37, 0); allow(tf, 37, 2); allow(tf, 37, 9);
        int m[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDSET_TYPEFILTER };
        size_t sz = TF_BYTES;
        if (sysctl(m, 3, tf, &sz, NULL, 0)) printf("typefilter rejected %d\n", errno);
    }
    S(kd_ctl(KERN_KDENABLE, 1));
    if (!off) S(k_sample_set(1));
    kd_getbuf(&info);
    {   /* the thread map: every thread that existed at enable, with its pid */
        size_t cap = ((size_t)info.nkdthreads + 4096) * sizeof(kd_threadmap);
        kd_threadmap *tmap = malloc(cap);
        int m[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDTHRMAP };
        size_t sz = cap;
        if (tmap && sysctl(m, 3, tmap, &sz, NULL, 0) == 0)
            for (size_t i = 0; i < sz / sizeof *tmap; i++) tm_put(tmap[i].thread, tmap[i].valid);
        else printf("threadmap failed errno %d\n", errno);
        printf("threadmap_threads %zu\n", tmap ? sz / sizeof *tmap : 0);
        free(tmap);
    }

    const size_t cap = 1 << 16;
    kd_buf *buf = malloc(cap * sizeof *buf);
    uint64_t c0[MAXP], n_rec = 0, reads = 0, big = 0, lost = 0, perf = 0, perf_cs = 0, perf_gen = 0, lz = 0, uhdr = 0, sched = 0;
    uint64_t gen_act[40] = { 0 };
    uint64_t rot_ns = 0, rot_n = 0, rot_k = 0;
    for (int i = 0; i < np; i++) c0[i] = g_count[i];
    uint64_t b0, t0c, b1, t1c;
    cpu_ticks(&b0, &t0c);
    struct rusage ru0, ru1;
    getrusage(RUSAGE_SELF, &ru0);
    double start = now_s();
    while (!g_stop && now_s() - start < secs) {
        long n = 0;
        size_t sz = cap * sizeof *buf;
        int m[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDREADTR };
        if (sysctl(m, 3, buf, &sz, NULL, 0) != 0) { fprintf(stderr, "read failed %d\n", errno); rc = 1; break; }
        n = (long)sz;
        for (long i = 0; i < n; i++) {
            uint32_t id = buf[i].debugid, ev = id & MASK, cls = id >> 24;
            if (cls == 37) {
                perf++;
                if (((id >> 16) & 0xff) == 2) perf_cs++;
                else if (((id >> 16) & 0xff) == 0) perf_gen++;
                else if (((id >> 16) & 0xff) == 9) lz++;
            } else if (cls == 1 && ((id >> 16) & 0xff) == 0x40) sched++;
            if (ev == EV_LOST) lost++;
            else if (ev == EV_NEWTHREAD) tm_put(buf[i].arg1, (int32_t)buf[i].arg2);
            else if (ev == EV_GEN && (id & 1) && buf[i].arg2 < 40) gen_act[buf[i].arg2]++;
            else if (ev == EV_UHDR) {
                uhdr++;
                int32_t p = tm_get(buf[i].arg5);
                if (p < 0) unmapped_samples++; else count_sample(p);
            }
        }
        n_rec += (uint64_t)n;
        reads++;
        if ((uint64_t)n > big) big = (uint64_t)n;
        if (rotate) {
            double a = now_s();
            k_filter_pid(1, g_pid[rot_k++ % (uint64_t)np]);
            rot_ns += (uint64_t)((now_s() - a) * 1e9);
            rot_n++;
        }
        if ((size_t)n < cap / 2) usleep(10000);
    }
    double el = now_s() - start;
    cpu_ticks(&b1, &t1c);
    getrusage(RUSAGE_SELF, &ru1);
    uint64_t it = 0;
    for (int i = 0; i < np; i++) it += g_count[i] - c0[i];
    long nc = sysconf(_SC_NPROCESSORS_ONLN);

    printf("mode %s hz %u secs %.2f nproc %d nowait %d ncpu %ld\n", mode, hz, el, np, !wait, nc);
    printf("kernel_buffer_events %d (before: %d bufid %d)\n", info.nkdbufs, before.nkdbufs, before.bufid);
    printf("records %llu per_s %.0f reads %llu largest_read %llu of %zu lost_records %llu\n", (unsigned long long)n_rec,
           (double)n_rec / el, (unsigned long long)reads, (unsigned long long)big, cap, (unsigned long long)lost);
    printf("sched_records %llu perf_records %llu (generic %llu callstack %llu lazy %llu) perf_per_s %.0f\n",
           (unsigned long long)sched, (unsigned long long)perf, (unsigned long long)perf_gen, (unsigned long long)perf_cs,
           (unsigned long long)lz, (double)perf / el);
    printf("stack_samples(UHDR) %llu per_s %.0f; perf records per sample %.2f; fraction of 1M-event buffer per s %.2f\n",
           (unsigned long long)uhdr, (double)uhdr / el, uhdr ? (double)(perf_gen + perf_cs) / (double)uhdr : 0.0,
           (double)n_rec / el / 1048576.0);
    printf("samples by action:");
    for (int a = 1; a < 40; a++) if (gen_act[a]) printf(" a%d=%llu", a, (unsigned long long)gen_act[a]);
    printf("\n");
    uint64_t by_cls[4] = { 0 };
    int pids_cls[4] = { 0 };
    for (int i = 0; i < nseen; i++) { by_cls[seen[i].cls] += seen[i].n; pids_cls[seen[i].cls]++; }
    printf("samples by owner: spinners %llu (%d pids), same_uid_other %llu (%d), root %llu (%d), other_uid %llu (%d), unmapped_tid %llu\n",
           (unsigned long long)by_cls[0], pids_cls[0], (unsigned long long)by_cls[1], pids_cls[1], (unsigned long long)by_cls[2],
           pids_cls[2], (unsigned long long)by_cls[3], pids_cls[3], (unsigned long long)unmapped_samples);
    printf("samples per spinner:");
    for (int i = 0; i < np; i++)
        for (int j = 0; j < nseen; j++) if (seen[j].pid == g_pid[i]) printf(" %llu", (unsigned long long)seen[j].n);
    printf("\n");
    printf("spinner_units %llu per_s %.0f per_spinner_per_s %.0f\n", (unsigned long long)it, (double)it / el, (double)it / el / np);
    printf("system_busy_cores %.2f of %ld\n", t1c > t0c ? (double)(b1 - b0) / (double)(t1c - t0c) * (double)nc : -1.0, nc);
    printf("probe_cpu_s user %.3f sys %.3f\n",
           (double)(ru1.ru_utime.tv_sec - ru0.ru_utime.tv_sec) + (double)(ru1.ru_utime.tv_usec - ru0.ru_utime.tv_usec) / 1e6,
           (double)(ru1.ru_stime.tv_sec - ru0.ru_stime.tv_sec) + (double)(ru1.ru_stime.tv_usec - ru0.ru_stime.tv_usec) / 1e6);
    if (rotate) printf("rotate: %llu filter changes, average %.1f us each\n", (unsigned long long)rot_n, rot_n ? (double)rot_ns / (double)rot_n / 1e3 : 0.0);
    free(buf);
done:
    kd_off();
    for (int i = 0; i < np; i++) { kill(g_pid[i], SIGKILL); waitpid(g_pid[i], NULL, 0); }
    return rc;
}
