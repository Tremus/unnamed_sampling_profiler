/* The portable half of the transport (ipc/transport.h): framing and the
 * output queue. The channel is transport_posix.c or transport_win32.c. */
#include "ipc/transport.h"

#include <stdlib.h>
#include <string.h>

#include "ipc/transport_chan.h"

#define IN_CAP (2u * RECORD_SIZE_MAX)

const char *ipc_error_string(IpcError e)
{
    switch (e) {
    case IPC_OK:                 return "no error";
    case IPC_ERR_NO_SERVER:      return "no helper is serving the endpoint, or it is busy with another client";
    case IPC_ERR_IN_USE:         return "another server already serves the endpoint";
    case IPC_ERR_EXISTS:         return "something that is not a socket is at the endpoint's path";
    case IPC_ERR_DENIED:         return "permission denied, or the endpoint's directory is not safe";
    case IPC_ERR_NOT_PRIVILEGED: return "the server at the endpoint is not privileged";
    case IPC_ERR_WRONG_SERVER:   return "another process than the expected one serves the endpoint";
    case IPC_ERR_BAD_ENDPOINT:   return "the endpoint name is not valid";
    case IPC_ERR_NO_MEMORY:      return "out of memory";
    case IPC_ERR_SYSTEM:         return "system error";
    }
    return "unknown error";
}

bool ipc_conn_init(IpcConn *c, IpcHandle h, size_t out_cap)
{
    memset(c, 0, sizeof *c);
    if (!h) return false;
    if (out_cap < IPC_QUEUE_MIN) out_cap = IPC_QUEUE_MIN;
    c->in = malloc(IN_CAP);
    c->out = malloc(out_cap);
    if (!c->in || !c->out || !ipc_chan_prepare(h)) {
        free(c->in);
        free(c->out);
        memset(c, 0, sizeof *c);
        ipc_handle_close(h);
        return false;
    }
    c->ch = h;
    c->out_cap = out_cap;
    return true;
}

void ipc_conn_close(IpcConn *c)
{
    ipc_handle_close(c->ch);
    free(c->in);
    free(c->out);
    memset(c, 0, sizeof *c);
}

void ipc_conn_fill(IpcConn *c)
{
    if (c->eof || !c->ch) return;
    if (c->in_head == c->in_tail) c->in_head = c->in_tail = 0;
    else if (c->in_tail == IN_CAP) {
        memmove(c->in, c->in + c->in_head, c->in_tail - c->in_head);
        c->in_tail -= c->in_head;
        c->in_head = 0;
    }
    while (c->in_tail < IN_CAP) {
        ptrdiff_t n = ipc_chan_read(c->ch, c->in + c->in_tail, IN_CAP - c->in_tail);
        if (n > 0) { c->in_tail += (size_t)n; continue; }
        if (n != IPC_CHAN_AGAIN) c->eof = true;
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
    if (!c->ch) return false;
    while (c->out_head < c->out_tail) {
        ptrdiff_t n = ipc_chan_write(c->ch, c->out + c->out_head, c->out_tail - c->out_head);
        if (n > 0) { c->out_head += (size_t)n; continue; }
        if (n == IPC_CHAN_AGAIN) break;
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
        ipc_conn_wait(c, step, false, NULL);
        waited += step;
    }
}

bool ipc_conn_send_blocking(IpcConn *c, const void *rec, int timeout_ms)
{
    for (int waited = 0;; waited += 10) {
        if (ipc_conn_send(c, rec)) break;
        if (waited >= timeout_ms || !ipc_conn_flush(c)) return false;
        ipc_conn_wait(c, 10, true, NULL);
    }
    for (int waited = 0; ipc_conn_out_used(c); waited += 10) {
        if (!ipc_conn_flush(c) || waited >= timeout_ms) return false;
        if (ipc_conn_out_used(c)) ipc_conn_wait(c, 10, true, NULL);
    }
    return true;
}
