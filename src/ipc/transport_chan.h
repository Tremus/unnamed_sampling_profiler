#ifndef IPC_TRANSPORT_CHAN_H
#define IPC_TRANSPORT_CHAN_H

/* Between the portable half of the transport (transport.c) and the channel of
 * each platform (transport_posix.c, transport_win32.c). Not for other callers;
 * tests may use it to write raw bytes. */

#include <stddef.h>

#include "ipc/transport.h"

#define IPC_CHAN_AGAIN ((ptrdiff_t)-1) /* nothing can move now; wait */
#define IPC_CHAN_ERROR ((ptrdiff_t)-2) /* the channel is broken */

/* Make h ready for ipc_conn_*: non-blocking (POSIX), no SIGPIPE. False when it
 * cannot be; the caller then closes h. */
bool ipc_chan_prepare(IpcHandle h);

/* Read up to cap bytes, never blocking: > 0 bytes read, 0 the peer closed (or
 * the channel broke), IPC_CHAN_AGAIN nothing yet. */
ptrdiff_t ipc_chan_read(IpcHandle h, void *buf, size_t cap);

/* Write up to n bytes, never blocking: > 0 bytes taken (they reach the peer
 * unless it goes away), IPC_CHAN_AGAIN no room now, IPC_CHAN_ERROR the peer
 * is gone. */
ptrdiff_t ipc_chan_write(IpcHandle h, const void *buf, size_t n);

#endif
