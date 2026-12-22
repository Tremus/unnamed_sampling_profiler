#ifndef IPC_TRANSPORT_H
#define IPC_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/os_user.h"
#include "capture/events.h"

/* The channel of the helper-GUI protocol (ipc/protocol.h), used by both sides. A connection reads whole framed records and writes
 * through a bounded output queue. Nothing here knows the record types; see
 * ipc/protocol.h. One thread per IpcConn.
 *
 * Two halves. The framing and the output queue (IpcConn's buffers,
 * ipc_conn_next, _send, the queue sizes) are portable, in transport.c. The
 * channel (endpoints, server, connect, peer check, reading, writing, waiting,
 * IpcWaker) is per platform: transport_posix.c (a Unix-domain stream socket)
 * and transport_win32.c (a named pipe, overlapped I/O). No platform type
 * appears in this header.
 *
 * Endpoints. A UTF-8 string of at most IPC_ENDPOINT_MAX - 1 bytes.
 *   POSIX:   a socket path. The default is /var/run/profiler/helper.<uid>.sock.
 *   Windows: a pipe name, \\.\pipe\<name>. The default is
 *            \\.\pipe\profiler-helper-<user SID>.
 *
 * Server rules, per platform:
 *   POSIX: as root the socket's immediate parent directory must be root-owned
 *     and not group or other writable; a missing parent that is the default
 *     directory is created (root, 0755). The socket is mode 0600 and, as root,
 *     chowned to the served user. The server holds an exclusive flock on
 *     "<path>.lock" (O_NOFOLLOW, left in place) for its life and replaces an
 *     old socket file only while holding it.
 *   Windows: one pipe instance created with FILE_FLAG_FIRST_PIPE_INSTANCE,
 *     PIPE_REJECT_REMOTE_CLIENTS, and a DACL granting Administrators all
 *     access and the served user's SID (and the owner) only read,
 *     FILE_WRITE_DATA and FILE_WRITE_ATTRIBUTES, what a client opens with. While it exists no other server can create the
 *     name (a second helper fails and touches nothing) and a second client is
 *     refused (pipe busy).
 *
 * Peer check (the real guard on both): the helper serves one GUI at a time and
 * only a peer that is the served user (ipc_peer_is_user). On Windows the GUI,
 * connecting to the default endpoint, checks that the server is privileged
 * (IPC_CONNECT_PRIVILEGED_SERVER), so an unprivileged process squatting the
 * pipe name cannot pose as the helper. */

/* Room for the largest record, an EVENT_LOST before it (32 bytes) and 512
 * bytes of reply reserve (helper.c): smaller queues would stall the helper. */
#define IPC_QUEUE_MIN (RECORD_SIZE_MAX + 1024u)

/* Bytes of an endpoint string, NUL included. */
#define IPC_ENDPOINT_MAX 256u

typedef enum {
    IPC_OK = 0,
    IPC_ERR_NO_SERVER,      /* connect: nothing serves at the endpoint (or it is busy with
                               another client) */
    IPC_ERR_IN_USE,         /* server_open: another server holds the endpoint */
    IPC_ERR_EXISTS,         /* server_open (POSIX): something that is not a socket is at the path */
    IPC_ERR_DENIED,         /* no permission, or an unsafe parent directory (POSIX, root) */
    IPC_ERR_NOT_PRIVILEGED, /* connect with IPC_CONNECT_PRIVILEGED_SERVER: the server is not
                               root (POSIX) or not elevated or SYSTEM (Windows) */
    IPC_ERR_WRONG_SERVER,   /* connect with an expected server pid: another process serves there */
    IPC_ERR_BAD_ENDPOINT,   /* empty, too long, not valid for the platform */
    IPC_ERR_NO_MEMORY,
    IPC_ERR_SYSTEM          /* anything else */
} IpcError;

/* One line naming the error, for messages. Never NULL. */
const char *ipc_error_string(IpcError e);

