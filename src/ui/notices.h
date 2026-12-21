#ifndef UI_NOTICES_H
#define UI_NOTICES_H

#include <stdint.h>

#include "session/session.h"

/* What the capture controls tell the user (plan 3.2, 5.3): events lost, the
 * trace session in use or taken, the target's exit, the capture stopped for
 * memory. Computed each frame from the session's stop reason, messages and
 * lost table (small tables, never the sample store), so nothing is kept
 * between frames and a clear removes what it cleared. No CUI types. */

typedef enum {
    NOTICE_INFO = 0,
    NOTICE_WARNING,
    NOTICE_ERROR
} NoticeSeverity;

#define NOTICES_MAX 8u
#define NOTICE_TEXT 160u

typedef struct {
    NoticeSeverity severity;
    char           text[NOTICE_TEXT];
} Notice;

/* Fill out (at most cap, in the order to show: the capture's end first, then
 * messages, then losses) from the snapshot's counts. Returns how many. */
uint32_t notices_collect(const Session *s, const SessionSnapshot *snap, Notice *out, uint32_t cap);

/* The notice for a command the helper refused: BackendStatus from the reply to
 * `what` ("attach to process 123"). state_why says what BACKEND_ERR_STATE means
 * for that command (NULL: a generic text). Returns 0 for BACKEND_OK. */
int notice_command_failed(const char *what, const char *state_why, int32_t status, Notice *out);

#endif
