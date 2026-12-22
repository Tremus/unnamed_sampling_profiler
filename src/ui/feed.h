#ifndef UI_FEED_H
#define UI_FEED_H

#include <stdbool.h>
#include <stdint.h>

#include "session/session.h"

/* The link between the helper's event stream and one Session. A Feed owns the connection to the helper and the session's ingest
 * thread, which is the session's only writer: it reads records, appends them
 * with session_ingest, publishes after every batch and at every wake, forwards
 * the GUI's commands, and wakes the UI after a publish. The UI thread never
 * touches the connection (one thread per IpcConn).
 *
 * Without a helper the Feed says so (FEED_NO_HELPER); the GUI stays usable and
 * the status line shows the message. */

typedef enum {
    FEED_IDLE = 0,    /* not started */
    FEED_CONNECTING,  /* looking for the helper */
    FEED_NO_HELPER,   /* none running at the socket, or it refused us */
    FEED_CONNECTED,   /* hello exchanged; no capture yet */
    FEED_CAPTURING,   /* capture started, not stopped (running or paused: Session.state) */
    FEED_STOPPED,     /* the capture ended; data stays readable */
    FEED_LOST_HELPER  /* the connection broke before the capture ended */
} FeedState;

typedef struct Feed Feed;

/* wake is called on the ingest thread after each publish and on a state
 * change (cui_app_wake in the product); it must be quick. NULL: none.
 * session must be initialised (session_init) and outlive the feed. */
Feed *feed_create(Session *session, void (*wake)(void *user), void *user);
/* UI thread: request quit, join the ingest thread, kill and reap a helper this
 * feed spawned, release nothing else (the caller calls session_release). */
void feed_destroy(Feed *f);

/* Connect to the helper's endpoint (ipc_default_endpoint for the user, or a
 * private one) on the ingest thread; the state follows. The default endpoint
 * is connected with IPC_CONNECT_PRIVILEGED_SERVER, any other not. */
bool feed_connect(Feed *f, const char *socket_path);
/* Start `<helper_path> --fake --once` (helper_path is used as given: no PATH
 * search) on a private endpoint, connect to it and launch the synthetic target (pid
 * FAKE_PID_TARGET) at rate_hz. The endpoint is a socket in a fresh temporary
 * directory (POSIX) or a pipe named from 128 random bits (Windows); the connect checks its server is the helper this call started. */
bool feed_start_fake(Feed *f, const char *helper_path, uint32_t rate_hz);

/* UI thread: queue a command record (protocol.h CMD_*, h.size right) for the
 * ingest thread to send. Copied. False when the queue is full or the record is
 * malformed in size. The reply status comes back in feed_last_reply. */
bool feed_send(Feed *f, const void *rec);
/* True when rec is a well-framed command record: size at least a header, at most RECORD_SIZE_MAX, a multiple of 8. */
bool feed_record_ok(const void *rec);
/* The newest PROTO_REPLY: seq and BackendStatus; false before any. */
bool feed_last_reply(Feed *f, uint32_t *seq, int32_t *status);

FeedState feed_state(const Feed *f);
/* How many connect requests the ingest thread has started (feed_connect, feed_start_fake). Lets
 * the UI tell "failed again" from "has not looked yet" when the state is FEED_NO_HELPER. */
uint32_t feed_attempts(const Feed *f);
/* A one-line explanation for the status line ("no capture helper is running at
 * <path>", ...), copied into buf. Empty when there is nothing to say. */
void feed_message(const Feed *f, char *buf, uint32_t cap);
/* True once the stream ended (stopped or connection closed) and everything
 * received is published. */
bool feed_done(const Feed *f);

#endif
