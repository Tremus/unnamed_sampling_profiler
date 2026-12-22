#include "helper/helper.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_proc.h"
#include "base/os_thread.h"
#include "base/os_time.h"
#include "ipc/protocol.h"
#include "ipc/transport.h"

/* Room kept free for replies that non-droppable events must not use up. */
#define REPLY_RESERVE 512u

/* Launched targets one connection owns at once (live ones; exited ones are
 * dropped at each launch). A launch beyond that is refused (BACKEND_ERR_STATE). */
#define OWNED_MAX 16

/* A record that is never dropped must fit an empty queue with an EVENT_LOST
 * before it and the reply reserve left over, or the helper would stall. */
typedef char helper_assert_queue_min[IPC_QUEUE_MIN >= RECORD_SIZE_MAX + sizeof(EventLost) + REPLY_RESERVE ? 1 : -1];

typedef struct {
    IpcConn   conn;
    const OsUser *user; /* the connection's (ipc_peer_is_user): launch identity, belongs */
    bool      hello_done;
    Backend  *b;
    bool      launched;
    uint32_t  target_pid;
    uint8_t  *pollbuf;
    size_t    pend_off, pend_len; /* polled records not yet queued */
    uint64_t  dropped, dropped_time;
    uint64_t  last_time; /* time_ns of the last record polled, for synthesized events */
    bool      stopped; /* EVENT_CAPTURE_STOPPED is queued: the capture is over */
    /* Every target this connection launched (kill_target only), owned past
     * its capture's end so its pid cannot be reused while it may still be
     * ended: an unreaped child on POSIX, an open handle on Windows. The
     * disconnect ends each and waits for it. One that exited by itself is
     * dropped at the next launch. */
    OsProc    owned[OWNED_MAX];
    int       nowned;
} Client;

/* POSIX: launched targets no connection owns any more (they outlived the
 * disconnect's SIGTERM and short wait): reaped whenever they exit, never
 * signalled again. At most PENDING_MAX; beyond that a pid is dropped and
 * stays a zombie for the helper's lifetime. Windows has no pending list: a
 * handle needs no reaping and is closed (os_proc_release). */
#define PENDING_MAX 64
static OsProc g_pending[PENDING_MAX];
static int    g_npending;

/* Has p ended? EXITED (reaped, handle closed) or GONE both count. */
static bool proc_done(OsProc *p)
{
    return os_proc_wait(p, 0, NULL) != OS_PROC_RUNNING;
}

static void reap_pending(void)
{
    for (int i = 0; i < g_npending;) {
        if (proc_done(&g_pending[i])) g_pending[i] = g_pending[--g_npending];
        else i++;
    }
}

static void reap_later(OsProc *p)
{
#ifdef _WIN32
    os_proc_release(p); /* still running: let it go */
#else
    if (proc_done(p)) return;
    if (g_npending < PENDING_MAX) g_pending[g_npending++] = *p;
#endif
}

/* Drop owned targets that have exited by themselves (reaped). */
static void prune_owned(Client *cl)
{
    for (int i = 0; i < cl->nowned;) {
        if (proc_done(&cl->owned[i])) cl->owned[i] = cl->owned[--cl->nowned];
        else i++;
    }
}

/* Disconnect: end every target this connection launched, each
 * still owned (its pid cannot have been reused): SIGTERM on POSIX,
 * TerminateProcess on Windows. Then wait for them, up to 0.5 s in all; one
 * still running then goes to the pending list (POSIX) or is let go
 * (Windows). Returns how many were still running. */
static int release_owned(Client *cl, const HelperConfig *cfg)
{
    int n = cl->nowned;
    cl->nowned = 0;
    if (!cfg->kill_target) {
        for (int i = 0; i < n; i++) os_proc_release(&cl->owned[i]);
        return 0;
    }
    for (int i = 0; i < n; i++) os_proc_terminate(&cl->owned[i]);
    for (int t = 0; t < 50; t++) {
        for (int i = 0; i < n;) {
            if (proc_done(&cl->owned[i])) cl->owned[i] = cl->owned[--n];
            else i++;
        }
        if (n == 0) return 0;
        os_sleep_ms(10);
    }
    for (int i = 0; i < n; i++) reap_later(&cl->owned[i]);
    return n;
}

static bool droppable(uint16_t type)
{
    return type == EVENT_SAMPLE || type == EVENT_CONTEXT_SWITCH || type == EVENT_WAKEUP;
}

