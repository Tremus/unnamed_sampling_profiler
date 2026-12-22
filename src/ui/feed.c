#include "ui/feed.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/atomic.h"
#include "base/os_file.h"
#include "base/os_proc.h"
#include "base/os_thread.h"
#include "base/os_user.h"
#include "ipc/protocol.h"
#include "ipc/transport.h"

#define FEED_QUEUE 8u
#define FEED_MSG   256u

#ifdef _WIN32
#define NO_HELPER_FORMAT "No capture helper is running at %s. Run profiler-helper.exe from an elevated terminal"
#else
#define NO_HELPER_FORMAT "No capture helper is running at %s. Start it with: sudo profiler-helper"
#endif

struct Feed {
    Session  *session;
    void    (*wake)(void *user);
    void     *wake_user;
    OsThread  thread;
    bool      thread_started;
    IpcWaker *waker;        /* wakes the ingest thread's waits: a queued command, a connect, quit */

    uint32_t  state;        /* atomic FeedState */
    uint32_t  done;         /* atomic: stream ended and published */
    uint32_t  quit;         /* atomic */
    uint32_t  attempts;     /* atomic; connect requests taken by the ingest thread, written by it only */

    OsMutex   lock;         /* guards everything below */
    char      path[IPC_ENDPOINT_MAX];
    char      message[FEED_MSG];
    void     *queue[FEED_QUEUE];
    uint32_t  queued;
    bool      have_reply;
    uint32_t  reply_seq;
    int32_t   reply_status;
    bool      connect_pending; /* a connect request the thread has not taken */
    bool      launch_fake;
    uint32_t  expect_pid;      /* launch_fake: the pid of the helper we started; its server must be that process */
    uint32_t  fake_rate;

    OsProc    helper;       /* a helper this feed spawned, UI thread only */
    bool      has_helper;
    char      tmpdir[512];
    char      sock[IPC_ENDPOINT_MAX]; /* POSIX: the socket in tmpdir (removed at destroy) */
};

static void set_state(Feed *f, FeedState s)
{
    atomic_store_release_u32(&f->state, (uint32_t)s);
    if (f->wake) f->wake(f->wake_user);
}

static void set_message(Feed *f, const char *fmt, const char *arg)
{
    os_mutex_lock(&f->lock);
    snprintf(f->message, sizeof f->message, fmt, arg ? arg : "");
    os_mutex_unlock(&f->lock);
}

static bool send_hello(IpcConn *c)
{
    ProtoHello h;
    memset(&h, 0, sizeof h);
    h.h.size = sizeof h;
    h.h.type = CMD_HELLO;
    h.magic = PROTOCOL_MAGIC;
    h.version = PROTOCOL_VERSION;
    return ipc_conn_send_blocking(c, &h, 2000);
}

/* Connect and exchange hellos; retries for up to about 4 s so a helper that
 * was just spawned has time to listen. */
