#define _GNU_SOURCE 1 /* struct ucred on Linux */
#define _DARWIN_C_SOURCE 1 /* getpeereid on macOS under -std=c99 */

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

#define IN_CAP (2u * RECORD_SIZE_MAX)

static bool fill_addr(struct sockaddr_un *a, const char *path)
{
    memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    if (strlen(path) >= sizeof a->sun_path) return false;
    strcpy(a->sun_path, path);
    return true;
}

static void set_cloexec_nonblock(int fd, bool nonblock)
{
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (nonblock) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
}

/* A real directory owned by uid_want, not writable by group or others. */
static bool dir_ok(const char *dir, uid_t uid_want)
{
    struct stat st;
    if (lstat(dir, &st) != 0) return false;
    if (!S_ISDIR(st.st_mode) || st.st_uid != uid_want) return false;
    return (st.st_mode & (S_IWGRP | S_IWOTH)) == 0;
}

static bool parent_ok(const char *path)
{
    char dir[sizeof(((struct sockaddr_un *)0)->sun_path)];
    if (strlen(path) >= sizeof dir) return false;
    strcpy(dir, path);
    char *slash = strrchr(dir, '/');
    if (!slash) strcpy(dir, ".");
    else if (slash == dir) dir[1] = 0;
    else *slash = 0;
    return dir_ok(dir, 0);
}

int ipc_listen(const char *path, uint32_t owner_uid, int *lock_fd)
{
    struct sockaddr_un a;
    *lock_fd = -1;
    if (!fill_addr(&a, path)) return -1;
    char lock[sizeof a.sun_path + 8];
    if (snprintf(lock, sizeof lock, "%s.lock", path) >= (int)sizeof lock) { errno = ENAMETOOLONG; return -1; }
    /* As root the path is caller-chosen: only a root-owned, closed directory
     * keeps others from swapping the name between bind and chown. */
    if (geteuid() == 0 && !parent_ok(path)) { errno = EACCES; return -1; }
    int lk = open(lock, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lk < 0) return -1;
    if (flock(lk, LOCK_EX | LOCK_NB) != 0) {
        int e = errno == EWOULDBLOCK ? EADDRINUSE : errno;
        close(lk); errno = e; return -1;
    }
    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) { close(lk); errno = EEXIST; return -1; }
        unlink(path); /* nobody holds the lock: the socket is stale */
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { close(lk); return -1; }
    set_cloexec_nonblock(fd, true);
    mode_t old = umask(0177); /* the socket is created 0600; no chmod needed */
    int r = bind(fd, (struct sockaddr *)&a, sizeof a);
    umask(old);
    if (r != 0) { close(fd); close(lk); return -1; }
    if (geteuid() == 0 && lchown(path, (uid_t)owner_uid, (gid_t)-1) != 0) {
        unlink(path); close(fd); close(lk); return -1;
    }
    if (listen(fd, 1) != 0) { unlink(path); close(fd); close(lk); return -1; }
    *lock_fd = lk;
    return fd;
}

bool ipc_prepare_dir(const char *dir)
{
    struct stat st;
    if (lstat(dir, &st) != 0) {
        if (errno != ENOENT || mkdir(dir, 0755) != 0) return false;
        chmod(dir, 0755);
        if (lstat(dir, &st) != 0) return false;
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid()) return false;
    if (st.st_mode & (S_IWGRP | S_IWOTH)) return false;
    return true;
}

int ipc_connect(const char *path)
{
    struct sockaddr_un a;
    if (!fill_addr(&a, path)) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) { close(fd); return -1; }
    return fd;
}

bool ipc_peer_uid(int fd, uint32_t *uid)
{
#ifdef __linux__
    struct ucred cr;
    socklen_t n = sizeof cr;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &n) != 0) return false;
    *uid = (uint32_t)cr.uid;
    return true;
#else
    uid_t u;
    gid_t g;
    if (getpeereid(fd, &u, &g) != 0) return false;
    *uid = (uint32_t)u;
    return true;
#endif
}

bool ipc_conn_init(IpcConn *c, int fd, size_t out_cap)
{
    memset(c, 0, sizeof *c);
    c->fd = fd;
    if (out_cap < IPC_QUEUE_MIN) out_cap = IPC_QUEUE_MIN;
    c->in = malloc(IN_CAP);
    c->out = malloc(out_cap);
    if (!c->in || !c->out) { free(c->in); free(c->out); memset(c, 0, sizeof *c); c->fd = -1; return false; }
    c->out_cap = out_cap;
    set_cloexec_nonblock(fd, true);
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    return true;
}

void ipc_conn_close(IpcConn *c)
{
    if (c->fd >= 0) close(c->fd);
    free(c->in);
    free(c->out);
    memset(c, 0, sizeof *c);
    c->fd = -1;
}