/* A connected channel: a socket on POSIX, a pipe instance with its overlapped
 * state on Windows. Opaque; NULL is "none". Made by ipc_connect or
 * ipc_server_accept, owned by the caller until handed to ipc_conn_init or
 * closed with ipc_handle_close. */
typedef struct IpcChannel *IpcHandle;

/* NULL is fine. Windows: a write still in flight gets up to 1 s to finish (so
 * what the queue handed over reaches a reading peer, as on a socket); closing
 * an accepted handle disconnects the server's instance, dropping what the
 * client has not read yet, and the instance listens again at once. */
void ipc_handle_close(IpcHandle h);

/* ------------------------------------------------------------- endpoints */

/* The default endpoint of user (see "Endpoints"): the helper serves it and
 * the GUI connects to it when no other is given. False, with buf "", if it
 * does not fit cap or the user's id string cannot be read. */
bool ipc_default_endpoint(const OsUser *user, char *buf, size_t cap);

/* ---------------------------------------------------------------- server */

typedef struct IpcServer IpcServer;

/* Serve endpoint for user (the served user: socket owner on POSIX, DACL on
 * Windows), with the server rules above. *out is NULL on failure;
 * IPC_ERR_IN_USE when another server lives there. */
IpcError ipc_server_open(const char *endpoint, const OsUser *user, IpcServer **out);

/* Wait up to timeout_ms (-1: forever) for a client. True with *out set when
 * one connected; false on timeout or a failed accept (the caller loops; it
 * checks its stop flag between calls). The server keeps one instance: the
 * next accept is possible once the handle from this one has been closed (on
 * Windows the instance is disconnected and reused, so the server must outlive
 * every handle it accepted); until then it returns false at once. A client
 * that connected and went before the accept may be handed out: its handle
 * reads the end at once. */
bool ipc_server_accept(IpcServer *s, int timeout_ms, IpcHandle *out);

/* Close the server and remove the endpoint (POSIX: unlinks the socket, closes
 * the lock; the lock file stays). Every accepted handle must be closed first.
 * NULL is fine. */
void ipc_server_close(IpcServer *s);

/* Is the peer of an accepted h the user? POSIX: the peer credentials'
 * (getpeereid, SO_PEERCRED) uid is user's uid; *peer is then a copy of user.
 * Windows: GetNamedPipeClientProcessId, then os_user_from_client_pid on that
 * pid, then its token user SID compared with user's; no read and no
 * impersonation. The pid could in principle have been reused by another
 * process between the connect and the open; the SID compare bounds that: a
 * reused pid passes only if it is a process of the same user, which grants
 * nothing the user does not already have. *peer is then
 * os_user_from_client_pid's: it keeps the client's process handle open (the
 * launch parent) and its integrity (the belongs bound) until the caller
 * releases it with os_user_release once the connection ends. peer may be
 * NULL; it is cleared on false. Fails closed. */
bool ipc_peer_is_user(IpcHandle h, const OsUser *user, OsUser *peer);

/* ---------------------------------------------------------------- client */

/* IpcConnectFlags.
 * IPC_CONNECT_PRIVILEGED_SERVER: Windows: refuse a server that is not elevated
 * or SYSTEM (the server process's token from GetNamedPipeServerProcessId, and
 * the pipe's owner Administrators or SYSTEM). POSIX: does nothing (the
 * default endpoint's directory is root-owned; behaviour as before). The rule
 * is by endpoint: a caller sets it only when connecting to
 * ipc_default_endpoint, never for an explicit endpoint (--socket, a private
 * endpoint of a --fake helper it started, tests). */
#define IPC_CONNECT_PRIVILEGED_SERVER 0x0001u

/* Connect to endpoint; does not wait for a busy server. *out is NULL on
 * failure. Windows: the pipe is opened with SECURITY_IDENTIFICATION, so the
 * server may learn who the client is but cannot act as it. */
IpcError ipc_connect(const char *endpoint, uint32_t flags, IpcHandle *out);

