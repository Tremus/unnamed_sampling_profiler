#ifndef HELPER_HELPER_H
#define HELPER_HELPER_H

#include <stdbool.h>
#include <stdint.h>

#include "base/os_proc.h"
#include "base/os_user.h"
#include "capture/backend.h"

/* The helper's serving loop: accept one GUI at a time, check
 * the peer is the served user (ipc_peer_is_user), validate every command (the GUI is untrusted), drive a
 * backend and forward its events through a bounded queue. Single-threaded.
 *
 * Pacing. While a capture runs the loop waits on the connection (ipc_conn_wait) for up to
 * HELPER_TICK_MS, then polls the backend with timeout 0, so a command is
 * handled within a tick and the synthetic backend's simulated clock runs at
 * real speed.
 *
 * Back-pressure. The output queue holds queue_bytes. When more than 3/4 of it
 * is full, EVENT_SAMPLE, EVENT_CONTEXT_SWITCH and EVENT_WAKEUP are dropped and
 * counted; before the next record that is sent, one EVENT_LOST with
 * LOST_IN_HELPER | LOST_COUNT_KNOWN carries the count and the time of the last
 * dropped record. Other records wait for room (the backend is not polled
 * meanwhile). */

#define HELPER_TICK_MS 10

typedef struct {
    const char *endpoint;    /* ipc/transport.h "Endpoints"; ipc_default_endpoint(user) by default */
    /* The served user (base/os_user.h): the endpoint's owner and the peer
     * check. POSIX: os_user_from_ids (--uid, SUDO_UID); Windows: the helper's
     * own token user. Each connection's own OsUser (from ipc_peer_is_user)
     * is what LaunchSpec.user and belongs get. */
    const OsUser *user;
    size_t      queue_bytes; /* output queue size; at least IPC_QUEUE_MIN */
    bool        once;        /* return after the first client disconnects */
    bool        kill_target; /* end a launched target when the GUI goes away
                                (SIGTERM; TerminateProcess on Windows) */
    /* Make a backend (one per capture). */
    Backend    *(*create)(BackendStatus *status);
    /* Does pid belong to the connected user (protocol.h, "Belongs")? */
    bool        (*belongs)(uint32_t pid, const OsUser *user);
    /* Optional: why a launch or attach failed in the backend (one line, "" when
     * unknown); printed on stderr, the reply carries only the status. */
    void        (*start_error)(const Backend *b, char *buf, size_t cap);
    /* With kill_target: the target b just launched (pid) as an OsProc the
     * helper owns, waits on and ends. Windows:
     * required, a handle of its own the backend hands over (a bare pid can be
     * reused there); false leaves the target unowned. POSIX: NULL is
     * os_proc_adopt(pid), the unreaped child. */
    bool        (*target_proc)(Backend *b, uint32_t pid, OsProc *out);
    volatile int *stop_flag; /* when it becomes nonzero, serve returns */
} HelperConfig;

/* Serve cfg->endpoint (ipc_server_open). Returns 0 when it ends normally
 * (once, or stop_flag), nonzero when it cannot listen. */
int helper_serve(const HelperConfig *cfg);

#endif
