#include <stdio.h>
#include <string.h>

#include "capture/backend.h"
#include "capture/events.h"
#include "ui/notices.h"

static Notice *add(Notice *out, uint32_t cap, uint32_t *n, NoticeSeverity sev)
{
    if (*n >= cap) return NULL;
    Notice *x = &out[(*n)++];
    x->severity = sev;
    x->text[0] = 0;
    return x;
}

static const char *stop_text(uint32_t reason, NoticeSeverity *sev)
{
    *sev = NOTICE_INFO;
    switch (reason) {
    case STOP_TARGET_EXITED: return "The target exited. What was recorded stays readable.";
    case STOP_TAKEN:
        *sev = NOTICE_ERROR;
        return "Capture stopped: another tool took the trace session.";
    case STOP_NO_SPACE:
        *sev = NOTICE_ERROR;
        return "Capture stopped: the session ran out of memory. What was recorded is kept; clear to free it.";
    case STOP_ERROR:
        *sev = NOTICE_ERROR;
        return "Capture stopped by an error in the helper.";
    case STOP_SETID:
        *sev = NOTICE_WARNING;
        return "Capture stopped: the target became set-id and can no longer be traced.";
    default: return NULL; /* STOP_REQUESTED: the user did it, nothing to say */
    }
}

uint32_t notices_collect(const Session *s, const SessionSnapshot *snap, Notice *out, uint32_t cap)
{
    uint32_t n = 0;
    NoticeSeverity sev;
    const char *t = stop_text(atomic_load_acquire_u32(&s->stop_reason), &sev);
    Notice *x;
    if (t && (x = add(out, cap, &n, sev))) snprintf(x->text, sizeof x->text, "%s", t);

    /* messages: one notice per code, the first of each */
    uint32_t seen = 0;
    for (uint32_t i = 0; i < snap->messages; i++) {
        const SessionMessage *m = (const SessionMessage *)seg_at(&s->messages, i);
        if (m->code > 31 || (seen & (1u << m->code))) continue;
        const char *text = NULL;
        NoticeSeverity ms = m->severity >= SEVERITY_ERROR ? NOTICE_ERROR
                          : m->severity == SEVERITY_WARNING ? NOTICE_WARNING : NOTICE_INFO;
        switch (m->code) {
        case MESSAGE_SESSION_IN_USE:
            text = "Trace session in use by another tool (Instruments, fs_usage). Close it and try again.";
            ms = NOTICE_ERROR;
            break;
        case MESSAGE_SESSION_TAKEN: text = "Another tool took the trace session during the capture."; ms = NOTICE_ERROR; break;
        case MESSAGE_NO_INSPECTION: text = "The target refuses inspection: its threads and modules are learned from the stream only."; break;
        case MESSAGE_RESTORE_FAILED: text = "The previous trace settings could not be restored."; ms = NOTICE_WARNING; break;
        case MESSAGE_SETID_EXCLUDED: text = "A process became set-id and is no longer traced."; ms = NOTICE_WARNING; break;
        default: break; /* generic: its text is for the log, not a banner */
        }
        if (!text) continue;
        seen |= 1u << m->code;
        /* a stop already says it */
        if (m->code == MESSAGE_SESSION_TAKEN && atomic_load_acquire_u32(&s->stop_reason) == STOP_TAKEN) continue;
        if ((x = add(out, cap, &n, ms))) snprintf(x->text, sizeof x->text, "%s", text);
    }

    /* losses, summed */
    uint64_t kernel = 0, helper = 0, stack = 0;
    bool unknown = false, any_kernel = false, any_helper = false, any_stack = false;
    for (uint32_t i = 0; i < snap->lost; i++) {
        const SessionLost *l = (const SessionLost *)seg_at(&s->lost, i);
        bool known = (l->flags & LOST_COUNT_KNOWN) != 0;
        if (l->flags & LOST_STACK) { any_stack = true; if (known) stack += l->count; }
        else if (l->flags & LOST_IN_HELPER) { any_helper = true; if (known) helper += l->count; else unknown = true; }
        else { any_kernel = true; if (known) kernel += l->count; else unknown = true; }
    }
    if (any_kernel && (x = add(out, cap, &n, NOTICE_WARNING))) {
        if (kernel) snprintf(x->text, sizeof x->text, "%llu events lost%s: the kernel's trace buffer overflowed.",
                             (unsigned long long)kernel, unknown ? " or more" : "");
        else snprintf(x->text, sizeof x->text, "Events lost: the kernel's trace buffer overflowed.");
    }
    if (any_helper && (x = add(out, cap, &n, NOTICE_WARNING))) {
        if (helper) snprintf(x->text, sizeof x->text, "%llu events dropped: the GUI read too slowly.", (unsigned long long)helper);
        else snprintf(x->text, sizeof x->text, "Events dropped: the GUI read too slowly.");
    }
    if (any_stack && (x = add(out, cap, &n, NOTICE_WARNING))) {
        if (stack) snprintf(x->text, sizeof x->text, "%llu samples dropped: their user stack did not arrive.",
                            (unsigned long long)stack);
        else snprintf(x->text, sizeof x->text, "Samples dropped: their user stack did not arrive.");
    }
    return n;
}

int notice_command_failed(const char *what, const char *state_why, int32_t status, Notice *out)
{
    const char *why;
    switch (status) {
    case BACKEND_OK: return 0;
    case BACKEND_ERR_INVALID: why = "the request was refused as invalid"; break;
    case BACKEND_ERR_STATE: why = state_why ? state_why : "the helper is not in a state to do that"; break;
    case BACKEND_ERR_PERMISSION: why = "not permitted: only your own processes can be traced"; break;
    case BACKEND_ERR_IN_USE: why = "trace session in use by another tool"; break;
    case BACKEND_ERR_NO_PROCESS: why = "no such process"; break;
    case BACKEND_ERR_LAUNCH: why = "it could not be started"; break;
    case BACKEND_ERR_UNSUPPORTED: why = "this macOS version is not supported"; break;
    default: why = "the helper reported a system error"; break;
    }
    out->severity = NOTICE_ERROR;
    snprintf(out->text, sizeof out->text, "Could not %s: %s.", what, why);
    return 1;
}