/* As ipc_connect, and when server_pid is not 0 the process serving the pipe must be
 * that pid, else IPC_ERR_WRONG_SERVER (Windows: GetNamedPipeServerProcessId). For a
 * private endpoint of a helper this process started: FILE_FLAG_FIRST_PIPE_INSTANCE
 * only makes the real helper fail when someone else took the name, so the client
 * must check who it reached. POSIX: not applicable, server_pid is ignored (the
 * socket lies in a directory only this user can enter, mode 0700). */
IpcError ipc_connect_server(const char *endpoint, uint32_t flags, uint32_t server_pid, IpcHandle *out);

/* ------------------------------------------------------------ connection */

typedef struct {
    IpcHandle ch;
    /* input: bytes [in_head, in_tail) are received and not yet consumed */
    uint8_t *in;
    size_t   in_head, in_tail;
    bool     eof;
    /* output queue: bytes [out_head, out_tail) wait to be written */
    uint8_t *out;
    size_t   out_cap, out_head, out_tail;
} IpcConn;

typedef enum {
    IPC_REC_OK    = 0, /* *rec is a whole valid-framed record, valid until the next ipc_conn_next or ipc_conn_fill */
    IPC_REC_AGAIN = 1, /* need more bytes */
    IPC_REC_EOF   = 2, /* peer closed and nothing complete remains */
    IPC_REC_BAD   = 3  /* framing violation: size < 8, not a multiple of 8, over
                          RECORD_SIZE_MAX, or reserved != 0 (judged on the header alone) */
} IpcRecStatus;

/* Take ownership of h (non-blocking from now on). out_cap is clamped up to
 * IPC_QUEUE_MIN. On false h has been closed too. */
bool ipc_conn_init(IpcConn *c, IpcHandle h, size_t out_cap);
void ipc_conn_close(IpcConn *c); /* closes the channel, frees buffers */

/* Read what is available (never blocks) into the input buffer. */
void ipc_conn_fill(IpcConn *c);

/* Next whole record from the input buffer; consumes the previous one. */
IpcRecStatus ipc_conn_next(IpcConn *c, const RecordHeader **rec);

/* Bytes the output queue can still take. */
size_t ipc_conn_out_free(const IpcConn *c);
size_t ipc_conn_out_used(const IpcConn *c);

/* Append a record (its h.size must be right) to the queue and try to write.
 * False when the queue lacks room: nothing is appended. */
bool ipc_conn_send(IpcConn *c, const void *rec);

/* Write as much of the queue as the channel takes. False on a broken peer. */
bool ipc_conn_flush(IpcConn *c);

typedef struct IpcWaker IpcWaker;

/* Wait up to timeout_ms (-1: forever) for input (or the peer closing), or
 * also for output room when want_out, or for waker (may be NULL) to be woken.
 * A wake is consumed by the wait that sees it. Returns false on error. The
 * helper's loop waits here, never on the channel directly. */
bool ipc_conn_wait(IpcConn *c, int timeout_ms, bool want_out, IpcWaker *waker);

/* Blocking conveniences for clients and tests: wait up to timeout_ms for the
 * next record. IPC_REC_AGAIN on timeout. */
IpcRecStatus ipc_conn_recv(IpcConn *c, int timeout_ms, const RecordHeader **rec);
/* Queue and write the whole record, waiting for room; false on error. */
bool ipc_conn_send_blocking(IpcConn *c, const void *rec, int timeout_ms);

/* ----------------------------------------------------------------- waker */

/* Lets another thread end a wait early: the feed's ingest thread waits on its
 * connection and its waker, and the UI thread wakes it when it queues a
 * command or quits. A pipe on POSIX, an event object on
 * Windows. Wakes do not count: several before a wait end one wait. */

IpcWaker *ipc_waker_create(void);       /* NULL when the system refuses */
void ipc_waker_destroy(IpcWaker *w);    /* no thread may be waiting or waking; NULL is fine */
void ipc_waker_wake(IpcWaker *w);       /* any thread; never blocks */

/* Wait with no connection, up to timeout_ms (-1: forever). True when woken
 * (the wake is consumed), false on timeout. */
bool ipc_waker_wait(IpcWaker *w, int timeout_ms);

#endif