static bool open_conn(Feed *f, IpcConn *c, const char *path)
{
    IpcHandle ch = NULL;
    /* Only the default endpoint is held to the privileged-server rule (transport.h);
     * a private endpoint of a fake helper, or --socket, is not. */
    uint32_t flags = 0;
    char def[IPC_ENDPOINT_MAX];
    OsUser me;
    if (os_user_current(&me) == OS_OK) {
        if (ipc_default_endpoint(&me, def, sizeof def) && strcmp(def, path) == 0) flags = IPC_CONNECT_PRIVILEGED_SERVER;
        os_user_release(&me);
    }
    os_mutex_lock(&f->lock);
    bool fake = f->launch_fake;
    uint32_t want_pid = f->expect_pid;
    os_mutex_unlock(&f->lock);
    IpcError err = IPC_ERR_NO_SERVER;
    for (int i = 0; i < 400 && !atomic_load_acquire_u32(&f->quit); i++) {
        err = ipc_connect_server(path, flags, want_pid, &ch);
        if (err == IPC_OK) break;
        ch = NULL;
        /* Someone is there but is not the helper: waiting will not change that. */
#ifdef _WIN32
        if (err == IPC_ERR_NOT_PRIVILEGED || err == IPC_ERR_DENIED || err == IPC_ERR_WRONG_SERVER) break;
#else /* DENIED can be the instant between the helper's bind (root, 0600) and its chown to us */
        if (err == IPC_ERR_NOT_PRIVILEGED || err == IPC_ERR_WRONG_SERVER) break;
#endif
        session_publish(f->session); /* stay the writer while we look */
        ipc_waker_wait(f->waker, 10);
    }
    if (!ch) {
        if (err == IPC_ERR_NOT_PRIVILEGED || err == IPC_ERR_DENIED || err == IPC_ERR_WRONG_SERVER) {
            if (fake) set_message(f, "Another process serves the fake helper's endpoint %s and was refused", path);
            else set_message(f, "The process at %s is not an elevated profiler-helper and was refused", path);
        } else if (fake) set_message(f, "The synthetic helper did not start listening at %s", path);
        else set_message(f, NO_HELPER_FORMAT, path);
        return false;
    }
    if (!ipc_conn_init(c, ch, 1u << 20)) return false;
    const RecordHeader *r;
    if (ipc_conn_recv(c, 3000, &r) != IPC_REC_OK || r->type != PROTO_HELLO) {
        set_message(f, "The helper at %s did not answer", path);
        ipc_conn_close(c);
        return false;
    }
    const ProtoHello *h = (const ProtoHello *)(const void *)r;
    if (h->magic != PROTOCOL_MAGIC || h->version != PROTOCOL_VERSION) {
        set_message(f, "The helper at %s speaks another protocol version", path);
        ipc_conn_close(c);
        return false;
    }
    if (!send_hello(c)) {
        set_message(f, "Could not greet the helper at %s", path);
        ipc_conn_close(c);
        return false;
    }
    return true;
}

static size_t build_fake_launch(unsigned char *buf, size_t cap, uint32_t rate)
{
    static const char strs[] = "/bin/target\0/tmp\0target\0-x\0HOME=/tmp";
    CmdLaunch *m = (CmdLaunch *)(void *)buf;
    if (cap < sizeof *m + sizeof strs + 8) return 0;
    memset(buf, 0, sizeof *m + sizeof strs + 8);
    m->h.type = CMD_LAUNCH;
    m->seq = 1;
    m->rate_hz = rate;
    m->flags = CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN;
    m->argc = 2;
    m->envc = 1;
    m->strings_len = sizeof strs;
    memcpy(m->strings, strs, sizeof strs);
    m->h.size = (uint32_t)RECORD_PAD(sizeof(CmdLaunch) + sizeof strs);
    return m->h.size;
}

static void flush_queue(Feed *f, IpcConn *c)
{
    for (;;) {
        void *rec = NULL;
        os_mutex_lock(&f->lock);
        if (f->queued) {
            rec = f->queue[0];
            memmove(f->queue, f->queue + 1, (FEED_QUEUE - 1) * sizeof f->queue[0]);
            f->queued--;
        }
        os_mutex_unlock(&f->lock);
        if (!rec) return;
        ipc_conn_send_blocking(c, rec, 2000);
        free(rec);
    }
}

static bool send_stop(IpcConn *c)
{
    CmdSimple m;
    memset(&m, 0, sizeof m);
    m.h.size = sizeof m;
    m.h.type = CMD_STOP;
    m.seq = 0x7ffff000u;
    return ipc_conn_send_blocking(c, &m, 2000);
}

/* The thread is the session's writer for as long as the Feed lives: it serves
 * clear requests (session_publish) whether or not a helper is connected, and
 * takes a new connect request after a failed or ended connection. */
