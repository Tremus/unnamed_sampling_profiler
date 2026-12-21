#include "ui/feed.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "base/atomic.h"
#include "ipc/protocol.h"
#include "ipc/transport.h"

#define FEED_QUEUE 8u
#define FEED_MSG   256u

extern char **environ;

struct Feed {
    Session  *session;
    void    (*wake)(void *user);
    void     *wake_user;
    pthread_t thread;
    bool      thread_started;

    uint32_t  state;        /* atomic FeedState */
    uint32_t  done;         /* atomic: stream ended and published */
    uint32_t  quit;         /* atomic */

    pthread_mutex_t lock;   /* guards everything below */
    char      path[512];
    char      message[FEED_MSG];
    void     *queue[FEED_QUEUE];
    uint32_t  queued;
    bool      have_reply;
    uint32_t  reply_seq;
    int32_t   reply_status;
    bool      connect_pending; /* a connect request the thread has not taken */
    bool      launch_fake;
    uint32_t  fake_rate;

    pid_t     helper_pid;   /* a helper this feed spawned, UI thread only */
    char      tmpdir[512];
};

static void set_state(Feed *f, FeedState s)
{
    atomic_store_release_u32(&f->state, (uint32_t)s);
    if (f->wake) f->wake(f->wake_user);
}

static void set_message(Feed *f, const char *fmt, const char *arg)
{
    pthread_mutex_lock(&f->lock);
    snprintf(f->message, sizeof f->message, fmt, arg ? arg : "");
    pthread_mutex_unlock(&f->lock);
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
    int fd = -1;
    for (int i = 0; i < 400 && !atomic_load_acquire_u32(&f->quit); i++) {
        fd = ipc_connect(path);
        if (fd >= 0) break;
        session_publish(f->session); /* stay the writer while we look */
        usleep(10000);
    }
    if (fd < 0) {
        pthread_mutex_lock(&f->lock);
        bool fake = f->launch_fake;
        pthread_mutex_unlock(&f->lock);
        if (fake) set_message(f, "The synthetic helper did not start listening at %s", path);
        else set_message(f, "No capture helper is running at %s. Start it with: sudo profiler-helper", path);
        return false;
    }
    if (!ipc_conn_init(c, fd, 1u << 20)) return false;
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
        pthread_mutex_lock(&f->lock);
        if (f->queued) {
            rec = f->queue[0];
            memmove(f->queue, f->queue + 1, (FEED_QUEUE - 1) * sizeof f->queue[0]);
            f->queued--;
        }
        pthread_mutex_unlock(&f->lock);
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
            pthread_mutex_lock(&f->lock);
            want = f->connect_pending;
            f->connect_pending = false;
            snprintf(path, sizeof path, "%s", f->path);
            pthread_mutex_unlock(&f->lock);
            if (!want) {
                session_publish(s);
                usleep(5000);
                continue;
            }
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
            pthread_mutex_lock(&f->lock);
            bool launch = f->launch_fake;
            uint32_t rate = f->fake_rate;
            pthread_mutex_unlock(&f->lock);
            if (launch) {
                unsigned char buf[256];
                if (build_fake_launch(buf, sizeof buf, rate)) ipc_conn_send_blocking(&c, buf, 2000);
            }
            continue;
        }

        flush_queue(f, &c);
        ipc_conn_wait(&c, 10, false);
        ipc_conn_fill(&c);
        const RecordHeader *rec;
        bool any = false;
        IpcRecStatus st;
        while ((st = ipc_conn_next(&c, &rec)) == IPC_REC_OK) {
            any = true;
            if (rec->type == PROTO_REPLY) {
                const ProtoReply *r = (const ProtoReply *)(const void *)rec;
                pthread_mutex_lock(&f->lock);
                f->have_reply = true;
                f->reply_seq = r->seq;
                f->reply_status = r->status;
                pthread_mutex_unlock(&f->lock);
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
    pthread_mutex_init(&f->lock, NULL);
    if (pthread_create(&f->thread, NULL, ingest_main, f) != 0) {
        pthread_mutex_destroy(&f->lock);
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
    if (f->thread_started) pthread_join(f->thread, NULL);
    if (f->helper_pid > 0) {
        kill(f->helper_pid, SIGTERM);
        int st;
        waitpid(f->helper_pid, &st, 0);
    }
    if (f->tmpdir[0]) {
        char p[600];
        snprintf(p, sizeof p, "%s/helper.sock", f->tmpdir);
        unlink(p);
        snprintf(p, sizeof p, "%s/helper.sock.lock", f->tmpdir);
        unlink(p);
        rmdir(f->tmpdir);
    }
    for (uint32_t i = 0; i < f->queued; i++) free(f->queue[i]);
    pthread_mutex_destroy(&f->lock);
    free(f);
}

bool feed_connect(Feed *f, const char *socket_path)
{
    if (!f || !socket_path || strlen(socket_path) >= sizeof f->path) return false;
    pthread_mutex_lock(&f->lock);
    snprintf(f->path, sizeof f->path, "%s", socket_path);
    f->connect_pending = true;
    pthread_mutex_unlock(&f->lock);
    return true;
}

bool feed_start_fake(Feed *f, const char *helper_path, uint32_t rate_hz)
{
    if (!f || !helper_path) return false;
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    snprintf(f->tmpdir, sizeof f->tmpdir, "%s/profiler-fake-XXXXXX", tmp);
    if (!mkdtemp(f->tmpdir)) { f->tmpdir[0] = 0; return false; }
    char sock[600];
    snprintf(sock, sizeof sock, "%s/helper.sock", f->tmpdir);
    char *argv[] = { (char *)helper_path, (char *)"--fake", (char *)"--once", (char *)"--socket", sock, NULL };
    int err = posix_spawnp(&f->helper_pid, helper_path, NULL, NULL, argv, environ);
    if (err != 0) {
        f->helper_pid = 0;
        set_message(f, "Could not start the fake helper %s", helper_path);
        return false;
    }
    pthread_mutex_lock(&f->lock);
    f->launch_fake = true;
    f->fake_rate = rate_hz;
    pthread_mutex_unlock(&f->lock);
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
    pthread_mutex_lock(&f->lock);
    bool ok = f->queued < FEED_QUEUE;
    if (ok) f->queue[f->queued++] = copy;
    pthread_mutex_unlock(&f->lock);
    if (!ok) free(copy);
    return ok;
}

bool feed_last_reply(Feed *f, uint32_t *seq, int32_t *status)
{
    pthread_mutex_lock(&f->lock);
    bool have = f->have_reply;
    if (have) { if (seq) *seq = f->reply_seq; if (status) *status = f->reply_status; }
    pthread_mutex_unlock(&f->lock);
    return have;
}

FeedState feed_state(const Feed *f)
{
    return (FeedState)atomic_load_acquire_u32(&f->state);
}

void feed_message(const Feed *f, char *buf, uint32_t cap)
{
    Feed *m = (Feed *)(void *)f;
    if (!cap) return;
    pthread_mutex_lock(&m->lock);
    snprintf(buf, cap, "%s", f->message);
    pthread_mutex_unlock(&m->lock);
}

bool feed_done(const Feed *f)
{
    return atomic_load_acquire_u32(&f->done) != 0;
}
