/* Helper internals, driven without a helper process: a failed backend whose
 * stop still waits in the queue must not let a new capture start; owned
 * targets are ended at the disconnect. Includes helper.c to reach its
 * statics; built as its own executable. The connection is a real one on a
 * private endpoint. */
#if !defined(_WIN32) && !defined(__APPLE__)
#define _POSIX_C_SOURCE 200809L /* kill, waitid, siginfo_t under -std=c99 (glibc) */
#endif
#include "helper/helper.c"

#include "base/os_file.h"
#include "base/os_proc.h"
#include "base/os_thread.h"
#include "base/os_time.h"

#ifndef _WIN32
#include <errno.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static int failures;
#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static int g_created;

typedef struct { Backend base; } Failing;

static BackendStatus f_launch(Backend *b, const CaptureConfig *c, const LaunchSpec *s, uint32_t *pid)
{ (void)b; (void)c; (void)s; *pid = 100; return BACKEND_OK; }
static BackendStatus f_attach(Backend *b, const CaptureConfig *c, uint32_t pid)
{ (void)b; (void)c; (void)pid; return BACKEND_OK; }
static BackendStatus f_ok(Backend *b) { (void)b; return BACKEND_OK; }
static BackendStatus f_rate(Backend *b, uint32_t r) { (void)b; (void)r; return BACKEND_OK; }
static BackendStatus f_poll(Backend *b, void *buf, size_t cap, size_t *len, uint32_t t)
{ (void)b; (void)buf; (void)cap; (void)t; *len = 0; return BACKEND_ERR_SYSTEM; }
static void f_destroy(Backend *b) { free(b); }
static const BackendOps ops = { "failing", f_launch, f_attach, f_ok, f_ok, f_rate, f_ok, f_poll, f_destroy };

static Backend *create(BackendStatus *st)
{
    *st = BACKEND_OK;
    g_created++;
    Failing *f = calloc(1, sizeof *f);
    f->base.ops = &ops;
    return &f->base;
}
/* A backend whose launch "starts" a real child (g_child) and whose stop
 * ends the capture cleanly: STOPPED, then END. */
static OsProc g_child;
typedef struct { Backend base; int stage; } Stopping; /* 0 running, 1 stopped, 2 delivered */
static BackendStatus s_launch(Backend *b, const CaptureConfig *c, const LaunchSpec *s, uint32_t *pid)
{ (void)b; (void)c; (void)s; *pid = g_child.pid; return BACKEND_OK; }
static BackendStatus s_stop(Backend *b) { Stopping *s = (Stopping *)b; if (!s->stage) s->stage = 1; return BACKEND_OK; }
static BackendStatus s_poll(Backend *b, void *buf, size_t cap, size_t *len, uint32_t t)
{
    Stopping *s = (Stopping *)b;
    (void)cap; (void)t;
    *len = 0;
    if (s->stage == 2) return BACKEND_END;
    if (s->stage == 0) return BACKEND_OK;
    EventCaptureStopped e;
    memset(&e, 0, sizeof e);
    e.h.size = sizeof e; e.h.type = EVENT_CAPTURE_STOPPED; e.time_ns = 1; e.reason = STOP_REQUESTED;
    memcpy(buf, &e, sizeof e);
    *len = sizeof e;
    s->stage = 2;
    return BACKEND_OK;
}
static const BackendOps stopping_ops = { "stopping", s_launch, f_attach, f_ok, f_ok, f_rate, s_stop, s_poll, f_destroy };
static Backend *create_stopping(BackendStatus *st)
{
    *st = BACKEND_OK;
    Stopping *s = calloc(1, sizeof *s);
    s->base.ops = &stopping_ops;
    return &s->base;
}

#ifdef _WIN32
/* HelperConfig.target_proc: the backend hands over the target's handle (here
 * the test's own, which it then no longer uses). */
static bool take_child(Backend *b, uint32_t pid, OsProc *out)
{
    (void)b;
    if (pid != g_child.pid) return false;
    *out = g_child;
    return true;
}
#endif

static int g_belongs_left = -1; /* checks that still pass; -1 every one */
static bool belongs(uint32_t pid, const OsUser *user)
{
    (void)pid; (void)user;
    if (g_belongs_left < 0) return true;
    if (g_belongs_left == 0) return false;
    g_belongs_left--;
    return true;
}

/* ---- the connection: a private endpoint, the helper's side in a Client ---- */

static IpcServer *g_srv;
static char       g_ep[IPC_ENDPOINT_MAX];
static OsUser     g_me;
#ifndef _WIN32
static char       g_dir[200];
#endif