static bool send_reply(Client *cl, uint32_t seq, int status, uint32_t pid)
{
    ProtoReply r;
    memset(&r, 0, sizeof r);
    r.h.size = sizeof r;
    r.h.type = PROTO_REPLY;
    r.seq = seq;
    r.status = status;
    r.pid = pid;
    return ipc_conn_send(&cl->conn, &r);
}

/* 0: queued or dropped; 1: no room yet. */
static int queue_event(Client *cl, const RecordHeader *h)
{
    IpcConn *c = &cl->conn;
    size_t cap = c->out_cap, used = ipc_conn_out_used(c), freeb = ipc_conn_out_free(c);
    size_t need = h->size + (cl->dropped ? sizeof(EventLost) : 0);
    if (droppable(h->type)) {
        size_t limit = cl->dropped ? cap / 2 : cap / 4 * 3;
        if (used > limit || freeb < need + REPLY_RESERVE) {
            cl->dropped++;
            if (h->size >= 16) memcpy(&cl->dropped_time, (const uint8_t *)h + 8, 8);
            return 0;
        }
    } else if (freeb < need + REPLY_RESERVE) {
        return 1;
    }
    if (cl->dropped) {
        EventLost l;
        memset(&l, 0, sizeof l);
        l.h.size = sizeof l;
        l.h.type = EVENT_LOST;
        l.time_ns = cl->dropped_time;
        l.count = cl->dropped;
        l.cpu = UINT32_MAX;
        l.flags = LOST_COUNT_KNOWN | LOST_IN_HELPER;
        ipc_conn_send(c, &l);
        cl->dropped = 0;
    }
    ipc_conn_send(c, h);
    return 0;
}

/* False when the backend produced a malformed record. */
static bool process_pending(Client *cl)
{
    while (cl->pend_off < cl->pend_len) {
        RecordHeader h;
        size_t left = cl->pend_len - cl->pend_off;
        if (left < sizeof h) return false;
        memcpy(&h, cl->pollbuf + cl->pend_off, sizeof h);
        if (h.size < sizeof h || (h.size & (RECORD_ALIGN - 1u)) || h.size > left) return false;
        if (queue_event(cl, (const RecordHeader *)(const void *)(cl->pollbuf + cl->pend_off))) return true;
        if (h.size >= 16) memcpy(&cl->last_time, cl->pollbuf + cl->pend_off + 8, 8);
        if (h.type == EVENT_CAPTURE_STOPPED) cl->stopped = true;
        cl->pend_off += h.size;
    }
    cl->pend_off = cl->pend_len = 0;
    return true;
}

static void end_capture(Client *cl)
{
    if (cl->b) cl->b->ops->destroy(cl->b);
    cl->b = NULL;
    cl->launched = false;
    cl->target_pid = 0;
    cl->pend_off = cl->pend_len = 0;
    cl->stopped = false;
    cl->dropped = 0;
    cl->dropped_time = 0;
    cl->last_time = 0;
}

/* The backend failed: tell the GUI (EVENT_MESSAGE, then EVENT_CAPTURE_STOPPED
 * with STOP_ERROR, after any pending EVENT_LOST) and free it. The records wait
 * in pollbuf like any polled ones; the capture is over once they are queued. */
static bool fail_capture(Client *cl, int status)
{
    static const char text[] = "the capture backend failed";
    cl->b->ops->destroy(cl->b);
    cl->b = NULL;
    uint8_t *p = cl->pollbuf;
    EventMessage m;
    memset(&m, 0, sizeof m);
    m.h.size = (uint32_t)RECORD_PAD(sizeof m + sizeof text - 1);
    m.h.type = EVENT_MESSAGE;
    uint64_t t = cl->last_time > cl->dropped_time ? cl->last_time : cl->dropped_time;
    m.time_ns = t; /* not before the EVENT_LOST that goes out ahead of it */
    m.severity = SEVERITY_ERROR;
    m.code = MESSAGE_GENERIC;
    m.text_len = sizeof text - 1;
    (void)status;
    memset(p, 0, m.h.size);
    memcpy(p, &m, sizeof m);
    memcpy(p + sizeof m, text, sizeof text - 1);
    EventCaptureStopped s;
    memset(&s, 0, sizeof s);
    s.h.size = sizeof s;
    s.h.type = EVENT_CAPTURE_STOPPED;
    s.time_ns = t;
    s.reason = STOP_ERROR;
    memcpy(p + m.h.size, &s, sizeof s);
    cl->pend_off = 0;
    cl->pend_len = m.h.size + sizeof s;
    return true;
}