void ipc_conn_fill(IpcConn *c)
{
    if (c->eof) return;
    if (c->in_head == c->in_tail) c->in_head = c->in_tail = 0;
    else if (c->in_tail == IN_CAP) {
        memmove(c->in, c->in + c->in_head, c->in_tail - c->in_head);
        c->in_tail -= c->in_head;
        c->in_head = 0;
    }
    while (c->in_tail < IN_CAP) {
        ssize_t n = read(c->fd, c->in + c->in_tail, IN_CAP - c->in_tail);
        if (n > 0) { c->in_tail += (size_t)n; continue; }
        if (n == 0) { c->eof = true; break; }
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) c->eof = true;
        break;
    }
}

IpcRecStatus ipc_conn_next(IpcConn *c, const RecordHeader **rec)
{
    if (c->in_head == c->in_tail) c->in_head = c->in_tail = 0;
    size_t avail = c->in_tail - c->in_head;
    if (avail < sizeof(RecordHeader)) {
        if (c->in_tail == IN_CAP && c->in_head) { /* make room */
            memmove(c->in, c->in + c->in_head, avail);
            c->in_head = 0; c->in_tail = avail;
        }
        return c->eof ? IPC_REC_EOF : IPC_REC_AGAIN;
    }
    RecordHeader h;
    memcpy(&h, c->in + c->in_head, sizeof h);
    if (h.size < sizeof h || (h.size & (RECORD_ALIGN - 1u)) || h.size > RECORD_SIZE_MAX || h.reserved != 0)
        return IPC_REC_BAD;
    if (avail < h.size) {
        if (c->in_head + h.size > IN_CAP) {
            memmove(c->in, c->in + c->in_head, avail);
            c->in_head = 0; c->in_tail = avail;
        }
        return c->eof ? IPC_REC_EOF : IPC_REC_AGAIN;
    }
    *rec = (const RecordHeader *)(const void *)(c->in + c->in_head);
    c->in_head += h.size;
    return IPC_REC_OK;
}

size_t ipc_conn_out_used(const IpcConn *c) { return c->out_tail - c->out_head; }

size_t ipc_conn_out_free(const IpcConn *c) { return c->out_cap - ipc_conn_out_used(c); }

bool ipc_conn_flush(IpcConn *c)
{
    while (c->out_head < c->out_tail) {
        ssize_t n;
#ifdef MSG_NOSIGNAL
        n = send(c->fd, c->out + c->out_head, c->out_tail - c->out_head, MSG_NOSIGNAL);
#else
        n = write(c->fd, c->out + c->out_head, c->out_tail - c->out_head);
#endif
        if (n > 0) { c->out_head += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        return false;
    }
    if (c->out_head == c->out_tail) c->out_head = c->out_tail = 0;
    return true;
}

bool ipc_conn_send(IpcConn *c, const void *rec)
{
    uint32_t size;
    memcpy(&size, rec, sizeof size);
    if (size < sizeof(RecordHeader) || size > RECORD_SIZE_MAX || (size & (RECORD_ALIGN - 1u))) return false;
    if (c->out_cap - c->out_tail < size) {
        if (c->out_head) {
            memmove(c->out, c->out + c->out_head, c->out_tail - c->out_head);
            c->out_tail -= c->out_head;
            c->out_head = 0;
        }
        if (c->out_cap - c->out_tail < size) return false;
    }
    memcpy(c->out + c->out_tail, rec, size);
    c->out_tail += size;
    ipc_conn_flush(c); /* a failure shows on the next flush or read */
    return true;
}

bool ipc_conn_wait(IpcConn *c, int timeout_ms, bool want_out)
{
    struct pollfd p = { c->fd, POLLIN, 0 };
    if (want_out) p.events |= POLLOUT;
    int r = poll(&p, 1, timeout_ms);
    return r >= 0 || errno == EINTR;
}

IpcRecStatus ipc_conn_recv(IpcConn *c, int timeout_ms, const RecordHeader **rec)
{
    for (int waited = 0;;) {
        IpcRecStatus st = ipc_conn_next(c, rec);
        if (st != IPC_REC_AGAIN) return st;
        ipc_conn_fill(c);
        st = ipc_conn_next(c, rec);
        if (st != IPC_REC_AGAIN) return st;
        if (waited >= timeout_ms) return IPC_REC_AGAIN;
        int step = timeout_ms - waited < 10 ? timeout_ms - waited : 10;
        ipc_conn_wait(c, step, false);
        waited += step;
    }
}

bool ipc_conn_send_blocking(IpcConn *c, const void *rec, int timeout_ms)
{
    for (int waited = 0;; waited += 10) {
        if (ipc_conn_send(c, rec)) break;
        if (waited >= timeout_ms || !ipc_conn_flush(c)) return false;
        ipc_conn_wait(c, 10, true);
    }
    for (int waited = 0; ipc_conn_out_used(c); waited += 10) {
        if (!ipc_conn_flush(c) || waited >= timeout_ms) return false;
        if (ipc_conn_out_used(c)) ipc_conn_wait(c, 10, true);
    }
    return true;
}
