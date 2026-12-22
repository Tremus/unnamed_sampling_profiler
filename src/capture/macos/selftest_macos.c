/* profiler-helper --selftest on macOS: the native env of
 * selftest.h, and the workload it launches.
 *
 * The workload is built in: the helper launches its own executable as the
 * user with `--selftest-workload <mode> <ms>` (backend_native_selftest_workload,
 * dispatched by main before anything else; it never runs as root). Its
 * functions sit in sections of their own (__TEXT,__st_*), so the selftest
 * knows each one's range exactly from its own image: the target is the same
 * file (same LC_UUID), so an address in the target maps by its offset from the
 * module's load address. Leaf functions in the shared cache (__psynch_cvwait,
 * __semwait_signal) are named with dladdr in the helper itself: the cache is
 * mapped at the same address in every process of a boot.
 *
 * The process that refuses debuggers is `profiler-selftest-hardened`, a copy
 * of the helper beside it signed ad hoc with the hardened runtime and no
 * get-task-allow (CMake POST_BUILD), which also calls PT_DENY_ATTACH. Root
 * cannot get the task port of such a process while SIP is on. The selftest
 * launches it in "deny" mode, attaches, and sends SIGURG: it execs itself into
 * the "run" workload, whose module can then come only from dyld's events in
 * the trace stream.
 *
 * Workload modes (ms: how long it runs; every mode also sets an alarm of ms
 * + 20 s, so it never outlives a selftest that died):
 *   run    tools/spike/target.c's shape: main burns burn_sin 30 ms then
 *          burn_sqrt 10 ms; callback: process_block (1 ms of cos), signal
 *          the waiter, usleep(4000); waiter: condition wait, handle_block
 *   flood  two threads hand a turn back and forth through condition
 *          variables as fast as they can: scheduler events to overflow a
 *          small trace buffer
 *   deny   PT_DENY_ATTACH, then wait (at most 20 s) for SIGURG and exec
 *          itself in run mode for ms */
#define _DARWIN_C_SOURCE 1
#include <dlfcn.h>
#include <errno.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "capture/backend.h"
#include "capture/macos/macos_backend.h"
#include "capture/selftest.h"

#define HARDENED_NAME "profiler-selftest-hardened"

/* ------------------------------------------------------------- workload */

#define ST_SECT(name) __attribute__((noinline, used, section("__TEXT," name ",regular,pure_instructions")))

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  g_cond2 = PTHREAD_COND_INITIALIZER;
static int             g_pending, g_turn;
static volatile double g_sink;

static double now_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

ST_SECT("__st_sin") static void st_burn_sin(double seconds)
{
    double end = now_seconds() + seconds, x = 0;
    while (now_seconds() < end)
        for (int i = 0; i < 20000; i++) x += sin(i * 0.001);
    g_sink += x;
}

ST_SECT("__st_sqrt") static void st_burn_sqrt(double seconds)
{
    double end = now_seconds() + seconds, x = 0;
    while (now_seconds() < end)
        for (int i = 0; i < 20000; i++) x += sqrt((double)i);
    g_sink += x;
}

ST_SECT("__st_cb") static void st_process_block(void)
{
    double x = 0;
    double end = now_seconds() + 0.001;
    while (now_seconds() < end)
        for (int i = 0; i < 2000; i++) x += cos(i * 0.002);
    g_sink += x;
}

ST_SECT("__st_cb") static void *st_callback_thread(void *arg)
{
    (void)arg;
    for (;;) {
        st_process_block();
        pthread_mutex_lock(&g_lock);
        g_pending++;
        pthread_cond_signal(&g_cond);
        pthread_mutex_unlock(&g_lock);
        usleep(4000);
    }
    return NULL;
}

ST_SECT("__st_wait") static void st_handle_block(void)
{
    double x = 0;
    for (int i = 0; i < 50000; i++) x += sqrt((double)i);
    g_sink += x;
}

ST_SECT("__st_wait") static void *st_waiter_thread(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        while (g_pending == 0) pthread_cond_wait(&g_cond, &g_lock);
        g_pending = 0;
        pthread_mutex_unlock(&g_lock);
        st_handle_block();
    }
    return NULL;
}

/* flood: side 0 runs when g_turn is 0, side 1 when it is 1 */
static void flood_side(int me)
{
    pthread_mutex_lock(&g_lock);
    while (g_turn != me) pthread_cond_wait(me ? &g_cond2 : &g_cond, &g_lock);
    g_turn = !me;
    pthread_cond_signal(me ? &g_cond : &g_cond2);
    pthread_mutex_unlock(&g_lock);
}