static void *ingest_main(void *arg)
{
    Feed *f = arg;
    Session *s = f->session;
    IpcConn c;
    bool open = false, stopped_seen = false, stop_sent = false, reported = false;

    while (!session_quit_requested(s) && !atomic_load_acquire_u32(&f->quit)) {
        if (!open) {
            char path[512];
            bool want;
            os_mutex_lock(&f->lock);
            want = f->connect_pending;
            f->connect_pending = false;
            snprintf(path, sizeof path, "%s", f->path);
            os_mutex_unlock(&f->lock);
            if (!want) {
                session_publish(s);
                ipc_waker_wait(f->waker, 5);
                continue;
            }
            atomic_store_release_u32(&f->attempts, atomic_load_acquire_u32(&f->attempts) + 1u);
            atomic_store_release_u32(&f->done, 0);
            set_state(f, FEED_CONNECTING);
            if (!open_conn(f, &c, path)) {
                atomic_store_release_u32(&f->done, 1);
                if (!atomic_load_acquire_u32(&f->quit)) set_state(f, FEED_NO_HELPER);
                continue;
            }
            open = true;
            stopped_seen = stop_sent = reported = false;
            set_message(f, "%s", "");
            set_state(f, FEED_CONNECTED);
            os_mutex_lock(&f->lock);
            bool launch = f->launch_fake;
            uint32_t rate = f->fake_rate;
            os_mutex_unlock(&f->lock);
            if (launch) {
                unsigned char buf[256];
                if (build_fake_launch(buf, sizeof buf, rate)) ipc_conn_send_blocking(&c, buf, 2000);
            }
            continue;
        }

        flush_queue(f, &c);
        ipc_conn_wait(&c, 10, false, f->waker);
        ipc_conn_fill(&c);
        const RecordHeader *rec;
        bool any = false;
        IpcRecStatus st;
        while ((st = ipc_conn_next(&c, &rec)) == IPC_REC_OK) {
            any = true;
            if (rec->type == PROTO_REPLY) {
                const ProtoReply *r = (const ProtoReply *)(const void *)rec;
                os_mutex_lock(&f->lock);
                f->have_reply = true;
                f->reply_seq = r->seq;
                f->reply_status = r->status;
                os_mutex_unlock(&f->lock);
                continue;
            }
            if (rec->type >= PROTO_HELLO) continue;
            if (!session_ingest(s, rec)) {
                session_stop_no_space(s);
                break;
            }
            if (rec->type == EVENT_CAPTURE_STARTED) set_state(f, FEED_CAPTURING);
            if (rec->type == EVENT_CAPTURE_STOPPED) stopped_seen = true;
        }
        session_publish(s); /* may end the capture itself when growth fails */

        /* The session ended the capture on its own (address space): the helper
         * must be told, or it keeps streaming (session.h, session_stop_no_space). */
        if (!stopped_seen && !stop_sent && atomic_load_acquire_u32(&s->stop_reason) != 0) {
            send_stop(&c);
            stop_sent = true;
        }
        if ((stopped_seen || stop_sent) && !reported) {
            reported = true;
            atomic_store_release_u32(&f->done, 1); /* everything up to the stop is published */
            set_state(f, FEED_STOPPED);
        }
        if (any && f->wake) f->wake(f->wake_user);
        if (st == IPC_REC_EOF || st == IPC_REC_BAD || c.eof) {
            if (!reported) {
                set_message(f, "%s", st == IPC_REC_BAD ? "The helper sent a malformed record"
                                                       : "The helper closed the connection");
                atomic_store_release_u32(&f->done, 1);
                set_state(f, FEED_LOST_HELPER);
            }
            ipc_conn_close(&c);
            open = false;
        }
    }
    if (open) ipc_conn_close(&c);
    atomic_store_release_u32(&f->done, 1);
    return NULL;
}

Feed *feed_create(Session *session, void (*wake)(void *user), void *user)
{
    Feed *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    f->session = session;
    f->wake = wake;
    f->wake_user = user;
    f->waker = ipc_waker_create();
    if (!f->waker || !os_mutex_init(&f->lock)) {
        ipc_waker_destroy(f->waker);
        free(f);
        return NULL;
    }
    if (!os_thread_start(&f->thread, ingest_main, f)) {
        os_mutex_destroy(&f->lock);
        ipc_waker_destroy(f->waker);
        free(f);
        return NULL;
    }
    f->thread_started = true;
    return f;
}

void feed_destroy(Feed *f)
{
    if (!f) return;
    atomic_store_release_u32(&f->quit, 1);
    session_request_quit(f->session);
    ipc_waker_wake(f->waker);
    if (f->thread_started) os_thread_join(&f->thread);
    if (f->has_helper) {
        os_proc_terminate(&f->helper); /* false when it has ended already */
        os_proc_wait(&f->helper, OS_WAIT_FOREVER, NULL);
    }
    if (f->sock[0]) {
        char p[IPC_ENDPOINT_MAX + 8];
        os_remove_file(f->sock);
        snprintf(p, sizeof p, "%s.lock", f->sock);
        os_remove_file(p);
    }
    if (f->tmpdir[0]) os_remove_dir(f->tmpdir);
    for (uint32_t i = 0; i < f->queued; i++) free(f->queue[i]);
    os_mutex_destroy(&f->lock);
    ipc_waker_destroy(f->waker);
    free(f);
}

