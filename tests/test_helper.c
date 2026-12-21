/* The helper over a real Unix socket: runs `profiler-helper --fake`, drives
 * start, pause, resume, stop, checks the stream, rejects malformed and
 * oversized records, and checks back-pressure accounting. */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "capture/fake/fake_backend.h"
#include "capture/fake/fake_modules.h"
#include "ipc/protocol.h"
#include "ipc/transport.h"

#ifndef HELPER_PATH
#define HELPER_PATH "profiler-helper"
#endif

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static int failures;

static pid_t start_helper(const char *sock, const char *extra1, const char *extra2)
{
    pid_t p = fork();
    if (p == 0) {
        char *args[10];
        int n = 0;
        args[n++] = (char *)HELPER_PATH;
        args[n++] = (char *)"--fake";
        args[n++] = (char *)"--socket";
        args[n++] = (char *)sock;
        if (extra1) args[n++] = (char *)extra1;
        if (extra2) args[n++] = (char *)extra2;
        args[n] = NULL;
        execv(HELPER_PATH, args);
        _exit(127);
    }
    return p;
}

static void stop_helper(pid_t p)
{
    if (p <= 0) return; /* a failed fork must not become kill(-1) */
    kill(p, SIGTERM);
    int st;
    waitpid(p, &st, 0);
}

static bool connect_to(IpcConn *c, const char *sock)
{
    for (int i = 0; i < 500; i++) {
        int fd = ipc_connect(sock);
        if (fd >= 0) return ipc_conn_init(c, fd, 1u << 20);
        usleep(10000);
    }
    return false;
}

static bool send_hello(IpcConn *c, uint32_t version)
{
    ProtoHello h;
    memset(&h, 0, sizeof h);
    h.h.size = sizeof h;
    h.h.type = CMD_HELLO;
    h.magic = PROTOCOL_MAGIC;
    h.version = version;
    return ipc_conn_send_blocking(c, &h, 2000);
}

/* Connects and completes the hello exchange. */
static bool open_session(IpcConn *c, const char *sock)
{
    if (!connect_to(c, sock)) return false;
    const RecordHeader *r;
    if (ipc_conn_recv(c, 3000, &r) != IPC_REC_OK || r->type != PROTO_HELLO) return false;
    const ProtoHello *h = (const ProtoHello *)(const void *)r;
    if (h->magic != PROTOCOL_MAGIC || h->version != PROTOCOL_VERSION || h->uid != (uint32_t)getuid()) return false;
    return send_hello(c, PROTOCOL_VERSION);
}

typedef struct {
    unsigned char *data;
    size_t         len, cap;
    size_t         count;
} Rec;

static void rec_add(Rec *r, const RecordHeader *h)
{
    if (r->len + h->size > r->cap) { r->cap = r->cap ? r->cap * 2 : 1u << 16; while (r->len + h->size > r->cap) r->cap *= 2; r->data = realloc(r->data, r->cap); }
    memcpy(r->data + r->len, h, h->size);
    r->len += h->size;
    r->count++;
}

/* Reads until the reply with seq arrives, keeping the events seen. */
static bool wait_reply(IpcConn *c, Rec *events, uint32_t seq, ProtoReply *out)
{
    for (int i = 0; i < 100000; i++) {
        const RecordHeader *r;
        IpcRecStatus st = ipc_conn_recv(c, 3000, &r);
        if (st != IPC_REC_OK) return false;
        if (r->type == PROTO_REPLY) {
            memcpy(out, r, sizeof *out);
            if (out->seq == seq) return true;
        } else if (events) rec_add(events, r);
    }
    return false;
}

static int simple_cmd(IpcConn *c, Rec *events, uint16_t type, uint32_t seq, ProtoReply *rep)
{
    CmdSimple m;
    memset(&m, 0, sizeof m);
    m.h.size = sizeof m;
    m.h.type = type;
    m.seq = seq;
    if (!ipc_conn_send_blocking(c, &m, 2000) || !wait_reply(c, events, seq, rep)) return -100;
    return rep->status;
}

