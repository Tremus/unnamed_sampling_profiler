#ifndef HELPER_HELPER_H
#define HELPER_HELPER_H

#include <stdbool.h>
#include <stdint.h>

#include "capture/backend.h"

/* The helper's serving loop (plan 4.1, 4.6): accept one GUI at a time, check
 * the peer's uid, validate every command (the GUI is untrusted), drive a
 * backend and forward its events through a bounded queue. Single-threaded.
 *
 * Pacing. While a capture runs the loop waits on the socket for up to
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
    const char *socket_path;
    uint32_t    uid;         /* the invoking user: peer check, launch identity */
    uint32_t    gid;
    size_t      queue_bytes; /* output queue size; at least IPC_QUEUE_MIN */
    bool        once;        /* return after the first client disconnects */
    bool        kill_target; /* SIGTERM a launched target when the GUI goes away */
    /* Make a backend (one per capture). */
    Backend    *(*create)(BackendStatus *status);
    /* Does pid belong to the user (protocol.h, "Belongs")? */
    bool        (*belongs)(uint32_t pid, uint32_t uid);
    /* Optional: why a launch or attach failed in the backend (one line, "" when
     * unknown); printed on stderr, the reply carries only the status (T5g). */
    void        (*start_error)(const Backend *b, char *buf, size_t cap);
    volatile int *stop_flag; /* when it becomes nonzero, serve returns */
} HelperConfig;

/* Listen at cfg->socket_path and serve. Returns 0 when it ends normally
 * (once, or stop_flag), nonzero when it cannot listen. */
int helper_serve(const HelperConfig *cfg);

#endif