static bool backend_step(Client *cl)
{
    if (g_npending) reap_pending(); /* every loop tick */
    if (cl->pend_off < cl->pend_len) {
        if (!process_pending(cl)) return false;
        if (cl->pend_off < cl->pend_len) return true; /* still blocked */
        if (cl->stopped) end_capture(cl);
        return true;
    }
    if (!cl->b) return true;
    size_t len = 0;
    BackendStatus st = cl->b->ops->poll(cl->b, cl->pollbuf, RECORD_SIZE_MAX, &len, 0);
    if (st == BACKEND_END) { end_capture(cl); return true; }
    if (st != BACKEND_OK) {
        fail_capture(cl, st);
    } else {
        cl->pend_off = 0;
        cl->pend_len = len;
    }
    if (!process_pending(cl)) return false;
    if (cl->stopped && cl->pend_off == cl->pend_len) end_capture(cl);
    return true;
}

static void finish_client(Client *cl, const HelperConfig *cfg)
{
    if (cl->b) {
        cl->b->ops->stop(cl->b);
        uint8_t *buf = cl->pollbuf;
        for (int i = 0; i < 1000; i++) {
            size_t len = 0;
            if (cl->b->ops->poll(cl->b, buf, RECORD_SIZE_MAX, &len, 0) != BACKEND_OK) break;
        }
        end_capture(cl);
    }
    /* Whether or not its capture already ended (a GUI stops first, then
     * disconnects), the launched target goes with the GUI. */
    release_owned(cl, cfg);
    free(cl->pollbuf);
    cl->pollbuf = NULL;
    ipc_conn_close(&cl->conn);
}

/* A capture is busy while its backend lives or while its last records (a
 * synthesized failure stop, say) still wait to be queued: a new one must not
 * start in between, its reply and events would mix with the old stop. */
static bool capture_busy(const Client *cl)
{
    return cl->b || cl->pend_off < cl->pend_len;
}

static bool valid_rate_flags(uint32_t rate, uint32_t flags)
{
    return rate >= RATE_HZ_MIN && rate <= RATE_HZ_MAX && (flags & ~(uint32_t)CAPTURE_FLAGS_ALL) == 0;
}

/* Name the failing call of a refused launch or attach on stderr. */
static void say_start_error(const HelperConfig *cfg, const Client *cl, const char *what, int status)
{
    char why[256] = "";
    if (cfg->start_error && cl->b) cfg->start_error(cl->b, why, sizeof why);
    if (why[0]) fprintf(stderr, "profiler-helper: %s failed (status %d): %s\n", what, status, why);
}

/* Own the target b just launched (kill_target). */
static void take_target(Client *cl, const HelperConfig *cfg, uint32_t pid)
{
    OsProc p;
    bool ok;
    if (cfg->target_proc) ok = cfg->target_proc(cl->b, pid, &p);
#ifdef _WIN32
    else ok = false; /* a bare pid is never opened here: it may have been reused */
#else
    else ok = os_proc_adopt(pid, &p) == OS_OK;
#endif
    if (ok) cl->owned[cl->nowned++] = p;
    else fprintf(stderr, "profiler-helper: target %u is not owned; it will not be ended with the GUI\n", pid);
}