static size_t build_launch(unsigned char *buf, uint32_t seq, uint32_t rate, uint32_t flags)
{
    static const char strs[] = "/bin/target\0/tmp\0target\0-x\0HOME=/tmp";
    CmdLaunch *m = (CmdLaunch *)(void *)buf;
    memset(buf, 0, 256);
    m->h.type = CMD_LAUNCH;
    m->seq = seq;
    m->rate_hz = rate;
    m->flags = flags;
    m->argc = 2;
    m->envc = 1;
    m->strings_len = sizeof strs; /* includes the final NUL */
    memcpy(m->strings, strs, sizeof strs);
    m->h.size = (uint32_t)RECORD_PAD(sizeof(CmdLaunch) + sizeof strs);
    return m->h.size;
}

static int launch(IpcConn *c, Rec *events, uint32_t seq, uint32_t rate, uint32_t flags, ProtoReply *rep)
{
    unsigned char buf[256];
    build_launch(buf, seq, rate, flags);
    if (!ipc_conn_send_blocking(c, buf, 2000) || !wait_reply(c, events, seq, rep)) return -100;
    return rep->status;
}

/* Reads until EVENT_CAPTURE_STOPPED or the end of the stream. */
static bool read_until_stopped(IpcConn *c, Rec *events)
{
    for (;;) {
        const RecordHeader *r;
        if (ipc_conn_recv(c, 5000, &r) != IPC_REC_OK) return false;
        rec_add(events, r);
        if (r->type == EVENT_CAPTURE_STOPPED) return true;
    }
}

static size_t count_type(const Rec *r, uint16_t type)
{
    size_t n = 0;
    for (size_t off = 0; off < r->len;) {
        RecordHeader h;
        memcpy(&h, r->data + off, sizeof h);
        n += h.type == type;
        off += h.size;
    }
    return n;
}

static bool closed_by_peer(IpcConn *c)
{
    const RecordHeader *r;
    for (int i = 0; i < 100; i++) {
        IpcRecStatus st = ipc_conn_recv(c, 100, &r);
        if (st == IPC_REC_EOF) return true;
        if (st == IPC_REC_BAD) return false;
    }
    return false;
}

