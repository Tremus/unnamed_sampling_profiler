/* The POSIX channel of the transport (ipc/transport.h): a Unix-domain stream
 * socket. The socket code moved here from transport.c unchanged in behaviour
 * what is new is the IpcServer and IpcWaker shapes. */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE 1 /* getpeereid under -std=c99 */
#else
#define _GNU_SOURCE 1 /* struct ucred on Linux */
#endif

#include "ipc/transport.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include "ipc/transport_chan.h"

/* The default endpoint's directory. */
#define DEFAULT_DIR "/var/run/profiler"

struct IpcChannel {
    int fd;
    IpcServer *srv; /* the server that accepted it, NULL for a client */
};

struct IpcServer {
    int fd, lock_fd;
    bool busy; /* an accepted handle is still open */
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
};

struct IpcWaker {
    int rd, wr;
};

static IpcError err_of(int e)
{
    switch (e) {
    case EADDRINUSE:   return IPC_ERR_IN_USE;
    case EEXIST:       return IPC_ERR_EXISTS;
    case EACCES:
    case EPERM:        return IPC_ERR_DENIED;
    case ENAMETOOLONG: return IPC_ERR_BAD_ENDPOINT;
    case ENOMEM:       return IPC_ERR_NO_MEMORY;
    default:           return IPC_ERR_SYSTEM;
    }
}

static bool fill_addr(struct sockaddr_un *a, const char *path)
{
    memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    if (!path[0] || strlen(path) >= sizeof a->sun_path) return false;
    strcpy(a->sun_path, path);
    return true;
}

static void set_cloexec_nonblock(int fd, bool nonblock)
{
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (nonblock) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
}

static IpcHandle wrap(int fd, IpcServer *srv)
{
    struct IpcChannel *ch = malloc(sizeof *ch);
    if (!ch) { close(fd); return NULL; }
    ch->fd = fd;
    ch->srv = srv;
    return ch;
}

void ipc_handle_close(IpcHandle h)
{
    if (!h) return;
    if (h->fd >= 0) close(h->fd);
    if (h->srv) h->srv->busy = false;
    free(h);
}

/* ------------------------------------------------------------- endpoints */

bool ipc_default_endpoint(const OsUser *user, char *buf, size_t cap)
{
    if (cap) buf[0] = 0;
    char id[32];
    if (os_user_id_string(user, id, sizeof id) != OS_OK) return false;
    int n = snprintf(buf, cap, DEFAULT_DIR "/helper.%s.sock", id);
    if (n < 0 || (size_t)n >= cap) {
        if (cap) buf[0] = 0;
        return false;
    }
    return true;
}

/* ---------------------------------------------------------------- server */

/* A real directory owned by uid_want, not writable by group or others. */
static bool dir_ok(const char *dir, uid_t uid_want)
{
    struct stat st;
    if (lstat(dir, &st) != 0) return false;
    if (!S_ISDIR(st.st_mode) || st.st_uid != uid_want) return false;
    return (st.st_mode & (S_IWGRP | S_IWOTH)) == 0;
}

/* As root: the socket's immediate parent must be root-owned and closed. The
 * default directory is created (0755) when missing. */
static bool parent_ok(const char *path)
{
    char dir[sizeof(((struct sockaddr_un *)0)->sun_path)];
    if (strlen(path) >= sizeof dir) return false;
    strcpy(dir, path);
    char *slash = strrchr(dir, '/');
    if (!slash) strcpy(dir, ".");
    else if (slash == dir) dir[1] = 0;
    else *slash = 0;
    if (strcmp(dir, DEFAULT_DIR) == 0) {
        struct stat st;
        if (lstat(dir, &st) != 0) {
            if (errno != ENOENT || mkdir(dir, 0755) != 0) return false;
            chmod(dir, 0755);
        }
    }
    return dir_ok(dir, 0);
}