static bool server_open(void)
{
#ifdef _WIN32
    snprintf(g_ep, sizeof g_ep, "\\\\.\\pipe\\prof-helper-unit-%llu", (unsigned long long)os_mono_ns());
#else
    if (os_temp_dir("phu", g_dir, sizeof g_dir) != OS_OK) return false;
    snprintf(g_ep, sizeof g_ep, "%s/h.sock", g_dir);
#endif
    return ipc_server_open(g_ep, &g_me, &g_srv) == IPC_OK;
}

/* Connect and accept (pair() in test_transport.c): the helper's end goes to
 * cl->conn, the GUI's to gui. */
static bool open_client(Client *cl, IpcConn *gui)
{
    IpcHandle a = NULL, sv = NULL;
    memset(gui, 0, sizeof *gui);
    if (ipc_connect(g_ep, 0, &a) != IPC_OK) return false;
    if (!ipc_server_accept(g_srv, 2000, &sv)) {
        ipc_handle_close(a);
        return false;
    }
    bool ok = ipc_conn_init(gui, a, IPC_QUEUE_MIN);
    ok = ipc_conn_init(&cl->conn, sv, IPC_QUEUE_MIN) && ok;
    return ok;
}

/* Read what the helper has written; count the records, keeping the first
 * max types. Waits a little for more (overlapped reads on Windows finish
 * asynchronously), stops after a quiet wait. */
static size_t drain_count(IpcConn *gui, uint16_t *types, size_t max)
{
    size_t n = 0;
    for (;;) {
        size_t before = n;
        ipc_conn_fill(gui);
        for (;;) {
            const RecordHeader *h;
            if (ipc_conn_next(gui, &h) != IPC_REC_OK) break;
            if (n < max) types[n] = h->type;
            n++;
        }
        if (n == before) {
            ipc_conn_wait(gui, 20, false, NULL);
            ipc_conn_fill(gui);
            const RecordHeader *h;
            if (ipc_conn_next(gui, &h) != IPC_REC_OK) break;
            if (n < max) types[n] = h->type;
            n++;
        }
    }
    return n;
}

/* ---- children: 0 exits at once, 1 waits until ended, 2 (POSIX) ignores SIGTERM ---- */

#ifdef _WIN32
static char g_self[1024];

static bool spawn_child(int kind, OsProc *p)
{
    const char *argv[] = { g_self, "--child", kind == 0 ? "exit" : "wait", NULL };
    return os_proc_spawn(p, g_self, argv) == OS_OK;
}
#else
/* Forked; ready once the parent can see it (kind 2 has its SIGTERM ignored). */
static bool spawn_child(int kind, OsProc *out)
{
    memset(out, 0, sizeof *out);
    int fds[2];
    if (pipe(fds) != 0) return false;
    pid_t p = fork();
    if (p == 0) {
        if (kind == 0) _exit(0);
        if (kind == 2) signal(SIGTERM, SIG_IGN);
        close(fds[0]);
        close(fds[1]); /* ready */
        for (;;) pause();
    }
    close(fds[1]);
    char c;
    while (read(fds[0], &c, 1) < 0 && errno == EINTR) {}
    close(fds[0]);
    return p > 0 && os_proc_adopt((uint32_t)p, out) == OS_OK;
}

static bool wait_exited(pid_t p)
{
    for (int i = 0; i < 200; i++) {
        siginfo_t si;
        memset(&si, 0, sizeof si);
        if (waitid(P_PID, (id_t)p, &si, WEXITED | WNOHANG | WNOWAIT) == 0 && si.si_pid == p) return true;
        os_sleep_ms(5);
    }
    return false;
}
#endif

/* Launch child (as the target), stop, and read to the end: the backend is gone. */
static void launch_and_stop(Client *cl, const HelperConfig *cfg, CmdLaunch *m, IpcConn *gui, uint16_t *types,
                            OsProc child, uint32_t seq)
{
    g_child = child;
    m->seq = seq;
    CHECK(handle_command(cl, cfg, &m->h));
    CHECK(cl->b != NULL && cl->target_pid == child.pid);
    CmdSimple stop;
    memset(&stop, 0, sizeof stop);
    stop.h.size = sizeof stop; stop.h.type = CMD_STOP; stop.seq = seq + 1;
    CHECK(handle_command(cl, cfg, &stop.h));
    for (int i = 0; i < 10 && cl->b; i++) {
        CHECK(backend_step(cl));
        CHECK(ipc_conn_flush(&cl->conn));
        drain_count(gui, types, 100000);
    }
    CHECK(cl->b == NULL && cl->target_pid == 0);
}

