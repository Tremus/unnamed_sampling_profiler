/* Helper internals, driven without a process: a failed backend whose stop
 * still waits in the queue must not let a new capture start. Includes
 * helper.c to reach its statics; built as its own executable. */
#include "helper/helper.c"

#include <sys/socket.h>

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
/* T1g: a backend whose launch "starts" a real child (g_child) and whose stop
 * ends the capture cleanly: STOPPED, then END. */
static pid_t g_child;
typedef struct { Backend base; int stage; } Stopping; /* 0 running, 1 stopped, 2 delivered */
static BackendStatus s_launch(Backend *b, const CaptureConfig *c, const LaunchSpec *s, uint32_t *pid)
{ (void)b; (void)c; (void)s; *pid = (uint32_t)g_child; return BACKEND_OK; }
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

static int g_belongs_left = -1; /* T1g: checks that still pass; -1 every one */
static bool belongs(uint32_t pid, uint32_t uid)
{
    (void)pid; (void)uid;
    if (g_belongs_left < 0) return true;
    if (g_belongs_left == 0) return false;
    g_belongs_left--;
    return true;
}

static size_t drain_count(int fd, uint16_t *types, size_t max)
{
    uint8_t buf[1 << 16];
    size_t n = 0, have = 0;
    for (;;) {
        ssize_t r = recv(fd, buf + have, sizeof buf - have, MSG_DONTWAIT);
        if (r <= 0) break;
        have += (size_t)r;
        size_t off = 0;
        while (have - off >= 8) {
            RecordHeader h;
            memcpy(&h, buf + off, 8);
            if (have - off < h.size) break;
            if (n < max) types[n] = h.type;
            n++;
            off += h.size;
        }
        memmove(buf, buf + off, have - off);
        have -= off;
    }
    return n;
}

/* T1g children: 0 exits at once, 1 waits for signals, 2 ignores SIGTERM
 * (ready once the parent can see it). */
static pid_t spawn_child(int kind)
{
    int fds[2];
    if (pipe(fds) != 0) return -1;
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
    return p;
}

static bool wait_exited(pid_t p)
{
    for (int i = 0; i < 200; i++) {
        siginfo_t si;
        memset(&si, 0, sizeof si);
        if (waitid(P_PID, (id_t)p, &si, WEXITED | WNOHANG | WNOWAIT) == 0 && si.si_pid == p) return true;
        usleep(5 * 1000);
    }
    return false;
}

/* Launch child (as the target), stop, and read to the end: the backend is gone. */
static void launch_and_stop(Client *cl, const HelperConfig *cfg, CmdLaunch *m, int peer, uint16_t *types,
                            pid_t child, uint32_t seq)
{
    g_child = child;
    m->seq = seq;
    CHECK(handle_command(cl, cfg, &m->h));
    CHECK(cl->b != NULL && cl->target_pid == (uint32_t)child);
    CmdSimple stop;
    memset(&stop, 0, sizeof stop);
    stop.h.size = sizeof stop; stop.h.type = CMD_STOP; stop.seq = seq + 1;
    CHECK(handle_command(cl, cfg, &stop.h));
    for (int i = 0; i < 10 && cl->b; i++) {
        CHECK(backend_step(cl));
        CHECK(ipc_conn_flush(&cl->conn));
        drain_count(peer, types, 100000);
    }
    CHECK(cl->b == NULL && cl->target_pid == 0);
}