static bool handle_launch(Client *cl, const HelperConfig *cfg, const RecordHeader *h)
{
    const CmdLaunch *m = (const CmdLaunch *)(const void *)h;
    if (h->size < sizeof *m) return false;
    if (m->strings_len > RECORD_SIZE_MAX || RECORD_PAD((size_t)sizeof *m + m->strings_len) != h->size)
        return false;
    int status = BACKEND_ERR_INVALID;
    const char **vec = NULL;
    uint32_t pid = 0;
    if (!valid_rate_flags(m->rate_hz, m->flags) || m->argc < 1 || m->argc > LAUNCH_ARGS_MAX ||
        m->envc > LAUNCH_ENV_MAX || m->strings_len == 0 || m->strings[m->strings_len - 1] != 0)
        goto reply;
    size_t want = 2u + m->argc + m->envc, nuls = 0;
    for (uint32_t i = 0; i < m->strings_len; i++) nuls += m->strings[i] == 0;
    if (nuls != want) goto reply;
    vec = malloc((want + 2) * sizeof *vec); /* path, cwd, argv.., NULL, envp.., NULL */
    if (!vec) { status = BACKEND_ERR_SYSTEM; goto reply; }
    {
        const char *s = m->strings;
        size_t k = 0;
        for (size_t i = 0; i < want; i++) {
            size_t n = strlen(s);
            if (i < 2 && (n == 0 || n > PATH_LEN_MAX)) goto reply;
            if (i >= 2u + m->argc && !memchr(s, '=', n)) goto reply;
            if (i == 2u + m->argc) vec[k++] = NULL; /* ends argv */
            vec[k++] = s;
            s += n + 1;
        }
        if (m->envc == 0) vec[k++] = NULL; /* ends argv */
        vec[k++] = NULL;                   /* ends envp */
        LaunchSpec spec;
        memset(&spec, 0, sizeof spec);
        spec.path = vec[0];
        spec.cwd = vec[1];
        spec.argv = &vec[2];
        spec.envp = (const char *const *)&vec[2 + m->argc + 1];
        spec.user = cl->user;
        CaptureConfig cc = { m->rate_hz, m->flags, cl->user };
        if (capture_busy(cl)) { status = BACKEND_ERR_STATE; goto reply; }
        if (cfg->kill_target) {
            prune_owned(cl);
            if (cl->nowned >= OWNED_MAX) { status = BACKEND_ERR_STATE; goto reply; } /* too many still running */
        }
        BackendStatus bs;
        cl->b = cfg->create(&bs);
        if (!cl->b) { status = bs ? bs : BACKEND_ERR_SYSTEM; goto reply; }
        status = cl->b->ops->launch(cl->b, &cc, &spec, &pid);
        if (status != BACKEND_OK) {
            pid = 0;
            say_start_error(cfg, cl, "launch", status);
            end_capture(cl);
        }
        else {
            cl->launched = true;
            cl->target_pid = pid;
            if (cfg->kill_target) take_target(cl, cfg, pid); /* room checked before the launch */
        }
    }
reply:
    free(vec);
    return send_reply(cl, m->seq, status, pid);
}

static bool handle_attach(Client *cl, const HelperConfig *cfg, const RecordHeader *h)
{
    const CmdAttach *m = (const CmdAttach *)(const void *)h;
    if (h->size != sizeof *m) return false;
    int status;
    if (!valid_rate_flags(m->rate_hz, m->flags) || m->pid == 0) status = BACKEND_ERR_INVALID;
    else if (capture_busy(cl)) status = BACKEND_ERR_STATE;
    else if (!cfg->belongs(m->pid, cl->user)) status = BACKEND_ERR_PERMISSION;
    else {
        BackendStatus bs;
        cl->b = cfg->create(&bs);
        if (!cl->b) status = bs ? bs : BACKEND_ERR_SYSTEM;
        else {
            CaptureConfig cc = { m->rate_hz, m->flags, cl->user };
            status = cl->b->ops->attach(cl->b, &cc, m->pid);
            /* Again now that tracing runs: the pid may have been reused since
             * the first check. Nothing of the capture has been polled yet, so
             * ending it here forwards nothing. */
            if (status == BACKEND_OK && !cfg->belongs(m->pid, cl->user)) status = BACKEND_ERR_PERMISSION;
            if (status != BACKEND_OK) {
                say_start_error(cfg, cl, "attach", status);
                end_capture(cl);
            } else { cl->launched = false; cl->target_pid = m->pid; }
        }
    }
    return send_reply(cl, m->seq, status, status == BACKEND_OK ? m->pid : 0);
}