static Client *new_client(Client *cl, IpcConn *gui)
{
    memset(cl, 0, sizeof *cl);
    cl->user = &g_me;
    cl->pollbuf = malloc(RECORD_SIZE_MAX);
    CHECK(open_client(cl, gui));
    cl->hello_done = true;
    return cl;
}

int main(int argc, char **argv)
{
    /* the fake's goldens assume no clamp (PROFILER_FAKE_TOP_RATE is for looking at the GUI) */
#ifdef _WIN32
    _putenv_s("PROFILER_FAKE_TOP_RATE", "");
#else
    unsetenv("PROFILER_FAKE_TOP_RATE");
#endif
    if (argc >= 3 && !strcmp(argv[1], "--child")) {
        if (!strcmp(argv[2], "exit")) return 0;
        os_sleep_ms(60000); /* until ended; never outlives a failed test by long */
        return 0;
    }
#ifdef _WIN32
    CHECK(os_proc_self_path(g_self, sizeof g_self) == OS_OK);
#endif
    CHECK(os_user_current(&g_me) == OS_OK);
    CHECK(server_open());
    HelperConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.user = &g_me;
    cfg.create = create;
    cfg.belongs = belongs;

    static uint16_t types[100000];
    Client cl;
    IpcConn gui;
    new_client(&cl, &gui);

    /* a running capture, then a queue with too little room for the failure records */
    cl.b = create(&(BackendStatus){0});
    cl.launched = true;
    RecordHeader filler = { 8, EVENT_THREAD_EXITED, 0 };
    while (ipc_conn_out_free(&cl.conn) >= 600) CHECK(ipc_conn_send(&cl.conn, &filler));
    CHECK(ipc_conn_out_free(&cl.conn) >= 100);
    cl.dropped = 3;          /* a pending loss, with its time */
    cl.dropped_time = 5000;
    cl.last_time = 4000;

    CHECK(backend_step(&cl));
    CHECK(cl.b == NULL);                      /* the backend is gone ... */
    CHECK(cl.pend_off < cl.pend_len);         /* ... but its stop waits */
    CHECK(!cl.stopped);

    /* launch and attach in that window: refused, nothing created */
    int created = g_created;
    unsigned char lb[128];
    memset(lb, 0, sizeof lb);
    CmdLaunch *m = (CmdLaunch *)(void *)lb;
    static const char strs[] = "/bin/x\0/tmp\0x";
    m->h.type = CMD_LAUNCH; m->seq = 7; m->rate_hz = 1000; m->argc = 1; m->strings_len = sizeof strs;
    memcpy(m->strings, strs, sizeof strs);
    m->h.size = (uint32_t)RECORD_PAD(sizeof(CmdLaunch) + sizeof strs);
    CHECK(handle_command(&cl, &cfg, &m->h));
    CmdAttach at;
    memset(&at, 0, sizeof at);
    at.h.size = sizeof at; at.h.type = CMD_ATTACH; at.seq = 8; at.rate_hz = 1000; at.pid = 100;
    CHECK(handle_command(&cl, &cfg, &at.h));
    CHECK(g_created == created && cl.b == NULL);
    CHECK(cl.pend_off < cl.pend_len);

    /* the GUI reads; the stop goes out after the loss, and the state clears */
    size_t n = 0, replies = 0;
    for (int i = 0; i < 5000 && !(i > 2 && cl.pend_off == cl.pend_len && ipc_conn_out_used(&cl.conn) == 0); i++) {
        n += drain_count(&gui, types + n, 100000 - n);
        CHECK(backend_step(&cl));
        CHECK(ipc_conn_flush(&cl.conn));
    }
    n += drain_count(&gui, types + n, 100000 - n);
    for (size_t i = 0; i < n; i++) replies += types[i] == PROTO_REPLY;
    CHECK(replies == 2);
    CHECK(n >= 4 && types[n - 1] == EVENT_CAPTURE_STOPPED);
    CHECK(n >= 4 && types[n - 2] == EVENT_MESSAGE && types[n - 3] == EVENT_LOST);
    CHECK(cl.b == NULL && cl.pend_off == cl.pend_len && cl.dropped == 0);
    CHECK(g_created == created);

    /* and now a launch is accepted */
    CHECK(handle_command(&cl, &cfg, &m->h));
    CHECK(g_created == created + 1 && cl.b != NULL);
    end_capture(&cl);

    /* The pid stops belonging between the first check and the attach
     * (reused): the check after the attach refuses it and ends the capture */
    CHECK(ipc_conn_flush(&cl.conn));
    drain_count(&gui, types, 100000);
    g_belongs_left = 1;
    at.seq = 9;
    CHECK(handle_command(&cl, &cfg, &at.h));
    CHECK(g_created == created + 2 && cl.b == NULL && cl.target_pid == 0);
    CHECK(ipc_conn_flush(&cl.conn));
    {
        const RecordHeader *r = NULL;
        CHECK(ipc_conn_recv(&gui, 2000, &r) == IPC_REC_OK);
        if (r) {
            ProtoReply rep;
            CHECK(r->size == sizeof rep);
            memcpy(&rep, r, sizeof rep);
            CHECK(rep.h.type == PROTO_REPLY && rep.seq == 9 && rep.status == BACKEND_ERR_PERMISSION && rep.pid == 0);
        }
        CHECK(drain_count(&gui, types, 100000) == 0); /* nothing else */
    }
    g_belongs_left = -1;
    ipc_conn_close(&cl.conn);
    ipc_conn_close(&gui);
    free(cl.pollbuf);

    /* Every target a connection launched is ended
     * when the GUI goes, even after its capture ended (prof-dump stops, reads
     * to the end, then disconnects). Launches on one connection: c1 exits by
     * itself (dropped at a later launch), c2 runs until the disconnect (ended
     * and waited for), on POSIX c3 ignores SIGTERM (handed to the pending
     * list, reaped on a later tick once it is gone). */
    cfg.create = create_stopping;
    cfg.kill_target = true;
#ifdef _WIN32
    cfg.target_proc = take_child;
    OsProc c1 = { 0, 0 }, c2 = { 0, 0 }, c4 = { 0, 0 }, c5 = { 0, 0 };
    CHECK(spawn_child(0, &c1) && spawn_child(1, &c2));
    new_client(&cl, &gui);
    launch_and_stop(&cl, &cfg, m, &gui, types, c1, 10);
    CHECK(cl.nowned == 1 && cl.owned[0].pid == c1.pid);
    for (int i = 0; i < 500 && cl.nowned; i++) { prune_owned(&cl); os_sleep_ms(10); } /* exited: dropped */
    CHECK(cl.nowned == 0);
    launch_and_stop(&cl, &cfg, m, &gui, types, c2, 12);
    CHECK(cl.nowned == 1 && cl.owned[0].pid == c2.pid);
    /* the Stop ended it (TerminateProcess); its handle is still owned */
    CHECK(cl.owned[0].h != 0 && os_proc_wait(&cl.owned[0], 5000, NULL) == OS_PROC_EXITED);
    CHECK(cl.nowned == 1);
    finish_client(&cl, &cfg); /* the disconnect: the spent entry is dropped */
    CHECK(cl.nowned == 0);
    ipc_conn_close(&gui);

    /* the disconnect ends a running target that no Stop ended */
    CHECK(spawn_child(1, &c2));
    new_client(&cl, &gui);
    g_child = c2;
    m->seq = 16;
    CHECK(handle_command(&cl, &cfg, &m->h));
    CHECK(cl.nowned == 1 && os_proc_wait(&cl.owned[0], 0, NULL) == OS_PROC_RUNNING);
    end_capture(&cl);
    CHECK(release_owned(&cl, &cfg) == 0); /* terminated and gone within 0.5 s */
    finish_client(&cl, &cfg);
    ipc_conn_close(&gui);

    /* bounds: a connection owning OWNED_MAX live targets refuses another launch */
    CHECK(spawn_child(1, &c4) && spawn_child(1, &c5));
    new_client(&cl, &gui);
    for (int i = 0; i < OWNED_MAX; i++) cl.owned[i] = c4; /* copies: never released below */
    cl.nowned = OWNED_MAX;
    g_child = c5;
    CHECK(handle_command(&cl, &cfg, &m->h));
    CHECK(cl.b == NULL && cl.nowned == OWNED_MAX);
    cl.nowned = 0;
    finish_client(&cl, &cfg);
    ipc_conn_close(&gui);
    os_proc_terminate(&c4);
    CHECK(os_proc_wait(&c4, 5000, NULL) == OS_PROC_EXITED);
    os_proc_terminate(&c5);
    CHECK(os_proc_wait(&c5, 5000, NULL) == OS_PROC_EXITED);
#else
    /* The Stop SIGTERMs the target too, so: c2 dies at its Stop and is
     * pruned at the next launch; c6, launched and never stopped, is ended by
     * the disconnect. */
    OsProc c1 = { 0, 0 }, c2 = { 0, 0 }, c3 = { 0, 0 }, c4 = { 0, 0 }, c5 = { 0, 0 }, c6 = { 0, 0 };
    CHECK(spawn_child(0, &c1) && spawn_child(1, &c2) && spawn_child(2, &c3) && spawn_child(1, &c6));
    new_client(&cl, &gui);
    launch_and_stop(&cl, &cfg, m, &gui, types, c1, 10);
    CHECK(cl.nowned == 1 && cl.owned[0].pid == c1.pid);
    CHECK(wait_exited((pid_t)c1.pid)); /* a zombie now, still ours */
    launch_and_stop(&cl, &cfg, m, &gui, types, c2, 12);
    CHECK(cl.nowned == 1 && cl.owned[0].pid == c2.pid); /* c1 pruned ... */
    int wst;
    CHECK(waitpid((pid_t)c1.pid, &wst, WNOHANG) < 0 && errno == ECHILD); /* ... and reaped */
    CHECK(wait_exited((pid_t)c2.pid)); /* ended by its Stop, unreaped */
    CHECK(kill((pid_t)c2.pid, 0) == 0); /* a zombie still: its pid is not free */
    launch_and_stop(&cl, &cfg, m, &gui, types, c3, 14);
    CHECK(cl.nowned == 1 && cl.owned[0].pid == c3.pid); /* c2 pruned and reaped */
    CHECK(waitpid((pid_t)c2.pid, &wst, WNOHANG) < 0 && errno == ECHILD);
    CHECK(kill((pid_t)c3.pid, 0) == 0); /* it ignored the Stop's SIGTERM */
    g_child = c6;
    m->seq = 16;
    CHECK(handle_command(&cl, &cfg, &m->h));
    CHECK(cl.nowned == 2 && kill((pid_t)c6.pid, 0) == 0);
    end_capture(&cl);
    finish_client(&cl, &cfg); /* the disconnect */
    CHECK(cl.nowned == 0);
    CHECK(waitpid((pid_t)c6.pid, &wst, WNOHANG) < 0 && errno == ECHILD); /* signalled and reaped */
    CHECK(kill((pid_t)c3.pid, 0) == 0 && g_npending == 1 && g_pending[0].pid == c3.pid); /* ignored it */
    ipc_conn_close(&gui);
    kill((pid_t)c3.pid, SIGKILL);
    Client idle;
    memset(&idle, 0, sizeof idle);
    for (int i = 0; i < 100 && g_npending; i++) { CHECK(backend_step(&idle)); os_sleep_ms(10); }
    CHECK(g_npending == 0 && waitpid((pid_t)c3.pid, &wst, WNOHANG) < 0 && errno == ECHILD); /* reaped on a tick */

    /* bounds: a full pending list drops the pid; a connection owning
     * OWNED_MAX live targets refuses another launch */
    CHECK(spawn_child(1, &c4) && spawn_child(1, &c5));
    for (int i = 0; i < PENDING_MAX; i++) g_pending[i] = c4;
    g_npending = PENDING_MAX;
    reap_later(&c5);
    CHECK(g_npending == PENDING_MAX);
    g_npending = 0;
    new_client(&cl, &gui);
    for (int i = 0; i < OWNED_MAX; i++) cl.owned[i] = c4;
    cl.nowned = OWNED_MAX;
    g_child = c5;
    CHECK(handle_command(&cl, &cfg, &m->h));
    CHECK(cl.b == NULL && cl.nowned == OWNED_MAX);
    cl.nowned = 0;
    finish_client(&cl, &cfg);
    ipc_conn_close(&gui);
    /* leave nothing running, whatever failed above */
    OsProc all[] = { c1, c2, c3, c4, c5, c6 };
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
        if (all[i].pid == 0) continue;
        kill((pid_t)all[i].pid, SIGKILL);
        waitpid((pid_t)all[i].pid, &wst, 0);
    }
#endif
    ipc_server_close(g_srv); /* every accepted handle is closed by now */
#ifndef _WIN32
    {
        char lock[600];
        snprintf(lock, sizeof lock, "%s.lock", g_ep); /* the lock file stays after the server */
        os_remove_file(lock);
        os_remove_dir(g_dir);
    }
#endif
    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    printf("helper unit tests passed\n");
    return 0;
}