int main(void)
{
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    HelperConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.uid = 1000; cfg.gid = 1000;
    cfg.create = create;
    cfg.belongs = belongs;

    Client cl;
    memset(&cl, 0, sizeof cl);
    cl.pollbuf = malloc(RECORD_SIZE_MAX);
    CHECK(ipc_conn_init(&cl.conn, sv[0], IPC_QUEUE_MIN));
    cl.hello_done = true;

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
    uint16_t types[100000];
    size_t n = 0, replies = 0;
    for (int i = 0; i < 5000 && !(i > 2 && cl.pend_off == cl.pend_len && ipc_conn_out_used(&cl.conn) == 0); i++) {
        n += drain_count(sv[1], types + n, 100000 - n);
        CHECK(backend_step(&cl));
        CHECK(ipc_conn_flush(&cl.conn));
    }
    n += drain_count(sv[1], types + n, 100000 - n);
    for (size_t i = 0; i < n; i++) replies += types[i] == PROTO_REPLY;
    CHECK(replies == 2);
    CHECK(n >= 4 && types[n - 1] == EVENT_CAPTURE_STOPPED);
    CHECK(types[n - 2] == EVENT_MESSAGE && types[n - 3] == EVENT_LOST);
    CHECK(cl.b == NULL && cl.pend_off == cl.pend_len && cl.dropped == 0);
    CHECK(g_created == created);

    /* and now a launch is accepted */
    CHECK(handle_command(&cl, &cfg, &m->h));
    CHECK(g_created == created + 1 && cl.b != NULL);
    end_capture(&cl);

    /* T1g: the pid stops belonging between the first check and the attach
     * (reused): the check after the attach refuses it and ends the capture */
    CHECK(ipc_conn_flush(&cl.conn));
    n = drain_count(sv[1], types, 100000);
    g_belongs_left = 1;
    at.seq = 9;
    CHECK(handle_command(&cl, &cfg, &at.h));
    CHECK(g_created == created + 2 && cl.b == NULL && cl.target_pid == 0);
    CHECK(ipc_conn_flush(&cl.conn));
    {
        uint8_t rb[256];
        ssize_t r = recv(sv[1], rb, sizeof rb, MSG_DONTWAIT);
        ProtoReply rep;
        CHECK(r == (ssize_t)sizeof rep);
        if (r == (ssize_t)sizeof rep) {
            memcpy(&rep, rb, sizeof rep);
            CHECK(rep.h.type == PROTO_REPLY && rep.seq == 9 && rep.status == BACKEND_ERR_PERMISSION && rep.pid == 0);
        }
    }
    g_belongs_left = -1;
    ipc_conn_close(&cl.conn);
    close(sv[1]);
    free(cl.pollbuf);

    /* T1g, plan 4.6 "Disconnect": every target a connection launched is sent
     * SIGTERM when the GUI goes, even after its capture ended (prof-dump stops,
     * reads to the end, then disconnects). Three launches on one connection:
     * c1 exits by itself (reaped at the next launch), c2 runs until the
     * disconnect (SIGTERMed and reaped), c3 ignores SIGTERM (handed to the
     * pending list, reaped on a later tick once it is gone). */
    pid_t c1 = spawn_child(0), c2 = spawn_child(1), c3 = spawn_child(2);
    CHECK(c1 > 0 && c2 > 0 && c3 > 0);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    cfg.create = create_stopping;
    cfg.kill_target = true;
    memset(&cl, 0, sizeof cl);
    cl.pollbuf = malloc(RECORD_SIZE_MAX);
    CHECK(ipc_conn_init(&cl.conn, sv[0], IPC_QUEUE_MIN));
    cl.hello_done = true;
    launch_and_stop(&cl, &cfg, m, sv[1], types, c1, 10);
    CHECK(cl.nowned == 1 && cl.owned[0] == (uint32_t)c1);
    CHECK(wait_exited(c1)); /* a zombie now, still ours */
    launch_and_stop(&cl, &cfg, m, sv[1], types, c2, 12);
    CHECK(cl.nowned == 1 && cl.owned[0] == (uint32_t)c2); /* c1 pruned ... */
    int wst;
    CHECK(waitpid(c1, &wst, WNOHANG) < 0 && errno == ECHILD); /* ... and reaped */
    launch_and_stop(&cl, &cfg, m, sv[1], types, c3, 14);
    CHECK(cl.nowned == 2);
    CHECK(kill(c2, 0) == 0 && kill(c3, 0) == 0); /* the captures' ends touched neither */
    finish_client(&cl, &cfg); /* the disconnect */
    CHECK(cl.nowned == 0);
    CHECK(waitpid(c2, &wst, WNOHANG) < 0 && errno == ECHILD); /* signalled and reaped */
    CHECK(kill(c3, 0) == 0 && g_npending == 1 && g_pending[0] == (uint32_t)c3); /* ignored it */
    close(sv[1]);
    kill(c3, SIGKILL);
    Client idle;
    memset(&idle, 0, sizeof idle);
    for (int i = 0; i < 100 && g_npending; i++) { CHECK(backend_step(&idle)); usleep(10 * 1000); }
    CHECK(g_npending == 0 && waitpid(c3, &wst, WNOHANG) < 0 && errno == ECHILD); /* reaped on a tick */

    /* bounds: a full pending list drops the pid; a connection owning
     * OWNED_MAX live targets refuses another launch */
    pid_t c4 = spawn_child(1), c5 = spawn_child(1);
    CHECK(c4 > 0 && c5 > 0);
    for (int i = 0; i < PENDING_MAX; i++) g_pending[i] = (uint32_t)c4;
    g_npending = PENDING_MAX;
    reap_later((uint32_t)c5);
    CHECK(g_npending == PENDING_MAX);
    g_npending = 0;
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    memset(&cl, 0, sizeof cl);
    cl.pollbuf = malloc(RECORD_SIZE_MAX);
    CHECK(ipc_conn_init(&cl.conn, sv[0], IPC_QUEUE_MIN));
    cl.hello_done = true;
    for (int i = 0; i < OWNED_MAX; i++) cl.owned[i] = (uint32_t)c4;
    cl.nowned = OWNED_MAX;
    g_child = c5;
    CHECK(handle_command(&cl, &cfg, &m->h));
    CHECK(cl.b == NULL && cl.nowned == OWNED_MAX);
    cl.nowned = 0;
    finish_client(&cl, &cfg);
    close(sv[1]);
    /* leave nothing running, whatever failed above */
    pid_t all[] = { c1, c2, c3, c4, c5 };
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
        if (all[i] <= 0) continue;
        kill(all[i], SIGKILL);
        waitpid(all[i], &wst, 0);
    }
    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    printf("helper unit tests passed\n");
    return 0;
}