static void *flood_thread(void *arg)
{
    (void)arg;
    for (;;) flood_side(1);
    return NULL;
}

static volatile sig_atomic_t g_urg;
static void on_urg(int sig) { (void)sig; g_urg = 1; }

static int self_path(char *buf, size_t cap)
{
    uint32_t n = (uint32_t)cap;
    return _NSGetExecutablePath(buf, &n) == 0 ? 0 : -1;
}

int backend_native_selftest_workload(int argc, char **argv)
{
    if (argc != 2) return 2;
    char *end;
    long ms = strtol(argv[1], &end, 10);
    if (*end || ms < 1 || ms > 10000) return 2;
    if (geteuid() == 0) return 2; /* launched as the user only */
    signal(SIGALRM, SIG_DFL); /* an inherited "ignore" or block would keep it alive */
    sigset_t alrm;
    sigemptyset(&alrm);
    sigaddset(&alrm, SIGALRM);
    sigprocmask(SIG_UNBLOCK, &alrm, NULL);
    alarm((unsigned)(ms / 1000) + 20);
    double until = now_seconds() + (double)ms / 1e3;
    pthread_t a, b;
    if (!strcmp(argv[0], "run")) {
        if (pthread_create(&a, NULL, st_callback_thread, NULL) || pthread_create(&b, NULL, st_waiter_thread, NULL))
            return 1;
        while (now_seconds() < until) {
            st_burn_sin(0.03);
            st_burn_sqrt(0.01);
        }
        _exit(0);
    }
    if (!strcmp(argv[0], "flood")) {
        if (pthread_create(&a, NULL, flood_thread, NULL)) return 1;
        while (now_seconds() < until)
            for (int i = 0; i < 1000; i++) flood_side(0);
        _exit(0);
    }
    if (!strcmp(argv[0], "deny")) {
        ptrace(PT_DENY_ATTACH, 0, 0, 0);
        /* SIGURG's default action is to ignore it, and such a signal is
         * discarded when sent, blocked or not (seen on 27.0.1): it needs a
         * handler. sigsuspend, not sigwait: a thread in sigwait was not
         * killed by its alarm (seen on 27.0.1). */
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_urg;
        sigaction(SIGURG, &sa, NULL);
        sigset_t set, old;
        sigemptyset(&set);
        sigaddset(&set, SIGURG);
        sigprocmask(SIG_BLOCK, &set, &old);
        sigdelset(&old, SIGURG);
        sigdelset(&old, SIGALRM);
        while (!g_urg) sigsuspend(&old);
        alarm(0);
        char path[PATH_MAX];
        if (self_path(path, sizeof path) != 0) return 1;
        char *args[] = { path, "--selftest-workload", "run", argv[1], NULL };
        execv(path, args);
        _exit(127);
    }
    return 2;
}

/* ------------------------------------------------------------------ env */

typedef struct {
    OsUser   user;   /* the served user: the workload runs as it */
    char     self[PATH_MAX];
    char     hardened[PATH_MAX];
    bool     have_hardened;
    char     system[256];
    const char *argv[6];
} MacEnv;

static const char *const g_envp[] = { "PATH=/usr/bin:/bin", NULL };

static void sysctl_str(const char *name, char *out, size_t cap)
{
    size_t n = cap - 1;
    out[0] = 0;
    if (sysctlbyname(name, out, &n, NULL, 0) != 0) strncpy(out, "?", cap - 1);
    else out[n < cap ? n : cap - 1] = 0;
}

static StLeaf mac_leaf(void *ctx, uint64_t addr)
{
    (void)ctx;
    Dl_info d;
    memset(&d, 0, sizeof d);
    if (!dladdr((const void *)(uintptr_t)addr, &d) || !d.dli_sname) return ST_LEAF_OTHER;
    if (!strcmp(d.dli_sname, "__psynch_cvwait")) return ST_LEAF_CONDWAIT;
    if (!strcmp(d.dli_sname, "__semwait_signal") || !strcmp(d.dli_sname, "__semwait_signal_nocancel")) return ST_LEAF_SLEEP;
    return ST_LEAF_OTHER;
}