static void test_session(const char *sock)
{
    unlink(sock);
    pid_t hp = start_helper(sock, NULL, NULL);
    IpcConn c;
    CHECK(open_session(&c, sock));
    Rec ev = {0};
    ProtoReply rep;

    /* commands before a capture */
    CHECK(simple_cmd(&c, &ev, CMD_PAUSE, 1, &rep) == BACKEND_ERR_STATE);
    CHECK(simple_cmd(&c, &ev, CMD_STOP, 2, &rep) == BACKEND_ERR_STATE);

    /* bad values: reply, connection stays */
    CHECK(launch(&c, &ev, 3, 5, CAPTURE_WAIT_STACKS, &rep) == BACKEND_ERR_INVALID);
    CHECK(launch(&c, &ev, 4, 1000, 0x80, &rep) == BACKEND_ERR_INVALID);
    {
        unsigned char buf[256];
        build_launch(buf, 5, 1000, 0);
        CmdLaunch *m = (CmdLaunch *)(void *)buf;
        m->strings[m->strings_len - 1] = 'x'; /* last string loses its NUL */
        CHECK(ipc_conn_send_blocking(&c, buf, 2000));
        CHECK(wait_reply(&c, &ev, 5, &rep) && rep.status == BACKEND_ERR_INVALID);
        build_launch(buf, 6, 1000, 0);
        m->argc = 3; /* NUL count no longer matches */
        CHECK(ipc_conn_send_blocking(&c, buf, 2000));
        CHECK(wait_reply(&c, &ev, 6, &rep) && rep.status == BACKEND_ERR_INVALID);
        build_launch(buf, 7, 1000, 0);
        memcpy(m->strings + m->strings_len - 10, "HOMEX/tmp", 9); /* env entry without '=' */
        CHECK(ipc_conn_send_blocking(&c, buf, 2000));
        CHECK(wait_reply(&c, &ev, 7, &rep) && rep.status == BACKEND_ERR_INVALID);
    }
    {
        CmdAttach a;
        memset(&a, 0, sizeof a);
        a.h.size = sizeof a;
        a.h.type = CMD_ATTACH;
        a.seq = 8;
        a.rate_hz = 1000;
        a.pid = 1; /* not the user's */
        CHECK(ipc_conn_send_blocking(&c, &a, 2000));
        CHECK(wait_reply(&c, &ev, 8, &rep) && rep.status == BACKEND_ERR_PERMISSION);
    }
    CHECK(ev.count == 0);

    /* start, pause, resume, set rate, stop */
    CHECK(launch(&c, &ev, 10, 1000, CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN, &rep) == BACKEND_OK);
    CHECK(rep.pid == FAKE_PID_TARGET);
    CHECK(launch(&c, &ev, 11, 1000, 0, &rep) == BACKEND_ERR_STATE);
    CHECK(simple_cmd(&c, &ev, CMD_PAUSE, 12, &rep) == BACKEND_OK);
    CHECK(simple_cmd(&c, &ev, CMD_RESUME, 13, &rep) == BACKEND_OK);
    {
        CmdSetRate sr;
        memset(&sr, 0, sizeof sr);
        sr.h.size = sizeof sr;
        sr.h.type = CMD_SET_RATE;
        sr.seq = 14;
        sr.rate_hz = 20000;
        CHECK(ipc_conn_send_blocking(&c, &sr, 2000));
        CHECK(wait_reply(&c, &ev, 14, &rep) && rep.status == BACKEND_ERR_INVALID);
    }
    CHECK(simple_cmd(&c, &ev, CMD_STOP, 15, &rep) == BACKEND_OK);
    CHECK(read_until_stopped(&c, &ev) && ev.len);

    CHECK(count_type(&ev, EVENT_CAPTURE_STARTED) == 1);
    CHECK(count_type(&ev, EVENT_CAPTURE_STATE) == 2);
    CHECK(count_type(&ev, EVENT_CAPTURE_STOPPED) == 1);
    CHECK(count_type(&ev, EVENT_LOST) == 0);
    if (ev.len) {
        RecordHeader h;
        memcpy(&h, ev.data, sizeof h);
        CHECK(h.type == EVENT_CAPTURE_STARTED);
        /* the last record is the stop, with reason STOP_REQUESTED */
        size_t off = 0, last = 0;
        while (off < ev.len) { RecordHeader t; memcpy(&t, ev.data + off, sizeof t); last = off; off += t.size; }
        const EventCaptureStopped *st = (const EventCaptureStopped *)(const void *)(ev.data + last);
        CHECK(st->h.type == EVENT_CAPTURE_STOPPED && st->reason == STOP_REQUESTED);
        /* times never go backwards across the data events */
        uint64_t prev = 0;
        for (off = 0; off < ev.len;) {
            RecordHeader t;
            memcpy(&t, ev.data + off, sizeof t);
            if (t.type == EVENT_SAMPLE || t.type == EVENT_CONTEXT_SWITCH || t.type == EVENT_WAKEUP) {
                uint64_t tm;
                memcpy(&tm, ev.data + off + 8, 8);
                CHECK(tm >= prev);
                prev = tm;
            }
            off += t.size;
        }
    }
    CHECK(count_type(&ev, EVENT_SAMPLE) > 0);

    /* a second capture on the same connection, run to the end by itself */
    free(ev.data);
    memset(&ev, 0, sizeof ev);
    CHECK(launch(&c, &ev, 20, 1000, CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN, &rep) == BACKEND_OK);
    CHECK(read_until_stopped(&c, &ev) && ev.len);
    if (ev.len) {
        size_t off = 0, last = 0;
        while (off < ev.len) { RecordHeader t; memcpy(&t, ev.data + off, sizeof t); last = off; off += t.size; }
        const EventCaptureStopped *st = (const EventCaptureStopped *)(const void *)(ev.data + last);
        CHECK(st->reason == STOP_TARGET_EXITED);
        CHECK(ev.count == FAKE_N_RECORDS);
        CHECK(ev.len == FAKE_N_BYTES);
    }
    free(ev.data);
    ipc_conn_close(&c);
    stop_helper(hp);
}

