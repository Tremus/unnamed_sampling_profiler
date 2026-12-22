/* The real system layer for the macOS backend: kdebug sysctls (bsd/sys/
 * kdebug_private.h KERN_KD* ops, as tools/spike/kperf_spike.c uses them),
 * kperf.framework (private; loaded with dlopen, as the spike's kperf_load),
 * the mach clock, and the restore guard. Also backend_create_native. */
#include "capture/macos/kd_sys.h"

#include <dlfcn.h>
#include <errno.h>
#include <libproc.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include "capture/macos/mac_images.h"
#include "capture/macos/mac_proc.h"
#include "capture/macos/macos_backend.h"

/* --------------------------------------------------------------- kperf */

static int      (*p_action_count_set)(uint32_t count);
static int      (*p_action_samplers_set)(uint32_t actionid, uint32_t samplers);
static int      (*p_action_filter_set_by_pid)(uint32_t actionid, int32_t pid);
static int      (*p_timer_count_set)(uint32_t count);
static int      (*p_timer_period_set)(uint32_t timerid, uint64_t ticks);
static int      (*p_timer_action_set)(uint32_t timerid, uint32_t actionid);
static int      (*p_lazy_wait_action_set)(uint32_t actionid);
static int      (*p_lazy_wait_time_threshold_set)(uint64_t ticks);
static int      (*p_sample_set)(uint32_t enabled);
static int      (*p_reset)(void);
static uint64_t (*p_ns_to_ticks)(uint64_t ns);
static volatile sig_atomic_t g_loaded;

static int sys_load(void *ctx, char *err, size_t errlen)
{
    (void)ctx;
    if (g_loaded) return 0;
    void *h = dlopen("/System/Library/PrivateFrameworks/kperf.framework/kperf", RTLD_LAZY);
    if (!h) {
        snprintf(err, errlen, "dlopen kperf: %s", dlerror());
        return ENOENT;
    }
    struct { const char *name; void **fn; } syms[] = {
        { "kperf_action_count_set",             (void **)&p_action_count_set },
        { "kperf_action_samplers_set",          (void **)&p_action_samplers_set },
        { "kperf_action_filter_set_by_pid",     (void **)&p_action_filter_set_by_pid },
        { "kperf_timer_count_set",              (void **)&p_timer_count_set },
        { "kperf_timer_period_set",             (void **)&p_timer_period_set },
        { "kperf_timer_action_set",             (void **)&p_timer_action_set },
        { "kperf_lazy_wait_action_set",         (void **)&p_lazy_wait_action_set },
        { "kperf_lazy_wait_time_threshold_set", (void **)&p_lazy_wait_time_threshold_set },
        { "kperf_sample_set",                   (void **)&p_sample_set },
        { "kperf_reset",                        (void **)&p_reset },
        { "kperf_ns_to_ticks",                  (void **)&p_ns_to_ticks },
    };
    for (size_t i = 0; i < sizeof syms / sizeof syms[0]; i++) {
        *syms[i].fn = dlsym(h, syms[i].name);
        if (!*syms[i].fn) {
            snprintf(err, errlen, "kperf.framework has no %s", syms[i].name);
            return ENOENT;
        }
    }
    g_loaded = 1;
    return 0;
}

static int kperf_result(int r)
{
    return r == 0 ? 0 : errno ? errno : EIO;
}

#define KPERF_CALL(expr) (errno = 0, kperf_result(expr))