static Backend *mac_create(void *ctx, StRun run, BackendStatus *status)
{
    (void)ctx;
    Backend *b = backend_create_native(status);
    if (b && run == ST_RUN_LOST) mac_backend_set_buffer_events(b, 4096); /* the kernel's minimum */
    return b;
}

static bool mac_workload(void *ctx, StRun run, LaunchSpec *spec, const char **why)
{
    MacEnv *m = ctx;
    const char *path = m->self, *mode = "run", *ms = "2000";
    switch (run) {
    case ST_RUN_1K: break;
    case ST_RUN_10K: ms = "1000"; break;
    case ST_RUN_LOST: mode = "flood"; ms = "3500"; break; /* 500 read, 1000 stalled, 2000 read */
    case ST_RUN_ATTACH:
        if (!m->have_hardened) {
            *why = "no " HARDENED_NAME " beside the helper (built by CMake, signed with codesign -o runtime)";
            return false;
        }
        path = m->hardened;
        mode = "deny";
        ms = "1000";
        break;
    default: return false;
    }
    m->argv[0] = path;
    m->argv[1] = "--selftest-workload";
    m->argv[2] = mode;
    m->argv[3] = ms;
    m->argv[4] = NULL;
    spec->path = path;
    spec->argv = m->argv;
    spec->envp = g_envp;
    spec->cwd = "/";
    spec->user = &m->user;
    return true;
}

static void mac_start_error(void *ctx, const Backend *b, char *buf, size_t cap)
{
    (void)ctx;
    backend_native_start_error(b, buf, cap);
}

static void mac_trigger(void *ctx, uint32_t pid)
{
    (void)ctx;
    kill((pid_t)pid, SIGURG);
}

/* Every launched target is our child (the backend's held fork) and the
 * backend never reaps it. Its context switches as the kernel counted them
 * on 27.0.1 every one reads as involuntary (the flood workload alone,
 * unprivileged, 3.5 s: 0 voluntary, 2,171,879 involuntary; the run workload,
 * 2 s: 0 and 4,917), so both are added. */
static uint64_t csw_of(const struct rusage *ru)
{
    return (uint64_t)(ru->ru_nvcsw > 0 ? ru->ru_nvcsw : 0) + (uint64_t)(ru->ru_nivcsw > 0 ? ru->ru_nivcsw : 0);
}

static uint64_t mac_reap(void *ctx, uint32_t pid)
{
    (void)ctx;
    struct rusage ru;
    for (int i = 0; i < 300; i++) {
        memset(&ru, 0, sizeof ru);
        pid_t r = wait4((pid_t)pid, NULL, WNOHANG, &ru);
        if (r == (pid_t)pid) return csw_of(&ru);
        if (r < 0 && errno == ECHILD) return 0;
        usleep(10000);
    }
    kill((pid_t)pid, SIGKILL);
    memset(&ru, 0, sizeof ru);
    return wait4((pid_t)pid, NULL, 0, &ru) == (pid_t)pid ? csw_of(&ru) : 0;
}

static bool own_shape(SelftestEnv *env)
{
    Dl_info d;
    if (!dladdr((const void *)(uintptr_t)&st_burn_sin, &d) || !d.dli_fbase) return false;
    const struct mach_header_64 *h = d.dli_fbase;
    if (h->magic != MH_MAGIC_64) return false;
    const uint8_t *p = (const uint8_t *)(h + 1);
    bool uuid = false;
    for (uint32_t i = 0; i < h->ncmds; i++) {
        const struct load_command *lc = (const struct load_command *)(const void *)p;
        if (lc->cmd == LC_UUID) {
            memcpy(env->id, ((const struct uuid_command *)(const void *)p)->uuid, 16);
            env->id_kind = MODULE_ID_MACHO_UUID;
            env->id_len = 16;
            uuid = true;
        }
        p += lc->cmdsize;
    }
    static const char *const sect[ST_FN_COUNT] = { "__st_sin", "__st_sqrt", "__st_cb", "__st_wait" };
    for (int f = 0; f < ST_FN_COUNT; f++) {
        unsigned long size = 0;
        const uint8_t *s = getsectiondata(h, "__TEXT", sect[f], &size);
        if (!s || !size) return false;
        env->funcs[f].offset = (uint64_t)(s - (const uint8_t *)h);
        env->funcs[f].size = size;
    }
    return uuid;
}

static volatile sig_atomic_t g_interrupted;
static void on_int(int sig) { (void)sig; g_interrupted = 1; }