static void expect_rejected(const char *sock, const void *bytes, size_t len, bool hello_first, const char *what)
{
    IpcConn c;
    if (!connect_to(&c, sock)) { fprintf(stderr, "no connect: %s\n", what); failures++; return; }
    const RecordHeader *r;
    if (ipc_conn_recv(&c, 3000, &r) != IPC_REC_OK || r->type != PROTO_HELLO) { fprintf(stderr, "no hello: %s\n", what); failures++; }
    bool ok = true;
    if (hello_first) ok = send_hello(&c, PROTOCOL_VERSION);
    /* raw write: the bytes may not be a valid record */
    if (ok && len) {
        ssize_t n = write(c.fd, bytes, len);
        (void)n;
    }
    if (!closed_by_peer(&c)) { fprintf(stderr, "not closed: %s\n", what); failures++; }
    ipc_conn_close(&c);
}

static void test_malformed(const char *sock)
{
    unlink(sock);
    pid_t hp = start_helper(sock, NULL, NULL);
    /* after each rejection a fresh connection must be served */
    uint32_t w[16];

    memset(w, 0, sizeof w); w[0] = 4; w[1] = CMD_PAUSE;
    expect_rejected(sock, w, 8, true, "size below 8");
    memset(w, 0, sizeof w); w[0] = 20; w[1] = CMD_PAUSE;
    expect_rejected(sock, w, 24, true, "size not a multiple of 8");
    memset(w, 0, sizeof w); w[0] = RECORD_SIZE_MAX + 8; w[1] = CMD_PAUSE;
    expect_rejected(sock, w, 8, true, "oversized");
    memset(w, 0, sizeof w); w[0] = 0xffffff00u; w[1] = CMD_PAUSE;
    expect_rejected(sock, w, 8, true, "huge size");
    memset(w, 0, sizeof w); w[0] = 16; w[1] = CMD_PAUSE | (1u << 16);
    expect_rejected(sock, w, 16, true, "nonzero reserved");
    memset(w, 0, sizeof w); w[0] = 16; w[1] = 0x0777;
    expect_rejected(sock, w, 16, true, "unknown type");
    memset(w, 0, sizeof w); w[0] = 16; w[1] = EVENT_SAMPLE;
    expect_rejected(sock, w, 16, true, "helper-to-GUI type");
    memset(w, 0, sizeof w); w[0] = 16; w[1] = CMD_PAUSE;
    expect_rejected(sock, w, 16, false, "first record not hello");
    memset(w, 0, sizeof w); w[0] = 24; w[1] = CMD_HELLO; w[2] = PROTOCOL_MAGIC; w[3] = 2;
    expect_rejected(sock, w, 24, false, "wrong version");
    memset(w, 0, sizeof w); w[0] = 24; w[1] = CMD_HELLO; w[2] = 0x12345678; w[3] = PROTOCOL_VERSION;
    expect_rejected(sock, w, 24, false, "wrong magic");
    memset(w, 0, sizeof w); w[0] = 24; w[1] = CMD_PAUSE; /* pause with the wrong length */
    expect_rejected(sock, w, 24, true, "length not matching the type");
    memset(w, 0, sizeof w); w[0] = 24; w[1] = CMD_HELLO; w[2] = PROTOCOL_MAGIC; w[3] = PROTOCOL_VERSION;
    expect_rejected(sock, w, 24, true, "second hello");
    memset(w, 0, sizeof w); w[0] = 16; w[1] = CMD_PAUSE; w[3] = 0xdead;
    expect_rejected(sock, w, 16, true, "CmdSimple reserved");
    memset(w, 0, sizeof w); w[0] = 24; w[1] = CMD_HELLO; w[2] = PROTOCOL_MAGIC; w[3] = PROTOCOL_VERSION; w[4] = 77;
    expect_rejected(sock, w, 24, false, "hello uid nonzero");
    memset(w, 0, sizeof w); w[0] = 24; w[1] = CMD_HELLO; w[2] = PROTOCOL_MAGIC; w[3] = PROTOCOL_VERSION; w[5] = 99;
    expect_rejected(sock, w, 24, false, "hello reserved nonzero");
    {
        unsigned char buf[256];
        build_launch(buf, 1, 1000, 0);
        ((CmdLaunch *)(void *)buf)->strings_len += 8; /* disagrees with h.size */
        expect_rejected(sock, buf, ((CmdLaunch *)(void *)buf)->h.size, true, "launch strings_len mismatch");
        build_launch(buf, 1, 1000, 0);
        ((CmdLaunch *)(void *)buf)->strings_len = 0xfffffff0u;
        expect_rejected(sock, buf, ((CmdLaunch *)(void *)buf)->h.size, true, "launch strings_len huge");
    }

    /* a partial record then close, and a split header, must not wedge it */
    {
        IpcConn c;
        CHECK(open_session(&c, sock));
        ProtoReply rep;
        CHECK(simple_cmd(&c, NULL, CMD_PAUSE, 1, &rep) == BACKEND_ERR_STATE); /* still served */
        CmdSimple m;
        memset(&m, 0, sizeof m);
        m.h.size = sizeof m; m.h.type = CMD_PAUSE; m.seq = 2;
        CHECK(write(c.fd, &m, 5) == 5);
        usleep(30000);
        CHECK(write(c.fd, (const char *)&m + 5, sizeof m - 5) == (ssize_t)(sizeof m - 5));
        CHECK(wait_reply(&c, NULL, 2, &rep) && rep.status == BACKEND_ERR_STATE);
        ipc_conn_close(&c);
    }
    stop_helper(hp);
}