static int sys_kperf_reset(void *c) { (void)c; return KPERF_CALL(p_reset()); }
static int sys_action_count_set(void *c, uint32_t n) { (void)c; return KPERF_CALL(p_action_count_set(n)); }
static int sys_action_samplers_set(void *c, uint32_t a, uint32_t s) { (void)c; return KPERF_CALL(p_action_samplers_set(a, s)); }
static int sys_action_filter_set_by_pid(void *c, uint32_t a, int32_t pid) { (void)c; return KPERF_CALL(p_action_filter_set_by_pid(a, pid)); }
static int sys_timer_count_set(void *c, uint32_t n) { (void)c; return KPERF_CALL(p_timer_count_set(n)); }
static int sys_timer_period_set(void *c, uint32_t t, uint64_t ticks) { (void)c; return KPERF_CALL(p_timer_period_set(t, ticks)); }
static int sys_timer_action_set(void *c, uint32_t t, uint32_t a) { (void)c; return KPERF_CALL(p_timer_action_set(t, a)); }
static int sys_lazy_wait_threshold_set(void *c, uint64_t ticks) { (void)c; return KPERF_CALL(p_lazy_wait_time_threshold_set(ticks)); }
static int sys_lazy_wait_action_set(void *c, uint32_t a) { (void)c; return KPERF_CALL(p_lazy_wait_action_set(a)); }
static int sys_sample_set(void *c, uint32_t on) { (void)c; return KPERF_CALL(p_sample_set(on)); }
static uint64_t sys_ns_to_ticks(void *c, uint64_t ns) { (void)c; return p_ns_to_ticks(ns); }

/* -------------------------------------------------------------- kdebug */

static int kd_ctl(int op, int value)
{
    int mib[4] = { CTL_KERN, KERN_KDEBUG, op, value };
    return sysctl(mib, 4, NULL, NULL, NULL, 0) == 0 ? 0 : errno;
}

static int sys_kd_getbuf(void *c, KdBufInfo *info)
{
    (void)c;
    /* kbufinfo_t: five ints (bsd/sys/kdebug_private.h), the layout of KdBufInfo */
    int mib[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDGETBUF };
    size_t size = sizeof *info;
    return sysctl(mib, 3, info, &size, NULL, 0) == 0 ? 0 : errno;
}

static int sys_kd_remove(void *c) { (void)c; return kd_ctl(KERN_KDREMOVE, 0); }
static int sys_kd_setbuf(void *c, int n) { (void)c; return kd_ctl(KERN_KDSETBUF, n); }
static int sys_kd_setup(void *c) { (void)c; return kd_ctl(KERN_KDSETUP, 0); }
static int sys_kd_enable(void *c, int on) { (void)c; return kd_ctl(KERN_KDENABLE, on); }

static int sys_kd_set_typefilter(void *c, const uint8_t *bits)
{
    (void)c;
    int mib[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDSET_TYPEFILTER };
    size_t size = KD_TYPEFILTER_BYTES;
    return sysctl(mib, 3, (void *)bits, &size, NULL, 0) == 0 ? 0 : errno;
}

static int sys_kd_read(void *c, KdBuf *buf, size_t cap, size_t *n)
{
    (void)c;
    int mib[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDREADTR };
    size_t size = cap * sizeof *buf; /* bytes in, event count out */
    if (sysctl(mib, 3, buf, &size, NULL, 0) != 0) {
        *n = 0;
        return errno;
    }
    *n = size;
    return 0;
}

/* bsd/kern/kdebug.c kdbg_copyout_thread_map: EINVAL unless the buffer
 * holds the whole map, and the map is freed once copied out. */
static int sys_kd_threadmap(void *c, KdThreadMap *buf, size_t cap, size_t *n)
{
    (void)c;
    int mib[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDTHRMAP };
    size_t size = cap * sizeof *buf;
    *n = 0;
    if (sysctl(mib, 3, buf, &size, NULL, 0) != 0) return errno;
    *n = size / sizeof *buf;
    return 0;
}

/* Credentials from PROC_PIDT_SHORTBSDINFO (bsd/sys/proc_info.h
 * proc_bsdshortinfo; PROC_FLAG_PSUGID is P_SUGID, bsd/kern/proc_info.c), the
 * unique id from PROC_PIDUNIQIDENTIFIERINFO, the path from proc_pidpath. arg 1
 * makes both proc_pidinfo flavors find a zombie too (bsd/kern/proc_info.c
 * proc_pidinfo, findzomb), so a launched target that exited before its exec
 * was decoded is still read while unreaped; proc_pidpath has no such option
 * and its path is then left empty. The caller (the decoder's set-id check)
 * treats any error as "does not belong". */