bool feed_connect(Feed *f, const char *socket_path)
{
    if (!f || !socket_path || strlen(socket_path) >= sizeof f->path) return false;
    os_mutex_lock(&f->lock);
    snprintf(f->path, sizeof f->path, "%s", socket_path);
    f->connect_pending = true;
    os_mutex_unlock(&f->lock);
    ipc_waker_wake(f->waker);
    return true;
}

bool feed_start_fake(Feed *f, const char *helper_path, uint32_t rate_hz)
{
    if (!f || !helper_path) return false;
    /* POSIX: a socket in a private (owner-only) directory. Windows: a pipe named from 128
     * random bits; open_conn also checks that its server is the helper started below. */
    char sock[IPC_ENDPOINT_MAX];
#ifdef _WIN32
    unsigned char rnd[16];
    if (os_random_bytes(rnd, sizeof rnd) != OS_OK) return false;
    int n = snprintf(sock, sizeof sock, "\\\\.\\pipe\\profiler-fake-");
    for (size_t i = 0; i < sizeof rnd; i++) n += snprintf(sock + n, sizeof sock - (size_t)n, "%02x", rnd[i]);
#else
    if (os_temp_dir("profiler-fake-", f->tmpdir, sizeof f->tmpdir) != OS_OK) { f->tmpdir[0] = 0; return false; }
    snprintf(sock, sizeof sock, "%s/helper.sock", f->tmpdir);
    snprintf(f->sock, sizeof f->sock, "%s", sock);
#endif
    const char *argv[] = { helper_path, "--fake", "--once", "--socket", sock, NULL };
    if (os_proc_spawn(&f->helper, helper_path, argv) != OS_OK) {
        set_message(f, "Could not start the fake helper %s", helper_path);
        return false;
    }
    f->has_helper = true;
    os_mutex_lock(&f->lock);
    f->launch_fake = true;
    f->expect_pid = f->helper.pid;
    f->fake_rate = rate_hz;
    os_mutex_unlock(&f->lock);
    return feed_connect(f, sock);
}

bool feed_record_ok(const void *rec)
{
    const RecordHeader *h = rec;
    return h && h->size >= sizeof *h && h->size <= RECORD_SIZE_MAX && (h->size & 7u) == 0;
}

bool feed_send(Feed *f, const void *rec)
{
    const RecordHeader *h = rec;
    if (!f || !feed_record_ok(rec)) return false;
    void *copy = malloc(h->size);
    if (!copy) return false;
    memcpy(copy, rec, h->size);
    os_mutex_lock(&f->lock);
    bool ok = f->queued < FEED_QUEUE;
    if (ok) f->queue[f->queued++] = copy;
    os_mutex_unlock(&f->lock);
    if (!ok) free(copy);
    else ipc_waker_wake(f->waker);
    return ok;
}

bool feed_last_reply(Feed *f, uint32_t *seq, int32_t *status)
{
    os_mutex_lock(&f->lock);
    bool have = f->have_reply;
    if (have) { if (seq) *seq = f->reply_seq; if (status) *status = f->reply_status; }
    os_mutex_unlock(&f->lock);
    return have;
}

uint32_t feed_attempts(const Feed *f)
{
    return atomic_load_acquire_u32(&f->attempts);
}

FeedState feed_state(const Feed *f)
{
    return (FeedState)atomic_load_acquire_u32(&f->state);
}

void feed_message(const Feed *f, char *buf, uint32_t cap)
{
    Feed *m = (Feed *)(void *)f;
    if (!cap) return;
    os_mutex_lock(&m->lock);
    snprintf(buf, cap, "%s", f->message);
    os_mutex_unlock(&m->lock);
}

bool feed_done(const Feed *f)
{
    return atomic_load_acquire_u32(&f->done) != 0;
}