/* ---- a flooding backend, run inside a forked helper (HelperConfig.create) ---- */

#include <sys/socket.h>
#include "capture/backend.h"
#include "capture/fake/fake_backend.h"
#include "helper/helper.h"

#define FLOOD_POLLS    12u
#define FLOOD_PER_POLL 1000u
#define FLOOD_SAMPLES  (FLOOD_POLLS * FLOOD_PER_POLL)

typedef struct {
    Backend  base;
    unsigned polls;
    bool     fail;      /* poll fails after the flood instead of ending */
    bool     stop_sent;
    bool     stopped;
} Flood;

static BackendStatus fl_launch(Backend *b, const CaptureConfig *c, const LaunchSpec *s, uint32_t *pid)
{ (void)b; (void)c; (void)s; *pid = FAKE_PID_TARGET; return BACKEND_OK; }
static BackendStatus fl_attach(Backend *b, const CaptureConfig *c, uint32_t pid)
{ (void)b; (void)c; (void)pid; return BACKEND_ERR_UNSUPPORTED; }
static BackendStatus fl_ok(Backend *b) { (void)b; return BACKEND_OK; }
static BackendStatus fl_rate(Backend *b, uint32_t r) { (void)b; (void)r; return BACKEND_OK; }
static BackendStatus fl_stop(Backend *b) { ((Flood *)b)->stop_sent = true; return BACKEND_OK; }