static int sys_proc_info(void *c, int32_t pid, KdProcInfo *out)
{
    (void)c;
    memset(out, 0, offsetof(KdProcInfo, path));
    struct proc_bsdshortinfo bi;
    errno = 0;
    if (proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 1, &bi, (int)sizeof bi) != (int)sizeof bi)
        return errno ? errno : ESRCH;
    out->ruid = bi.pbsi_ruid;
    out->euid = bi.pbsi_uid;
    out->svuid = bi.pbsi_svuid;
    if (bi.pbsi_flags & PROC_FLAG_PSUGID) out->flags |= KD_PROC_SUGID;
    /* Private: bsd/sys/proc_info_private.h PROC_PIDUNIQIDENTIFIERINFO (17),
     * struct proc_uniqidentifierinfo (56 bytes, p_uniqueid at offset 16); the
     * same proc_uniqueid() as NEWTHREAD's arg4 (bsd/kern/kdebug.c
     * kdbg_trace_data). */
    struct {
        uint8_t  p_uuid[16];
        uint64_t p_uniqueid, p_puniqueid;
        int32_t  p_idversion, p_orig_ppidversion;
        uint64_t p_reserve2, p_reserve3;
    } ui;
    if (proc_pidinfo(pid, 17, 1, &ui, (int)sizeof ui) == (int)sizeof ui) out->uniqueid = ui.p_uniqueid;
    char path[PROC_PIDPATHINFO_MAXSIZE];
    int len = proc_pidpath(pid, path, sizeof path);
    if (len > 0) {
        size_t l = strnlen(path, (size_t)len);
        if (l > KD_PROC_PATH_MAX) l = KD_PROC_PATH_MAX;
        memcpy(out->path, path, l);
        out->path_len = (uint32_t)l;
    }
    /* The pid may have been reaped and reused between the reads: the unique
     * id read again must be the same, else nothing read is trusted (the
     * caller fails closed). */
    if (proc_pidinfo(pid, 17, 1, &ui, (int)sizeof ui) != (int)sizeof ui || ui.p_uniqueid != out->uniqueid) {
        out->path_len = 0;
        return ESRCH;
    }
    return 0;
}

/* -------------------------------------------------------- clock, machine */

static uint64_t sys_now_ticks(void *c) { (void)c; return mach_absolute_time(); }

static void sys_timebase(void *c, uint32_t *numer, uint32_t *denom)
{
    (void)c;
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    *numer = tb.numer;
    *denom = tb.denom;
}