IpcError ipc_server_open(const char *endpoint, const OsUser *user, IpcServer **out)
{
    *out = NULL;
    struct sockaddr_un a;
    if (!endpoint || !fill_addr(&a, endpoint)) return IPC_ERR_BAD_ENDPOINT;
    char lock[sizeof a.sun_path + 8];
    if (snprintf(lock, sizeof lock, "%s.lock", endpoint) >= (int)sizeof lock) return IPC_ERR_BAD_ENDPOINT;
    /* As root the path is caller-chosen: only a root-owned, closed directory
     * keeps others from swapping the name between bind and chown. */
    if (geteuid() == 0 && !parent_ok(endpoint)) return IPC_ERR_DENIED;
    IpcServer *s = calloc(1, sizeof *s);
    if (!s) return IPC_ERR_NO_MEMORY;
    s->fd = s->lock_fd = -1;
    strcpy(s->path, endpoint);
    int lk = open(lock, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lk < 0) { int e = errno; free(s); return err_of(e); }
    if (flock(lk, LOCK_EX | LOCK_NB) != 0) {
        int e = errno == EWOULDBLOCK ? EADDRINUSE : errno;
        close(lk); free(s);
        return err_of(e);
    }
    struct stat st;
    if (lstat(endpoint, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) { close(lk); free(s); return IPC_ERR_EXISTS; }
        unlink(endpoint); /* nobody holds the lock: the socket is stale */
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { int e = errno; close(lk); free(s); return err_of(e); }
    set_cloexec_nonblock(fd, true);
    mode_t old = umask(0177); /* the socket is created 0600; no chmod needed */
    int r = bind(fd, (struct sockaddr *)&a, sizeof a);
    umask(old);
    if (r != 0) { int e = errno; close(fd); close(lk); free(s); return err_of(e); }
    if (geteuid() == 0 && lchown(endpoint, (uid_t)os_user_uid(user), (gid_t)-1) != 0) {
        int e = errno;
        unlink(endpoint); close(fd); close(lk); free(s);
        return err_of(e);
    }
    if (listen(fd, 1) != 0) {
        int e = errno;
        unlink(endpoint); close(fd); close(lk); free(s);
        return err_of(e);
    }
    s->fd = fd;
    s->lock_fd = lk;
    *out = s;
    return IPC_OK;
}

bool ipc_server_accept(IpcServer *s, int timeout_ms, IpcHandle *out)
{
    *out = NULL;
    if (s->busy) return false;
    struct pollfd p = { s->fd, POLLIN, 0 };
    if (poll(&p, 1, timeout_ms) <= 0) return false;
    int fd = accept(s->fd, NULL, NULL);
    if (fd < 0) return false;
    set_cloexec_nonblock(fd, false);
    *out = wrap(fd, s);
    if (!*out) return false;
    s->busy = true;
    return true;
}

void ipc_server_close(IpcServer *s)
{
    if (!s) return;
    close(s->fd);
    unlink(s->path);
    close(s->lock_fd); /* the lock file stays; the lock goes with the fd */
    free(s);
}

bool ipc_peer_is_user(IpcHandle h, const OsUser *user, OsUser *peer)
{
    if (peer) memset(peer, 0, sizeof *peer);
    if (!h || h->fd < 0) return false;
    uint32_t uid;
#ifdef __linux__
    struct ucred cr;
    socklen_t n = sizeof cr;
    if (getsockopt(h->fd, SOL_SOCKET, SO_PEERCRED, &cr, &n) != 0) return false;
    uid = (uint32_t)cr.uid;
#else
    uid_t u;
    gid_t g;
    if (getpeereid(h->fd, &u, &g) != 0) return false;
    uid = (uint32_t)u;
#endif
    /* os_user_same(user, user) is false only for a user never set: fail closed.
     * A copy of user stands for the peer (only the uid is compared). */
    if (!os_user_same(user, user) || os_user_uid(user) != uid) return false;
    if (peer) *peer = *user;
    return true;
}

/* ---------------------------------------------------------------- client */

IpcError ipc_connect(const char *endpoint, uint32_t flags, IpcHandle *out)
{
    return ipc_connect_server(endpoint, flags, 0, out);
}

IpcError ipc_connect_server(const char *endpoint, uint32_t flags, uint32_t server_pid, IpcHandle *out)
{
    (void)flags; /* POSIX: the default endpoint's directory is root-owned */
    (void)server_pid; /* a private socket's directory is mode 0700: nobody else can bind there */
    *out = NULL;
    struct sockaddr_un a;
    if (!endpoint || !fill_addr(&a, endpoint)) return IPC_ERR_BAD_ENDPOINT;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return err_of(errno);
    set_cloexec_nonblock(fd, false);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        int e = errno;
        close(fd);
        if (e == ENOENT || e == ECONNREFUSED || e == ENOTDIR || e == EAGAIN) return IPC_ERR_NO_SERVER;
        return err_of(e);
    }
    *out = wrap(fd, NULL);
    return *out ? IPC_OK : IPC_ERR_NO_MEMORY;
}