static BackendStatus fl_poll(Backend *b, void *buf, size_t cap, size_t *len, uint32_t t)
{
    Flood *f = (Flood *)b;
    (void)cap; (void)t;
    *len = 0;
    if (f->stopped) return BACKEND_END;
    if (f->polls < FLOOD_POLLS && !f->stop_sent) {
        EventSample *e = buf;
        for (unsigned i = 0; i < FLOOD_PER_POLL; i++) {
            memset(&e[i], 0, sizeof e[i]);
            e[i].h.size = sizeof e[i];
            e[i].h.type = EVENT_SAMPLE;
            e[i].time_ns = 1000 + (uint64_t)f->polls * FLOOD_PER_POLL + i;
            e[i].tid = 1;
            e[i].pid = FAKE_PID_TARGET;
        }
        *len = FLOOD_PER_POLL * sizeof e[0];
        f->polls++;
        return BACKEND_OK;
    }
    if (f->fail) return BACKEND_ERR_SYSTEM;
    EventCaptureStopped s;
    memset(&s, 0, sizeof s);
    s.h.size = sizeof s;
    s.h.type = EVENT_CAPTURE_STOPPED;
    s.time_ns = 999999;
    s.reason = STOP_REQUESTED;
    memcpy(buf, &s, sizeof s);
    *len = sizeof s;
    f->stopped = true;
    return BACKEND_OK;
}
static void fl_destroy(Backend *b) { free(b); }

static const BackendOps flood_ops = { "flood", fl_launch, fl_attach, fl_ok, fl_ok, fl_rate, fl_stop, fl_poll, fl_destroy };

static int g_creates; /* in the helper child: which capture this is */
static int g_flood_fail;

static Backend *create_flood(BackendStatus *st)
{
    *st = BACKEND_OK;
    if (g_creates++ == 0) {
        Flood *f = calloc(1, sizeof *f);
        f->base.ops = &flood_ops;
        f->fail = g_flood_fail != 0;
        return &f->base;
    }
    return backend_create_fake(st); /* the second capture is the ordinary one */
}

static bool belongs_any(uint32_t pid, uint32_t uid) { (void)uid; return pid == FAKE_PID_TARGET; }

static pid_t start_inprocess_helper(const char *sock, bool fail)
{
    unlink(sock);
    pid_t p = fork();
    if (p == 0) {
        HelperConfig cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.socket_path = sock;
        cfg.uid = (uint32_t)getuid();
        cfg.gid = (uint32_t)getgid();
        cfg.queue_bytes = IPC_QUEUE_MIN;
        cfg.once = true;
        cfg.create = create_flood;
        cfg.belongs = belongs_any;
        g_flood_fail = fail;
        _exit(helper_serve(&cfg));
    }
    return p;
}

/* Back-pressure and a failing backend. The client reads nothing while the
 * backend floods 12,000 samples (672 KB) into a queue of about 257 KB. */
static void flood_run(const char *sock, bool fail)
{
    pid_t hp = start_inprocess_helper(sock, fail);
    IpcConn c;
    CHECK(connect_to(&c, sock));
    int small = 4096;
    setsockopt(c.fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof small); /* helps on Linux */
    const RecordHeader *r;
    CHECK(ipc_conn_recv(&c, 3000, &r) == IPC_REC_OK && r->type == PROTO_HELLO);
    CHECK(send_hello(&c, PROTOCOL_VERSION));
    Rec ev = {0};
    ProtoReply rep;
    CHECK(launch(&c, &ev, 1, 1000, 0, &rep) == BACKEND_OK);
    usleep(600000);
    CHECK(read_until_stopped(&c, &ev) && ev.len);

    uint64_t delivered = 0, dropped = 0;
    size_t lost_recs = 0, off = 0, last_off = 0, n = 0, msgs = 0;
    uint64_t prev_time = 0;
    bool lost_after_stop = false, stopped_seen = false;
    while (off < ev.len) {
        RecordHeader h;
        memcpy(&h, ev.data + off, sizeof h);
        if (stopped_seen) lost_after_stop = true;
        if (h.type == EVENT_SAMPLE) {
            delivered++;
            uint64_t tm;
            memcpy(&tm, ev.data + off + 8, 8);
            CHECK(tm > prev_time);
            prev_time = tm;
        } else if (h.type == EVENT_LOST) {
            const EventLost *l = (const EventLost *)(const void *)(ev.data + off);
            CHECK(l->flags == (LOST_IN_HELPER | LOST_COUNT_KNOWN));
            dropped += l->count;
            lost_recs++;
        } else if (h.type == EVENT_MESSAGE) msgs++;
        else if (h.type == EVENT_CAPTURE_STOPPED) stopped_seen = true;
        last_off = off;
        off += h.size;
        n++;
    }
    CHECK(!lost_after_stop && n);
    CHECK(lost_recs >= 1 && dropped > 0);
    CHECK(delivered + dropped == FLOOD_SAMPLES); /* every sample delivered or counted */
    const EventCaptureStopped *st = (const EventCaptureStopped *)(const void *)(ev.data + last_off);
    CHECK(st->h.type == EVENT_CAPTURE_STOPPED);
    if (fail) {
        CHECK(st->reason == STOP_ERROR && msgs == 1);
        /* the loss record comes before the message */
        size_t o = 0; bool seen_lost = false, ok_order = true;
        while (o < ev.len) {
            RecordHeader h; memcpy(&h, ev.data + o, sizeof h);
            if (h.type == EVENT_LOST) seen_lost = true;
            if (h.type == EVENT_MESSAGE && !seen_lost) ok_order = false;
            o += h.size;
        }
        CHECK(ok_order);
    } else {
        CHECK(st->reason == STOP_REQUESTED && msgs == 0);
    }
    free(ev.data);

    /* the next capture on the connection starts clean: no stale EVENT_LOST */
    memset(&ev, 0, sizeof ev);
    CHECK(launch(&c, &ev, 2, 1000, CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN, &rep) == BACKEND_OK);
    CHECK(read_until_stopped(&c, &ev) && ev.len);
    CHECK(ev.count == FAKE_N_RECORDS);
    CHECK(count_type(&ev, EVENT_LOST) == 1); /* only the backend's own */
    free(ev.data);
    ipc_conn_close(&c);
    int status;
    waitpid(hp, &status, 0);
}