int backend_native_selftest(const OsUser *user)
{
    static MacEnv m;
    static SelftestEnv env;
    memset(&m, 0, sizeof m);
    memset(&env, 0, sizeof env);
    m.user = *user; /* a POSIX OsUser holds no handle: a copy is fine */
    char ver[64], build[64], machine[64], kern[64];
    sysctl_str("kern.osproductversion", ver, sizeof ver);
    sysctl_str("kern.osversion", build, sizeof build);
    sysctl_str("hw.machine", machine, sizeof machine);
    sysctl_str("kern.osrelease", kern, sizeof kern);
    int ncpu = 0;
    size_t n = sizeof ncpu;
    sysctlbyname("hw.ncpu", &ncpu, &n, NULL, 0);
    snprintf(m.system, sizeof m.system, "macOS %s (build %s, Darwin %s), %s, %d CPUs", ver, build, kern, machine, ncpu);

    /* Preflight, root or not: what the claims rely on in this process. */
    printf("profiler-helper selftest preflight\nsystem: %s\n", m.system);
    int bad = 0;
    if (proc_pidpath(getpid(), m.self, sizeof m.self) <= 0 && self_path(m.self, sizeof m.self) != 0) {
        printf("  FAILED  cannot find the helper's own path\n");
        return 1;
    }
    char *slash = strrchr(m.self, '/');
    if (slash && (size_t)(slash - m.self) + sizeof HARDENED_NAME + 1 < sizeof m.hardened) {
        memcpy(m.hardened, m.self, (size_t)(slash - m.self) + 1);
        strcpy(m.hardened + (slash - m.self) + 1, HARDENED_NAME);
        struct stat st;
        m.have_hardened = stat(m.hardened, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111);
    }
    printf("  %-7s workload: %s\n", "ok", m.self);
    printf("  %-7s debugger-refusing copy: %s\n", m.have_hardened ? "ok" : "missing",
           m.have_hardened ? m.hardened : "(the attach run will be skipped)");
    env.ctx = &m;
    env.out = stdout;
    env.system = m.system;
    env.backend_name = "macos (kperf, kdebug)";
    if (!own_shape(&env)) {
        printf("  FAILED  the helper's own image has no LC_UUID or no __TEXT,__st_* sections\n");
        return 1;
    }
    printf("  %-7s workload UUID ", "ok");
    for (int i = 0; i < 16; i++) printf("%02X%s", env.id[i], i == 3 || i == 5 || i == 7 || i == 9 ? "-" : "");
    printf(", functions at +0x%llx +0x%llx +0x%llx +0x%llx\n", (unsigned long long)env.funcs[0].offset,
           (unsigned long long)env.funcs[1].offset, (unsigned long long)env.funcs[2].offset,
           (unsigned long long)env.funcs[3].offset);
    static const char *const leaves[2] = { "__psynch_cvwait", "__semwait_signal" };
    for (int i = 0; i < 2; i++) {
        const uint8_t *a = dlsym(RTLD_DEFAULT, leaves[i]);
        bool ok = a && mac_leaf(NULL, (uint64_t)(uintptr_t)(a + 4)) == (i ? ST_LEAF_SLEEP : ST_LEAF_CONDWAIT);
        printf("  %-7s wait leaf %s named by dladdr\n", ok ? "ok" : "FAILED", leaves[i]);
        if (!ok) bad = 1;
    }
    if (bad) return 1;
    if (geteuid() != 0) {
        printf("  FAILED  not root: run it with sudo\n");
        return 2;
    }
    printf("\n");

    env.leaf = mac_leaf;
    env.sleep_min_ns = 3500000; /* usleep(4000): the spike saw about 5 ms per wait */
    env.sleep_max_ns = 10000000;
    env.attach_refused = true;
    env.loss_every_run = false;
    env.stall_after_ms = 500;
    env.stall_ms = 1000;
    env.deadline_ms = 8000;
    env.create = mac_create;
    env.workload = mac_workload;
    env.trigger = mac_trigger;
    env.reap = mac_reap;
    env.start_error = mac_start_error;
    env.interrupted = &g_interrupted;

    struct sigaction sa, old_int, old_term;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_int;
    sigaction(SIGINT, &sa, &old_int);
    sigaction(SIGTERM, &sa, &old_term);
    signal(SIGPIPE, SIG_IGN);
    int rc = selftest_run(&env, NULL);
    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGTERM, &old_term, NULL);
    return rc;
}