/* False closes the connection. */
static bool handle_command(Client *cl, const HelperConfig *cfg, const RecordHeader *h)
{
    if (!cl->hello_done) {
        const ProtoHello *m = (const ProtoHello *)(const void *)h;
        if (h->type != CMD_HELLO || h->size != sizeof *m) return false;
        if (m->magic != PROTOCOL_MAGIC || m->version != PROTOCOL_VERSION) return false;
        if (m->reserved[0] != 0 || m->reserved[1] != 0) return false;
        cl->hello_done = true;
        return true;
    }
    switch (h->type) {
    case CMD_LAUNCH: return handle_launch(cl, cfg, h);
    case CMD_ATTACH: return handle_attach(cl, cfg, h);
    case CMD_SET_RATE: {
        const CmdSetRate *m = (const CmdSetRate *)(const void *)h;
        if (h->size != sizeof *m) return false;
        int st = !cl->b ? BACKEND_ERR_STATE
               : !valid_rate_flags(m->rate_hz, 0) ? BACKEND_ERR_INVALID
               : cl->b->ops->set_rate(cl->b, m->rate_hz);
        return send_reply(cl, m->seq, st, 0);
    }
    case CMD_PAUSE:
    case CMD_RESUME:
    case CMD_STOP: {
        const CmdSimple *m = (const CmdSimple *)(const void *)h;
        if (h->size != sizeof *m || m->reserved != 0) return false;
        int st = BACKEND_ERR_STATE;
        if (cl->b)
            st = h->type == CMD_PAUSE ? cl->b->ops->pause(cl->b)
               : h->type == CMD_RESUME ? cl->b->ops->resume(cl->b)
               : cl->b->ops->stop(cl->b);
        /* Stop ends the capture and, for a target this connection launched, the target too
         * (the GUI's Stop button; SIGTERM, TerminateProcess on Windows). It stays in `owned`
         * (unreaped, or its handle open: its pid cannot be reused); the next launch or the
         * disconnect drops it. An attached process is never ended. */
        if (h->type == CMD_STOP && st == BACKEND_OK && cl->launched && cl->target_pid && cfg->kill_target)
            for (int i = 0; i < cl->nowned; i++)
                if (cl->owned[i].pid == cl->target_pid) os_proc_terminate(&cl->owned[i]);
        return send_reply(cl, m->seq, st, 0);
    }
    default: return false; /* unknown, hello again, or helper-to-GUI */
    }
}

/* Serve one GUI on h (taken over, closed before return); user is the
 * connection's, from the peer check. The connection's I/O stays on this
 * thread (Windows cancels overlapped I/O of a thread that exits). */
static void serve_client(IpcHandle h, const OsUser *user, const HelperConfig *cfg)
{
    Client cl;
    memset(&cl, 0, sizeof cl);
    cl.user = user;
    cl.pollbuf = malloc(RECORD_SIZE_MAX);
    if (!cl.pollbuf) {
        ipc_handle_close(h);
        return;
    }
    if (!ipc_conn_init(&cl.conn, h, cfg->queue_bytes)) { /* h is closed too */
        free(cl.pollbuf);
        return;
    }
    ProtoHello hello;
    memset(&hello, 0, sizeof hello); /* reserved words zero */
    hello.h.size = sizeof hello;
    hello.h.type = PROTO_HELLO;
    hello.magic = PROTOCOL_MAGIC;
    hello.version = PROTOCOL_VERSION;
    ipc_conn_send(&cl.conn, &hello);

    bool ok = true;
    while (ok && !(cfg->stop_flag && *cfg->stop_flag)) {
        if (!ipc_conn_wait(&cl.conn, cl.b ? HELPER_TICK_MS : 100, ipc_conn_out_used(&cl.conn) != 0, NULL)) break;
        ipc_conn_fill(&cl.conn); /* never blocks; the wait says nothing about which side woke it */
        for (;;) {
            const RecordHeader *rec;
            IpcRecStatus st = ipc_conn_next(&cl.conn, &rec);
            if (st == IPC_REC_AGAIN) break;
            if (st != IPC_REC_OK || !handle_command(&cl, cfg, rec)) { ok = false; break; }
        }
        if (ok) ok = backend_step(&cl);
        if (ok) ok = ipc_conn_flush(&cl.conn);
    }
    finish_client(&cl, cfg);
}

int helper_serve(const HelperConfig *cfg)
{
    IpcServer *srv = NULL;
    IpcError e = ipc_server_open(cfg->endpoint, cfg->user, &srv);
    if (e != IPC_OK) {
        fprintf(stderr, "profiler-helper: cannot listen on %s: %s\n", cfg->endpoint, ipc_error_string(e));
        return 1;
    }
    for (;;) {
        if (cfg->stop_flag && *cfg->stop_flag) break;
        /* Every handle accepted below is closed before the next accept, so
         * accept never sees its instance busy; a failed accept that returns
         * at once (a client that came and went) is not retried in a spin. */
        uint64_t t0 = os_mono_ms();
        IpcHandle h = NULL;
        bool got = ipc_server_accept(srv, 100, &h);
        reap_pending();
        if (!got) {
            if (os_mono_ms() - t0 < 5) os_sleep_ms(10);
            continue;
        }
        OsUser peer;
        if (!ipc_peer_is_user(h, cfg->user, &peer)) { ipc_handle_close(h); continue; }
        serve_client(h, &peer, cfg);
        os_user_release(&peer); /* Windows: the GUI's process handle */
        if (cfg->once) break;
    }
    ipc_server_close(srv); /* after the accepted handle: serve_client closed it */
    return 0;
}