/* ------------------------------------------------------------ connection */

bool ipc_chan_prepare(IpcHandle h)
{
    set_cloexec_nonblock(h->fd, true);
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(h->fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    return true;
}

ptrdiff_t ipc_chan_read(IpcHandle h, void *buf, size_t cap)
{
    for (;;) {
        ssize_t n = read(h->fd, buf, cap);
        if (n >= 0) return (ptrdiff_t)n;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return IPC_CHAN_AGAIN;
        return 0; /* broken: as closed */
    }
}

ptrdiff_t ipc_chan_write(IpcHandle h, const void *buf, size_t n)
{
    for (;;) {
        ssize_t r;
#ifdef MSG_NOSIGNAL
        r = send(h->fd, buf, n, MSG_NOSIGNAL);
#else
        r = write(h->fd, buf, n);
#endif
        if (r > 0) return (ptrdiff_t)r;
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return IPC_CHAN_AGAIN;
        return IPC_CHAN_ERROR;
    }
}

/* Empty the waker's pipe: wakes do not count. */
static void drain(IpcWaker *w)
{
    char b[64];
    while (read(w->rd, b, sizeof b) > 0) {}
}

bool ipc_conn_wait(IpcConn *c, int timeout_ms, bool want_out, IpcWaker *waker)
{
    struct pollfd p[2];
    nfds_t n = 0;
    if (c->ch) {
        p[n].fd = c->ch->fd;
        p[n].events = POLLIN;
        if (want_out) p[n].events |= POLLOUT;
        p[n].revents = 0;
        n++;
    }
    if (waker) {
        p[n].fd = waker->rd;
        p[n].events = POLLIN;
        p[n].revents = 0;
        n++;
    }
    int r = poll(p, n, timeout_ms);
    if (r < 0) return errno == EINTR;
    if (waker && (p[n - 1].revents & POLLIN)) drain(waker);
    return true;
}

/* ----------------------------------------------------------------- waker */

IpcWaker *ipc_waker_create(void)
{
    IpcWaker *w = malloc(sizeof *w);
    if (!w) return NULL;
    int fds[2];
    if (pipe(fds) != 0) { free(w); return NULL; }
    set_cloexec_nonblock(fds[0], true);
    set_cloexec_nonblock(fds[1], true);
    w->rd = fds[0];
    w->wr = fds[1];
    return w;
}

void ipc_waker_destroy(IpcWaker *w)
{
    if (!w) return;
    close(w->rd);
    close(w->wr);
    free(w);
}

void ipc_waker_wake(IpcWaker *w)
{
    char b = 1;
    ssize_t r;
    do r = write(w->wr, &b, 1); while (r < 0 && errno == EINTR); /* full: already woken */
}

bool ipc_waker_wait(IpcWaker *w, int timeout_ms)
{
    struct pollfd p = { w->rd, POLLIN, 0 };
    int r = poll(&p, 1, timeout_ms);
    if (r <= 0 || !(p.revents & POLLIN)) return false;
    drain(w);
    return true;
}