static uint64_t sys_wall_ns(void *c)
{
    (void)c;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint32_t sys_ncpu(void *c)
{
    (void)c;
    int n = 0;
    size_t size = sizeof n;
    if (sysctlbyname("hw.ncpu", &n, &size, NULL, 0) != 0 || n <= 0) n = 1;
    return (uint32_t)n;
}

static int32_t sys_self_pid(void *c) { (void)c; return (int32_t)getpid(); }

static void sys_sleep_ms(void *c, uint32_t ms)
{
    (void)c;
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* ---------------------------------------------------------------- guard */

/* ktrace outlives its owner (bsd/kern/kern_ktrace.c), so a helper that
 * dies with the session configured would leave the machine tracing. While
 * armed, exit() and fatal signals restore first. SIGINT and SIGTERM are the
 * helper's own (they end its loop, which stops the capture normally);
 * SIGKILL cannot be caught: the next start then finds the session left over
 * and takes it (held_before). Only syscalls here, async-signal-safe. */
static volatile sig_atomic_t g_armed;
static const int g_fatal[] = { SIGHUP, SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGFPE, SIGBUS, SIGSEGV, SIGSYS };
#define N_FATAL (sizeof g_fatal / sizeof g_fatal[0])
static struct sigaction g_old[N_FATAL];

static void emergency_restore(void)
{
    if (!g_armed) return;
    g_armed = 0;
    if (g_loaded) p_sample_set(0);
    kd_ctl(KERN_KDENABLE, 0);
    if (g_loaded) p_reset();
    kd_ctl(KERN_KDREMOVE, 0);
}

static void on_fatal(int sig)
{
    emergency_restore();
    for (size_t i = 0; i < N_FATAL; i++)
        if (g_fatal[i] == sig) sigaction(sig, &g_old[i], NULL);
    raise(sig);
}

static void sys_guard(void *c, bool armed)
{
    (void)c;
    static bool installed;
    if (armed && !installed) {
        installed = true;
        atexit(emergency_restore);
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_fatal;
        sigemptyset(&sa.sa_mask);
        for (size_t i = 0; i < N_FATAL; i++) {
            if (sigaction(g_fatal[i], NULL, &g_old[i]) != 0) continue;
            if (g_old[i].sa_handler == SIG_IGN) continue; /* keep what the helper ignores */
            sigaction(g_fatal[i], &sa, NULL);
        }
    }
    g_armed = armed ? 1 : 0;
}

/* Images (mac_images.c). */
static int sys_shared_cache(void *c, uint8_t uuid[16], uint64_t *size)
{
    (void)c;
    uint64_t base;
    char path[1];
    return mac_own_shared_cache(uuid, &base, size, path, sizeof path);
}

static int sys_images(void *c, int32_t pid, uint64_t time_ns, void (*fn)(void *arg, const RecordHeader *rec),
                      void *arg)
{
    (void)c;
    return mac_task_images(pid, time_ns, fn, arg);
}

/* ----------------------------------------------------------------- table */

static const KdSys g_sys = {
    NULL,
    sys_load,
    sys_kd_getbuf, sys_kd_remove, sys_kd_setbuf, sys_kd_setup, sys_kd_set_typefilter, sys_kd_enable, sys_kd_read,
    sys_kperf_reset, sys_action_count_set, sys_action_samplers_set, sys_action_filter_set_by_pid,
    sys_timer_count_set, sys_timer_period_set, sys_timer_action_set, sys_lazy_wait_threshold_set,
    sys_lazy_wait_action_set, sys_sample_set, sys_ns_to_ticks,
    sys_now_ticks, sys_timebase, sys_wall_ns, sys_ncpu, sys_self_pid, sys_sleep_ms,
    sys_guard,
    sys_kd_threadmap, sys_proc_info,
    sys_shared_cache, sys_images,
};

const KdSys *kd_sys_macos(void) { return &g_sys; }

/* macOS major versions the kdebug layouts were checked against:
 * the xnu source reading of docs/research/kdebug-*.md (xnu-12377, macOS 26) and the spike run (27.0.1). */
int kd_sys_macos_version(int *major, int *minor, int *patch)
{
    char v[32] = { 0 };
    size_t size = sizeof v - 1;
    *major = *minor = *patch = 0;
    if (sysctlbyname("kern.osproductversion", v, &size, NULL, 0) != 0) return -1;
    sscanf(v, "%d.%d.%d", major, minor, patch);
    return 0;
}

bool kd_sys_macos_supported(int major) { return major == 26 || major == 27; }

Backend *backend_create_native(BackendStatus *status)
{
    BackendStatus dummy;
    if (!status) status = &dummy;
    if (geteuid() != 0) {
        *status = BACKEND_ERR_PERMISSION;
        return NULL;
    }
    int major, minor, patch;
    if (kd_sys_macos_version(&major, &minor, &patch) != 0 || !kd_sys_macos_supported(major)) {
        *status = BACKEND_ERR_UNSUPPORTED;
        return NULL;
    }
    char err[256];
    if (g_sys.load(g_sys.ctx, err, sizeof err) != 0) {
        fprintf(stderr, "profiler-helper: %s\n", err);
        *status = BACKEND_ERR_UNSUPPORTED;
        return NULL;
    }
    Backend *b = mac_backend_create(&g_sys, status);
    if (b) mac_backend_set_proc(b, mac_proc_real()); /* launch, exit watch, attach seeding */
    return b;
}
