#include "helper/helper.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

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
     * its capture's end and kept unreaped while it may still be signalled (so
     * its pid cannot be reused): the disconnect SIGTERMs each and reaps it. One
     * that exited by itself is reaped and dropped at the next launch. */
    uint32_t  owned[OWNED_MAX];
    int       nowned;
} Client;

/* Launched targets no connection owns any more (they outlived the
 * disconnect's SIGTERM and short wait): reaped whenever they exit, never
 * signalled again. At most PENDING_MAX; beyond that a pid
 * is dropped and stays a zombie for the helper's lifetime. */
#define PENDING_MAX 64
static uint32_t g_pending[PENDING_MAX];
static int      g_npending;

static bool try_reap(uint32_t pid)
{
    int st;
    pid_t r;
    do r = waitpid((pid_t)pid, &st, WNOHANG); while (r < 0 && errno == EINTR);
    return r == (pid_t)pid || (r < 0 && errno == ECHILD);
}

static void reap_pending(void)
{
    for (int i = 0; i < g_npending;) {
        if (try_reap(g_pending[i])) g_pending[i] = g_pending[--g_npending];
        else i++;
    }
}

static void reap_later(uint32_t pid)
{
    if (pid == 0 || try_reap(pid)) return;
    if (g_npending < PENDING_MAX) g_pending[g_npending++] = pid;
}

/* Reap and drop owned targets that have exited by themselves. */
static void prune_owned(Client *cl)
{
    for (int i = 0; i < cl->nowned;) {
        if (try_reap(cl->owned[i])) cl->owned[i] = cl->owned[--cl->nowned];
        else i++;
    }
}

/* Disconnect (plan 4.6): SIGTERM every target this connection launched, each
 * still unreaped (its pid cannot have been reused), then reap them, waiting up
 * to 0.5 s in all; one still running then goes to the pending list. */
static void release_owned(Client *cl, const HelperConfig *cfg)
{
    int n = cl->nowned;
    cl->nowned = 0;
    if (!cfg->kill_target) return;
    for (int i = 0; i < n; i++) kill((pid_t)cl->owned[i], SIGTERM);
    for (int t = 0; t < 50; t++) {
        for (int i = 0; i < n;) {
            if (try_reap(cl->owned[i])) cl->owned[i] = cl->owned[--n];
            else i++;
        }
        if (n == 0) return;
        usleep(10 * 1000);
    }
    for (int i = 0; i < n; i++) reap_later(cl->owned[i]);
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

/* T5g: name the failing call of a refused launch or attach on stderr. */
static void say_start_error(const HelperConfig *cfg, const Client *cl, const char *what, int status)
{
    char why[256] = "";
    if (cfg->start_error && cl->b) cfg->start_error(cl->b, why, sizeof why);
    if (why[0]) fprintf(stderr, "profiler-helper: %s failed (status %d): %s\n", what, status, why);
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
        spec.uid = cfg->uid;
        spec.gid = cfg->gid;
        CaptureConfig cc = { m->rate_hz, m->flags };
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
            if (cfg->kill_target) {
                cl->owned[cl->nowned++] = pid; /* room checked before the launch */
            }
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
    else if (!cfg->belongs(m->pid, cfg->uid)) status = BACKEND_ERR_PERMISSION;
    else {
        BackendStatus bs;
        cl->b = cfg->create(&bs);
        if (!cl->b) status = bs ? bs : BACKEND_ERR_SYSTEM;
        else {
            CaptureConfig cc = { m->rate_hz, m->flags };
            status = cl->b->ops->attach(cl->b, &cc, m->pid);
            /* Again now that tracing runs: the pid may have been reused since
             * the first check. Nothing of the capture has been polled yet, so
             * ending it here forwards nothing. */
            if (status == BACKEND_OK && !cfg->belongs(m->pid, cfg->uid)) status = BACKEND_ERR_PERMISSION;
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
        if (m->uid != 0 || m->reserved != 0) return false;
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
         * (T4n: the GUI's Stop button). It stays unreaped in `owned` (its pid cannot be reused);
         * the next launch or the disconnect reaps it. An attached process is never signalled. */
        if (h->type == CMD_STOP && st == BACKEND_OK && cl->launched && cl->target_pid && cfg->kill_target)
            for (int i = 0; i < cl->nowned; i++)
                if (cl->owned[i] == cl->target_pid) kill((pid_t)cl->target_pid, SIGTERM);
        return send_reply(cl, m->seq, st, 0);
    }
    default: return false; /* unknown, hello again, or helper-to-GUI */
    }
}

static void serve_client(int fd, const HelperConfig *cfg)
{
    Client cl;
    memset(&cl, 0, sizeof cl);
    cl.pollbuf = malloc(RECORD_SIZE_MAX);
    if (!cl.pollbuf || !ipc_conn_init(&cl.conn, fd, cfg->queue_bytes)) {
        close(fd); /* ipc_conn_init leaves the fd to us when it fails */
        free(cl.pollbuf);
        return;
    }
    ProtoHello hello;
    memset(&hello, 0, sizeof hello);
    hello.h.size = sizeof hello;
    hello.h.type = PROTO_HELLO;
    hello.magic = PROTOCOL_MAGIC;
    hello.version = PROTOCOL_VERSION;
    hello.uid = cfg->uid;
    ipc_conn_send(&cl.conn, &hello);

    bool ok = true;
    while (ok && !(cfg->stop_flag && *cfg->stop_flag)) {
        struct pollfd p = { cl.conn.fd, POLLIN, 0 };
        if (ipc_conn_out_used(&cl.conn)) p.events |= POLLOUT;
        int r = poll(&p, 1, cl.b ? HELPER_TICK_MS : 100);
        if (r < 0 && errno != EINTR) break;
        if (r > 0 && (p.revents & (POLLIN | POLLHUP | POLLERR))) {
            ipc_conn_fill(&cl.conn);
            for (;;) {
                const RecordHeader *h;
                IpcRecStatus st = ipc_conn_next(&cl.conn, &h);
                if (st == IPC_REC_AGAIN) break;
                if (st != IPC_REC_OK || !handle_command(&cl, cfg, h)) { ok = false; break; }
            }
        }
        if (ok) ok = backend_step(&cl);
        if (ok) ok = ipc_conn_flush(&cl.conn);
    }
    finish_client(&cl, cfg);
}

int helper_serve(const HelperConfig *cfg)
{
    int lock_fd = -1;
    int lfd = ipc_listen(cfg->socket_path, cfg->uid, &lock_fd);
    if (lfd < 0) {
        fprintf(stderr, "profiler-helper: cannot listen on %s: %s\n", cfg->socket_path, strerror(errno));
        return 1;
    }
    for (;;) {
        if (cfg->stop_flag && *cfg->stop_flag) break;
        struct pollfd p = { lfd, POLLIN, 0 };
        int r = poll(&p, 1, 100);
        reap_pending();
        if (r <= 0) continue;
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) continue;
        uint32_t peer;
        if (!ipc_peer_uid(fd, &peer) || peer != cfg->uid) { close(fd); continue; }
        serve_client(fd, cfg);
        if (cfg->once) break;
    }
    close(lfd);
    unlink(cfg->socket_path);
    close(lock_fd); /* the lock file stays; the lock goes with the fd */
    return 0;
}