static void test_backpressure(const char *sock) { flood_run(sock, false); }
static void test_backend_failure(const char *sock) { flood_run(sock, true); }

/* A second helper on a live socket path must fail, not take it over. */
static void second_must_fail(const char *sock, const char *extra)
{
    pid_t b = start_helper(sock, extra, NULL);
    int status = 0;
    CHECK(waitpid(b, &status, 0) == b);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) != 0);
}

/* A second helper on a live path must fail and leave the first serving, both
 * while the first is busy with a GUI (its backlog is full) and while a --once
 * helper waits for its GUI. */
static void test_second_helper(const char *sock)
{
    char lock[160];
    snprintf(lock, sizeof lock, "%s.lock", sock);
    unlink(sock);
    pid_t a = start_helper(sock, NULL, NULL);
    IpcConn busy, c;
    CHECK(open_session(&busy, sock)); /* the first helper now serves this GUI */
    second_must_fail(sock, NULL);
    second_must_fail(sock, "--once");
    ProtoReply rep;
    CHECK(simple_cmd(&busy, NULL, CMD_PAUSE, 1, &rep) == BACKEND_ERR_STATE); /* still ours */
    ipc_conn_close(&busy);
    CHECK(open_session(&c, sock));
    ipc_conn_close(&c);
    stop_helper(a);

    unlink(sock);
    a = start_helper(sock, "--once", NULL);
    for (int i = 0; i < 500 && access(sock, F_OK) != 0; i++) usleep(10000);
    second_must_fail(sock, NULL);
    second_must_fail(sock, "--once");
    CHECK(open_session(&c, sock)); /* the waiting --once helper is still there */
    CHECK(simple_cmd(&c, NULL, CMD_PAUSE, 1, &rep) == BACKEND_ERR_STATE);
    ipc_conn_close(&c);
    int status;
    CHECK(waitpid(a, &status, 0) == a && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    unlink(sock);
    unlink(lock);
}

int test_helper(void)
{
    char sock[128];
    snprintf(sock, sizeof sock, "/tmp/prof_test_%d.sock", (int)getpid());
    signal(SIGPIPE, SIG_IGN);
    test_session(sock);
    test_malformed(sock);
    test_backpressure(sock);
    test_backend_failure(sock);
    test_second_helper(sock);
    unlink(sock);
    return failures;
}
