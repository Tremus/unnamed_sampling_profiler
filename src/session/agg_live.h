#ifndef SESSION_AGG_LIVE_H
#define SESSION_AGG_LIVE_H

#include "session/session.h"

/* Live results (plan 4.4, 4.7 "Results", T2g): one AggLive keeps one result of
 * one kind up to date for one Session. The UI thread owns it; each AggLive has
 * its own worker thread for rebuilds.
 *
 *   - Query change (agg_live_set_query): the serial goes up, a build already
 *     running is cancelled (AggCancel), and the worker builds the new query
 *     from scratch (create, then one fold up to a snapshot it takes). It
 *     offers the result through an AggSlot. Meanwhile the UI keeps drawing and
 *     folding the previous result.
 *   - Every frame (agg_live_frame): the UI takes the newest offered result; if
 *     its serial is the current one it replaces the current result (the old
 *     one is released), otherwise it is released unused. Then the current
 *     result is folded from where it stopped up to the frame's snapshot.
 *   - Symbol generation (plan 4.8): a result is rebuilt with the same query
 *     when the generation has advanced past the point where its grouping
 *     depended on symbols: a provisional key (pending module, pending stub,
 *     pending cache region), a key with no function (SYM_NO_FUNC, which a
 *     dSYM added later may resolve), inlined frames asked for, a name
 *     search, or a leaf_caller "no" while the generation had moved since the
 *     fold began (the module may have been pending for that answer and
 *     published before the leaf's key was looked up). A result built only from resolved keys keeps folding. The
 *     timeline has no names and never rebuilds for this. Such a rebuild is
 *     started only while the worker is idle, so a burst of generation changes
 *     never cancels builds in a loop.
 *   - Timeline: agg_timeline_build has no fold. Its window is set apart
 *     (agg_live_set_window) and does not cancel a running build; whenever the
 *     worker is idle and the current timeline is for another window or has
 *     not seen all published data inside its window, the worker builds it
 *     again with the same serial.
 *
 * Folds on the UI thread pass no AggCancel, so a current result is never left
 * half folded. A worker build that ends AGG_CANCELLED is released by the
 * worker. AGG_NO_SPACE (the 16 GB result arena is full) on either side drops
 * the result and sets agg_live_status until the next query.
 *
 * Resolvers: the worker uses the AggResolver given to agg_live_create, only
 * from its own thread (one AggSymResolver per AggLive in the product, since
 * that adapter keeps a private cache). The UI passes its own to
 * agg_live_frame; one per UI thread may serve every AggLive.
 *
 * Clear (plan 4.7, steps 1 and 4): agg_live_drop cancels, waits for the worker
 * to be idle and releases every result, so nothing reads the session; after
 * the epoch has advanced, agg_live_rebuild posts the last query again. A
 * frame whose snapshot epoch differs from the current result's drops it and
 * rebuilds, as a safety net only: the clear rules still require the drop. */

typedef enum {
    AGG_LIVE_PROFILE  = 0, /* AggProfile */
    AGG_LIVE_WAITS    = 1, /* AggWaits (always waiting mode) */
    AGG_LIVE_CHART    = 2, /* AggChart */
    AGG_LIVE_TIMELINE = 3, /* AggTimeline */
    AGG_LIVE_SOURCE   = 4  /* AggSource of the function set with agg_live_set_func */
} AggLiveKind;

typedef struct AggLive AggLive;

/* Called on the worker thread after a result is offered: wake the UI (post an
 * event, write a pipe). Must be quick and never wait on the UI thread. */
typedef void (*AggLiveNotify)(void *user);

/* UI thread. s and worker must outlive the AggLive. NULL when out of memory or
 * the thread cannot start. */
AggLive *agg_live_create(AggLiveKind kind, const Session *s, const AggResolver *worker,
                         AggLiveNotify notify, void *user);
/* UI thread: cancel, join the worker, release every result. */
void agg_live_destroy(AggLive *l);

/* UI thread. The query is copied; q's lists may be freed on return. Every call
 * is a new query (new serial), even an equal one. */
void agg_live_set_query(AggLive *l, const SessionQuery *q);
/* UI thread, AGG_LIVE_SOURCE only: the function whose AggSource is built
 * (copied; NULL for none). Nothing is built without one. A different function
 * releases the current result at once (the pointer agg_live_frame returned is
 * then invalid), raises the serial, which cancels a running build, and posts a
 * build unless the AggLive is dropped (agg_live_rebuild posts it then). An
 * equal function does nothing. The function's own identity may hold
 * provisional keys; the result follows the symbol generation like the others. */
void agg_live_set_func(AggLive *l, const AggFuncKey *func);
/* UI thread, timeline only: the window and pixel width to build. */
void agg_live_set_window(AggLive *l, uint64_t start_ns, uint64_t end_ns, uint32_t width_px);

/* UI thread, at the start of every frame, with this frame's snapshot of the
 * session and the UI thread's resolver: swap in a finished build, fold, and
 * start rebuilds as described above. Returns the current result (cast by
 * kind), valid until the next agg_live_frame, _drop or _destroy; NULL before
 * the first build arrives. */
const void *agg_live_frame(AggLive *l, const SessionSnapshot *snap, const AggResolver *r);

/* UI thread: the current result without folding (NULL if none). */
const void *agg_live_current(const AggLive *l);
/* UI thread: the current query serial; a result is the current query's when
 * its h.serial equals it. */
uint64_t agg_live_serial(const AggLive *l);
/* AGG_DONE, or AGG_NO_SPACE when the last build or fold ran out of space. */
AggStatus agg_live_status(const AggLive *l);
/* True while a build is queued or running. */
bool agg_live_busy(AggLive *l);
/* UI thread: block until no build is queued or running. */
void agg_live_wait_idle(AggLive *l);
/* Builds the worker has finished (offered or not), for tests and statistics. */
uint64_t agg_live_builds(const AggLive *l);

/* UI thread, clear step 1: cancel, wait until the worker is idle, release
 * every result. Nothing is built (not by _set_window, not by _frame) until
 * agg_live_rebuild or _set_query. */
void agg_live_drop(AggLive *l);
/* UI thread, clear step 4: build the last query again (new serial). */
void agg_live_rebuild(AggLive *l);

#endif
