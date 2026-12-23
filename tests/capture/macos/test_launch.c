/* Launching held and as the user, releasing, attaching and the exit
 * watch, unprivileged: the real process layer (mac_proc.c) launches as the
 * test's own user, the backend runs over a fake system layer with no kernel
 * tracing. Lives in tests/capture/macos/ because it names the kdebug system
 * layer; tests/test_main.c calls test_macos_launch() (APPLE builds). */
#define _DARWIN_C_SOURCE 1
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "capture/backend.h"
#include "capture/macos/kd_sys.h"
#include "capture/macos/mac_proc.h"
#include "capture/macos/macos_backend.h"

extern char **environ;

static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* ------------------------------------------------- fake system layer */

static struct {
    int  fail_setbuf;
    int  removes;
    bool have_buf; /* a buffer is set up, owned by us */
} g;

static int f_load(void *c, char *e, size_t n) { (void)c; (void)e; (void)n; return 0; }
static int f_getbuf(void *c, KdBufInfo *i)
{
    (void)c;
    memset(i, 0, sizeof *i);
    i->nkdbufs = g.have_buf ? 1 << 20 : 0;
    i->bufid = g.have_buf ? (int)getpid() : -1;
    return 0;
}
static int f_remove(void *c) { (void)c; g.removes++; g.have_buf = false; return 0; }
static int f_setbuf(void *c, int n) { (void)c; (void)n; if (!g.fail_setbuf) g.have_buf = true; return g.fail_setbuf; }
static int f_zero(void *c) { (void)c; return 0; }
static int f_typefilter(void *c, const uint8_t *b) { (void)c; (void)b; return 0; }
static int f_int(void *c, int v) { (void)c; (void)v; return 0; }
static int f_read(void *c, KdBuf *b, size_t cap, size_t *n) { (void)c; (void)b; (void)cap; *n = 0; return 0; }
static int f_u32(void *c, uint32_t v) { (void)c; (void)v; return 0; }
static int f_u32u32(void *c, uint32_t a, uint32_t b) { (void)c; (void)a; (void)b; return 0; }
static int f_u32i32(void *c, uint32_t a, int32_t b) { (void)c; (void)a; (void)b; return 0; }
static int f_u32u64(void *c, uint32_t a, uint64_t b) { (void)c; (void)a; (void)b; return 0; }
static int f_u64(void *c, uint64_t v) { (void)c; (void)v; return 0; }
static uint64_t f_ns_to_ticks(void *c, uint64_t ns) { (void)c; return ns; }
static uint64_t f_now(void *c)
{
    (void)c;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void f_timebase(void *c, uint32_t *n, uint32_t *d) { (void)c; *n = 1; *d = 1; }
static uint64_t f_wall(void *c) { (void)c; return 1; }
static uint32_t f_ncpu(void *c) { (void)c; return 8; }
static int32_t f_self(void *c) { (void)c; return (int32_t)getpid(); }
static void f_sleep(void *c, uint32_t ms) { (void)c; usleep(ms * 1000u); }
static void f_guard(void *c, bool on) { (void)c; (void)on; }

static const KdSys fake_sys = {
    .load = f_load,
    .kd_getbuf = f_getbuf,
    .kd_remove = f_remove,
    .kd_setbuf = f_setbuf,
    .kd_setup = f_zero,
    .kd_set_typefilter = f_typefilter,
    .kd_enable = f_int,
    .kd_read = f_read,
    .kperf_reset = f_zero,
    .kperf_action_count_set = f_u32,
    .kperf_action_samplers_set = f_u32u32,
    .kperf_action_filter_set_by_pid = f_u32i32,
    .kperf_timer_count_set = f_u32,
    .kperf_timer_period_set = f_u32u64,
    .kperf_timer_action_set = f_u32u32,
    .kperf_lazy_wait_time_threshold_set = f_u64,
    .kperf_lazy_wait_action_set = f_u32,
    .kperf_sample_set = f_u32,
    .kperf_ns_to_ticks = f_ns_to_ticks,
    .now_ticks = f_now,
    .timebase = f_timebase,
    .wall_ns = f_wall,
    .ncpu = f_ncpu,
    .self_pid = f_self,
    .sleep_ms = f_sleep,
    .guard = f_guard,
};

/* ------------------------------------------------------------ helpers */

static char g_dir[PATH_MAX]; /* the test's directory, realpath'd */

static bool read_file(const char *name, char *buf, size_t cap)
{
    char p[PATH_MAX + 64];
    snprintf(p, sizeof p, "%s/%s", g_dir, name);
    FILE *f = fopen(p, "r");
    if (!f) return false;
    size_t n = fread(buf, 1, cap - 1, f);
    buf[n] = 0;
    fclose(f);
    return true;
}

static bool file_exists(const char *name)
{
    char p[PATH_MAX + 64];
    snprintf(p, sizeof p, "%s/%s", g_dir, name);
    return access(p, F_OK) == 0;
}

static bool reaped(int32_t pid)
{
    int st;
    return waitpid((pid_t)pid, &st, WNOHANG) < 0 && errno == ECHILD;
}

static const char *const g_env[] = { "PATH=/usr/bin:/bin", "FOO=bar", NULL };

/* The users a spec runs as: this process's, another uid, and a zeroed one
 * (uid and gid 0, what os_user_from_ids refuses to make). */
static OsUser g_me_user, g_other_user, g_zero_user;

static void users_init(void)
{
    os_user_current(&g_me_user);
    os_user_from_ids(&g_other_user, (uint32_t)getuid() + 1, (uint32_t)getgid() ? (uint32_t)getgid() : 20u);
    memset(&g_zero_user, 0, sizeof g_zero_user);
}

static LaunchSpec spec_for(const char *const *argv)
{
    LaunchSpec s;
    memset(&s, 0, sizeof s);
    s.path = argv[0];
    s.argv = argv;
    s.envp = g_env;
    s.cwd = g_dir;
    s.user = &g_me_user;
    return s;
}

typedef struct {
    int      n, started, execs, messages, stopped;
    uint32_t start_mode, start_pid, stop_reason, exec_pid;
    char     exec_path[PATH_MAX];
    uint16_t msg_code[16];
    uint32_t msg_pid[16];
    BackendStatus last;
} Seen;

/* Poll until BACKEND_END or ms pass. */
static void collect(Backend *b, Seen *s, int ms)
{
    static uint8_t buf[RECORD_SIZE_MAX];
    memset(s, 0, sizeof *s);
    for (int waited = 0; waited < ms; waited += 10) {
        size_t len = 0;
        s->last = b->ops->poll(b, buf, sizeof buf, &len, 10);
        for (size_t off = 0; off + sizeof(RecordHeader) <= len;) {
            const RecordHeader *h = (const RecordHeader *)(const void *)(buf + off);
            s->n++;
            if (h->type == EVENT_CAPTURE_STARTED) {
                const EventCaptureStarted *e = (const void *)h;
                s->started++;
                s->start_mode = e->mode;
                s->start_pid = e->pid;
            } else if (h->type == EVENT_PROCESS_EXEC) {
                const EventProcessExec *e = (const void *)h;
                if (s->execs++ == 0) {
                    s->exec_pid = e->pid;
                    size_t n = e->path_len < sizeof s->exec_path - 1 ? e->path_len : sizeof s->exec_path - 1;
                    memcpy(s->exec_path, e->path, n);
                    s->exec_path[n] = 0;
                }
            } else if (h->type == EVENT_MESSAGE) {
                const EventMessage *e = (const void *)h;
                if (s->messages < 16) {
                    s->msg_code[s->messages] = e->code;
                    s->msg_pid[s->messages] = e->pid;
                }
                s->messages++;
            } else if (h->type == EVENT_CAPTURE_STOPPED) {
                s->stopped++;
                s->stop_reason = ((const EventCaptureStopped *)(const void *)h)->reason;
            }
            off += h->size;
        }
        if (s->last != BACKEND_OK) break;
    }
}

static bool has_message(const Seen *s, uint16_t code, uint32_t pid)
{
    for (int i = 0; i < s->messages && i < 16; i++)
        if (s->msg_code[i] == code && s->msg_pid[i] == pid) return true;
    return false;
}

/* A MacProc that records the spawned pid and can refuse ownership. */
static MacProc g_wrap;
static int32_t g_spawned;
static int g_belongs_forced = 1; /* 1: the real answer; 0: "not the user's" */

static int w_spawn(const LaunchSpec *spec, MacHeld *h, int *stage)
{
    int e = mac_proc_real()->spawn_held(spec, h, stage);
    g_spawned = e ? 0 : h->pid;
    return e;
}
static int w_belongs(uint32_t pid, uint32_t uid)
{
    return g_belongs_forced ? mac_proc_real()->belongs(pid, uid) : 0;
}

static const MacProc *wrapped(void)
{
    g_wrap = *mac_proc_real();
    g_wrap.spawn_held = w_spawn;
    g_wrap.belongs = w_belongs;
    return &g_wrap;
}

/* -------------------------------------------------------------- tests */

/* Hold, release and the identity, on the process layer alone. */
static void test_hold_release(void)
{
    const MacProc *p = mac_proc_real();
    static const char *const argv[] = { "/bin/sh", "-c", "echo \"$(id -u) $(id -g) $(pwd -P) $FOO\" > out.txt", NULL };
    LaunchSpec s = spec_for(argv);
    MacHeld h;
    int stage = -1;
    CHECK(p->spawn_held(&s, &h, &stage) == 0 && stage == MAC_STAGE_READY && h.pid > 0);
    if (h.pid <= 0) return;
    usleep(100 * 1000);
    /* held: still our own image, not /bin/sh, and it has not run */
    char self[PROC_PIDPATHINFO_MAXSIZE], held[PROC_PIDPATHINFO_MAXSIZE];
    CHECK(proc_pidpath(getpid(), self, sizeof self) > 0);
    CHECK(proc_pidpath(h.pid, held, sizeof held) > 0 && strcmp(self, held) == 0);
    CHECK(!file_exists("out.txt"));
    CHECK(kill(h.pid, 0) == 0);
    int32_t pid = h.pid;
    CHECK(p->release(&h, &stage) == 0 && stage == MAC_STAGE_EXEC);
    int st = 0;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    char got[512], want[PATH_MAX + 64];
    snprintf(want, sizeof want, "%u %u %s bar\n", (unsigned)getuid(), (unsigned)getgid(), g_dir);
    CHECK(read_file("out.txt", got, sizeof got) && strcmp(got, want) == 0);
    if (strcmp(got, want) != 0) fprintf(stderr, "  got '%s' want '%s'\n", got, want);
}

/* A held child whose release pipe reaches EOF (the helper died, or gave up)
 * exits without executing anything. */
static void test_eof_exits(void)
{
    const MacProc *p = mac_proc_real();
    static const char *const argv[] = { "/bin/sh", "-c", "echo ran > eof.txt", NULL };
    LaunchSpec s = spec_for(argv);
    MacHeld h;
    int stage;
    CHECK(p->spawn_held(&s, &h, &stage) == 0);
    if (h.pid <= 0) return;
    close(h.release_fd); /* as when the helper dies: no release byte, EOF */
    int st = 0;
    CHECK(waitpid(h.pid, &st, 0) == h.pid && WIFEXITED(st) && WEXITSTATUS(st) == 125);
    close(h.status_fd);
    CHECK(!file_exists("eof.txt"));

    /* discard: the same, and it is reaped */
    CHECK(p->spawn_held(&s, &h, &stage) == 0);
    int32_t pid = h.pid;
    p->discard(&h);
    CHECK(h.pid == 0 && reaped(pid) && !file_exists("eof.txt"));
}

/* A held child keeps none of the parent's descriptors: a pipe opened without
 * close-on-exec reaches EOF once the parent closes its own write end. */
static void test_no_inherited_fds(void)
{
    const MacProc *p = mac_proc_real();
    int fds[2];
    CHECK(pipe(fds) == 0); /* no FD_CLOEXEC */
    static const char *const argv[] = { "/usr/bin/true", NULL };
    LaunchSpec s = spec_for(argv);
    MacHeld h;
    int stage;
    CHECK(p->spawn_held(&s, &h, &stage) == 0 && h.pid > 0);
    close(fds[1]);
    struct pollfd pf = { fds[0], POLLIN, 0 };
    int r = poll(&pf, 1, 100);
    char c;
    CHECK(r == 1 && read(fds[0], &c, 1) == 0); /* EOF: the held child has no copy */
    close(fds[0]);
    if (h.pid > 0) p->discard(&h);
}

/* Signal dispositions are reset: SIGUSR1 ignored here still kills the target
 * (a shell cannot undo a signal ignored on entry, so this would survive). */
static void test_signals_reset(void)
{
    const MacProc *p = mac_proc_real();
    struct sigaction ign, old;
    memset(&ign, 0, sizeof ign);
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    sigaction(SIGUSR1, &ign, &old);
    static const char *const argv[] = { "/bin/sh", "-c", "kill -USR1 $$; exit 3", NULL };
    LaunchSpec s = spec_for(argv);
    MacHeld h;
    int stage;
    CHECK(p->spawn_held(&s, &h, &stage) == 0 && h.pid > 0);
    int32_t pid = h.pid;
    CHECK(p->release(&h, &stage) == 0);
    int st = 0;
    CHECK(waitpid((pid_t)pid, &st, 0) == (pid_t)pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGUSR1);
    sigaction(SIGUSR1, &old, NULL);
}

/* Refusals before anything runs. */
static void test_refusals(void)
{
    const MacProc *p = mac_proc_real();
    static const char *const argv[] = { "/bin/sh", "-c", "echo ran > refused.txt", NULL };
    LaunchSpec s = spec_for(argv);
    MacHeld h;
    int stage = -1;
    s.user = &g_other_user; /* someone else: only root may, and only to the user */
    CHECK(p->spawn_held(&s, &h, &stage) == EPERM && stage == MAC_STAGE_IDS && h.pid == 0);
    s.user = &g_zero_user; /* uid and gid 0 */
    CHECK(p->spawn_held(&s, &h, &stage) == EPERM && stage == MAC_STAGE_IDS && h.pid == 0);
    s = spec_for(argv);
    s.user = NULL;
    CHECK(p->spawn_held(&s, &h, &stage) == EPERM && h.pid == 0);
    s = spec_for(argv);
    s.cwd = "/nonexistent-t1g-dir";
    CHECK(p->spawn_held(&s, &h, &stage) == ENOENT && stage == MAC_STAGE_CHDIR && h.pid == 0);
    s = spec_for(argv);
    s.path = "/nonexistent-t1g-dir/prog";
    CHECK(p->spawn_held(&s, &h, &stage) == 0);
    int32_t pid = h.pid;
    CHECK(p->release(&h, &stage) == ENOENT && stage == MAC_STAGE_EXEC);
    CHECK(reaped(pid));
    CHECK(!file_exists("refused.txt"));
}

static void test_belongs(void)
{
    const MacProc *p = mac_proc_real();
    uint32_t me = (uint32_t)getuid();
    CHECK(p->belongs((uint32_t)getpid(), me) == 1);
    CHECK(backend_native_belongs((uint32_t)getpid(), &g_me_user));
    CHECK(!backend_native_belongs((uint32_t)getpid(), &g_other_user));
    CHECK(!backend_native_belongs((uint32_t)getpid(), &g_zero_user));
    CHECK(p->belongs((uint32_t)getpid(), me + 1) == 0);
    CHECK(p->belongs((uint32_t)getpid(), 0) == 0);
    CHECK(!backend_native_belongs(1, &g_me_user)); /* launchd: root's */
    CHECK(!backend_native_belongs(0, &g_me_user));
    uint32_t ruid = 99;
    CHECK(p->owner((uint32_t)getpid(), &ruid) == 0 && ruid == me);

    /* an exited, unreaped child (a zombie) can still be checked; once reaped
     * it is gone */
    static const char *const argv[] = { "/usr/bin/true", NULL };
    LaunchSpec s = spec_for(argv);
    MacHeld h;
    int stage, wh = -1;
    CHECK(p->spawn_held(&s, &h, &stage) == 0);
    int32_t pid = h.pid;
    CHECK(p->watch((uint32_t)pid, &wh) == 0);
    CHECK(p->release(&h, &stage) == 0);
    bool exited = false;
    for (int i = 0; i < 300 && !exited; i++) {
        exited = p->exited(wh);
        if (!exited) usleep(10 * 1000);
    }
    CHECK(exited);
    CHECK(p->belongs((uint32_t)pid, me) == 1);
    p->unwatch(wh);
    int st;
    CHECK(waitpid((pid_t)pid, &st, 0) == (pid_t)pid);
    CHECK(p->belongs((uint32_t)pid, me) == -1);
}

/* Launch through the backend: STARTED (launched), the exec, then the exit
 * watch ends it. The backend never reaps the target (the helper's connection
 * does, after its SIGTERM on disconnect): it is still a zombie after destroy. */
static void test_backend_launch(void)
{
    static const char *const argv[] = { "/bin/sh", "-c", "id -u > launched.txt", NULL };
    LaunchSpec s = spec_for(argv);
    Backend *b = mac_backend_create(&fake_sys, NULL);
    CaptureConfig cfg = { 1000, CAPTURE_WAIT_STACKS };
    uint32_t pid = 0;
    CHECK(b->ops->launch(b, &cfg, &s, &pid) == BACKEND_ERR_UNSUPPORTED && pid == 0); /* no process layer */
    mac_backend_set_proc(b, wrapped());
    CHECK(b->ops->launch(b, &cfg, &s, &pid) == BACKEND_OK && pid != 0 && (int32_t)pid == g_spawned);
    uint32_t again = 0;
    CHECK(b->ops->launch(b, &cfg, &s, &again) == BACKEND_ERR_STATE && again == 0);
    Seen e;
    collect(b, &e, 10000);
    CHECK(e.last == BACKEND_END && e.started == 1 && e.stopped == 1);
    CHECK(e.start_mode == CAPTURE_LAUNCHED && e.start_pid == pid);
    CHECK(e.execs == 1 && e.exec_pid == pid && strcmp(e.exec_path, "/bin/sh") == 0);
    CHECK(e.stop_reason == STOP_TARGET_EXITED);
    char got[64], want[64];
    snprintf(want, sizeof want, "%u\n", (unsigned)getuid());
    CHECK(read_file("launched.txt", got, sizeof got) && strcmp(got, want) == 0);
    b->ops->destroy(b);
    /* still a zombie: its pid cannot be reused under the helper's SIGTERM */
    siginfo_t si;
    memset(&si, 0, sizeof si);
    CHECK(waitid(P_PID, (id_t)pid, &si, WEXITED | WNOHANG | WNOWAIT) == 0 && si.si_pid == (pid_t)pid);
    int st;
    CHECK(waitpid((pid_t)pid, &st, 0) == (pid_t)pid); /* the test plays the helper */

    /* following children: the exit watch alone does not end it (the decoder
     * does, from the stream; the fake has none), stop does */
    static const char *const argv2[] = { "/usr/bin/true", NULL };
    s = spec_for(argv2);
    b = mac_backend_create(&fake_sys, NULL);
    mac_backend_set_proc(b, wrapped());
    CaptureConfig follow = { 1000, CAPTURE_FOLLOW_CHILDREN };
    CHECK(b->ops->launch(b, &follow, &s, &pid) == BACKEND_OK);
    collect(b, &e, 300);
    CHECK(e.last == BACKEND_OK && e.started == 1 && e.stopped == 0);
    CHECK(b->ops->stop(b) == BACKEND_OK);
    collect(b, &e, 1000);
    CHECK(e.last == BACKEND_END && e.stop_reason == STOP_REQUESTED);
    b->ops->destroy(b);
    CHECK(waitpid((pid_t)pid, &st, 0) == (pid_t)pid); /* the test plays the helper */
}

/* Failed launches leave no process and the trace state restored. */
static void test_backend_launch_fails(void)
{
    static const char *const bad[] = { "/nonexistent-t1g-dir/prog", NULL };
    LaunchSpec s = spec_for(bad);
    CaptureConfig cfg = { 1000, 0 };
    uint32_t pid = 7;
    Backend *b = mac_backend_create(&fake_sys, NULL);
    mac_backend_set_proc(b, wrapped());
    int removes = g.removes;
    CHECK(b->ops->launch(b, &cfg, &s, &pid) == BACKEND_ERR_LAUNCH && pid == 0);
    CHECK(g_spawned > 0 && reaped(g_spawned));
    CHECK(g.removes >= removes + 2); /* the start's KDREMOVE, the teardown's */
    Seen e;
    collect(b, &e, 50);
    CHECK(e.n == 0);
    b->ops->destroy(b);

    /* tracing cannot be set up: the held child goes, never having run */
    static const char *const argv[] = { "/bin/sh", "-c", "echo ran > notrace.txt", NULL };
    s = spec_for(argv);
    b = mac_backend_create(&fake_sys, NULL);
    mac_backend_set_proc(b, wrapped());
    g.fail_setbuf = ENOMEM;
    CHECK(b->ops->launch(b, &cfg, &s, &pid) != BACKEND_OK && pid == 0);
    g.fail_setbuf = 0;
    CHECK(g_spawned > 0 && reaped(g_spawned) && !file_exists("notrace.txt"));
    b->ops->destroy(b);

    /* someone else's identity, root's, an empty path: refused up front */
    b = mac_backend_create(&fake_sys, NULL);
    mac_backend_set_proc(b, wrapped());
    s = spec_for(argv);
    s.user = &g_zero_user;
    CHECK(b->ops->launch(b, &cfg, &s, &pid) == BACKEND_ERR_PERMISSION);
    s = spec_for(argv);
    s.user = &g_other_user;
    CHECK(b->ops->launch(b, &cfg, &s, &pid) == BACKEND_ERR_PERMISSION);
    s = spec_for(argv);
    s.path = "";
    CHECK(b->ops->launch(b, &cfg, &s, &pid) == BACKEND_ERR_INVALID);
    CHECK(!file_exists("notrace.txt"));
    b->ops->destroy(b);
}

/* The periodic check: a target that stops being the user's ends the capture
 * with MESSAGE_SETID_EXCLUDED naming it and STOP_SETID. */
static void test_backend_setid_backstop(void)
{
    static const char *const argv[] = { "/bin/sleep", "2", NULL };
    LaunchSpec s = spec_for(argv);
    Backend *b = mac_backend_create(&fake_sys, NULL);
    mac_backend_set_proc(b, wrapped());
    CaptureConfig cfg = { 1000, 0 };
    uint32_t pid = 0;
    CHECK(b->ops->launch(b, &cfg, &s, &pid) == BACKEND_OK);
    g_belongs_forced = 0;
    Seen e;
    collect(b, &e, 1500); /* MAC_CHECK_NS is 250 ms */
    g_belongs_forced = 1;
    CHECK(e.last == BACKEND_END && e.stop_reason == STOP_SETID);
    CHECK(has_message(&e, MESSAGE_SETID_EXCLUDED, pid));
    b->ops->destroy(b);
    if (pid) {
        kill((pid_t)pid, SIGKILL); /* the test plays the helper's disconnect */
        int st;
        CHECK(waitpid((pid_t)pid, &st, 0) == (pid_t)pid);
    }
}

/* Attach to a child of the test (ours, so it belongs). Without root the task
 * port is refused: MESSAGE_NO_INSPECTION, and the capture goes on. */
static void test_backend_attach(void)
{
    pid_t child = 0;
    char *const argv[] = { "/bin/sleep", "2", NULL };
    CHECK(posix_spawn(&child, "/bin/sleep", NULL, NULL, argv, environ) == 0);
    if (child <= 0) return;
    Backend *b = mac_backend_create(&fake_sys, NULL);
    mac_backend_set_proc(b, wrapped());
    CaptureConfig cfg = { 1000, 0 };
    CHECK(b->ops->attach(b, &cfg, 1) != BACKEND_OK); /* launchd */
    CHECK(b->ops->attach(b, &cfg, (uint32_t)child) == BACKEND_OK);
    Seen e;
    collect(b, &e, 100);
    CHECK(e.started == 1 && e.start_mode == CAPTURE_ATTACHED && e.start_pid == (uint32_t)child);
    CHECK(e.execs == 1 && strcmp(e.exec_path, "/bin/sleep") == 0);
    if (geteuid() != 0) CHECK(has_message(&e, MESSAGE_NO_INSPECTION, (uint32_t)child));
    kill(child, SIGKILL);
    collect(b, &e, 3000);
    CHECK(e.last == BACKEND_END && e.stop_reason == STOP_TARGET_EXITED);
    int st;
    CHECK(waitpid(child, &st, 0) == child); /* ours to reap, not the backend's */
    b->ops->destroy(b);

    /* a process that is gone */
    b = mac_backend_create(&fake_sys, NULL);
    mac_backend_set_proc(b, wrapped());
    CHECK(b->ops->attach(b, &cfg, (uint32_t)child) == BACKEND_ERR_NO_PROCESS);
    b->ops->destroy(b);
}

int test_macos_launch(void)
{
    failures = 0;
    users_init();
    char tmpl[] = "/tmp/prof_t1g_XXXXXX";
    if (!mkdtemp(tmpl) || !realpath(tmpl, g_dir)) {
        fprintf(stderr, "launch_test: no temporary directory\n");
        return 1;
    }
    test_hold_release();
    test_eof_exits();
    test_no_inherited_fds();
    test_signals_reset();
    test_refusals();
    test_belongs();
    test_backend_launch();
    test_backend_launch_fails();
    test_backend_setid_backstop();
    test_backend_attach();
    static const char *const files[] = { "out.txt", "eof.txt", "refused.txt", "launched.txt", "notrace.txt" };
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        char p[PATH_MAX + 64];
        snprintf(p, sizeof p, "%s/%s", g_dir, files[i]);
        unlink(p);
    }
    rmdir(g_dir);
    if (failures) fprintf(stderr, "launch_test: %d check(s) failed\n", failures);
    return failures;
}
