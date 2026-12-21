#ifndef IPC_TRANSPORT_H
#define IPC_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "capture/events.h"

/* Unix-domain stream socket transport for the helper-GUI protocol (plan 4.6),
 * used by both sides. A connection reads whole framed records and writes
 * through a bounded output queue. Nothing here knows the record types; see
 * ipc/protocol.h. One thread per IpcConn. */

/* Room for the largest record, an EVENT_LOST before it (32 bytes) and 512
 * bytes of reply reserve (helper.c): smaller queues would stall the helper. */
#define IPC_QUEUE_MIN (RECORD_SIZE_MAX + 1024u)

typedef struct {
    int      fd;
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

/* Listening socket at path, mode 0600, owned by owner_uid when running as
 * root, in which case the parent directory must be root-owned and not
 * group/other writable (only the immediate parent is checked: a user-writable
 * ancestor above it is the caller's to avoid). The listener holds an
 * exclusive flock on "<path>.lock" for its life: *lock_fd, to be closed by the
 * caller after it unlinks the socket. Only while holding the lock is an old
 * socket file at path replaced; if the lock is held (another helper lives
 * there) the call fails with errno EADDRINUSE, and any other file at path
 * fails with EEXIST. Returns the fd, or -1. */
int ipc_listen(const char *path, uint32_t owner_uid, int *lock_fd);

/* Create dir (mode 0755, as the caller) when missing and refuse it unless it is
 * a real directory owned by the caller and not writable by others. */
bool ipc_prepare_dir(const char *dir);

/* Blocking connect; -1 on failure. */
int ipc_connect(const char *path);

/* The uid of the peer of a connected socket (getpeereid or SO_PEERCRED). */
bool ipc_peer_uid(int fd, uint32_t *uid);

/* Take ownership of fd (set non-blocking). out_cap >= IPC_QUEUE_MIN. */
bool ipc_conn_init(IpcConn *c, int fd, size_t out_cap);
void ipc_conn_close(IpcConn *c); /* closes the fd, frees buffers */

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

/* Write as much of the queue as the socket takes. False on a broken peer. */
bool ipc_conn_flush(IpcConn *c);

/* Wait up to timeout_ms (-1: forever) for input, or also for output room when
 * want_out. Returns false on error. */
bool ipc_conn_wait(IpcConn *c, int timeout_ms, bool want_out);

/* Blocking conveniences for clients and tests: wait up to timeout_ms for the
 * next record. IPC_REC_AGAIN on timeout. */
IpcRecStatus ipc_conn_recv(IpcConn *c, int timeout_ms, const RecordHeader **rec);
/* Queue and write the whole record, waiting for room; false on error. */
bool ipc_conn_send_blocking(IpcConn *c, const void *rec, int timeout_ms);

#endif
