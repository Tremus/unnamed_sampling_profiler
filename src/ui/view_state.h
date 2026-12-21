#ifndef UI_VIEW_STATE_H
#define UI_VIEW_STATE_H

#include <stdbool.h>
#include <stdint.h>

#include "session/session.h"

/* The state every view reads and may change: the current query (plan 4.7), the
 * selected function and follow or frozen. Change it only through the view_*
 * functions below, which keep the generation counters right; read the fields
 * freely. The query's lists point into storage the state owns and stay valid
 * until the next change of that list. */
typedef struct ViewState {
    SessionQuery query;       /* what every view shows; query.mode is on-CPU or waiting */
    uint32_t     query_gen;   /* +1 on every change of the query: the app then posts a rebuild */
    bool         follow;      /* query.end_ns == SESSION_TIME_OPEN: the range follows the present */
    bool         has_selected;
    AggFuncKey   selected;    /* the selected function; memcmp-comparable, valid iff has_selected */
    uint32_t     selection_gen; /* +1 on every change of the selection (no rebuild needed) */
    uint32_t     list_gen;      /* +1 when the thread or process list changes: the only query fields the timeline reads */
    uint32_t     timeline_px;   /* written by the timeline view: its panel's width, the pixel width the app builds the timeline for; 0: unknown */
    /* owned storage behind query's lists */
    uint32_t    *threads;
    uint32_t    *processes;
    SymModule   *modules;
    char        *search;
} ViewState;

void view_state_init(ViewState *vs);
void view_state_free(ViewState *vs);

/* Each setter changes the query (so query_gen goes up) only when the value
 * differs. Several in one frame cost one rebuild: the app posts at the start of the next frame, not the end of
 * the frame. */
void view_set_mode(ViewState *vs, QueryMode mode);
/* A closed range freezes the view; end_ns == SESSION_TIME_OPEN follows the present. */
void view_set_range(ViewState *vs, uint64_t start_ns, uint64_t end_ns);
/* Follow the present, or freeze at now_ns (the snapshot's time_ns). */
void view_set_follow(ViewState *vs, bool follow, uint64_t now_ns);
void view_set_flags(ViewState *vs, uint32_t query_flags);
void view_set_search(ViewState *vs, const char *text, uint32_t len);
void view_set_threads(ViewState *vs, const uint32_t *sorted, uint32_t n);
void view_set_processes(ViewState *vs, const uint32_t *sorted, uint32_t n);
void view_set_modules(ViewState *vs, const SymModule *sorted, uint32_t n);

/* The timeline view's pure parts. Marks are seconds from base_ns, as the trace
 * view reports them. True and a range [*start_ns, *end_ns) when the marks, clamped
 * to [0, window_end_ns - base_ns] and rounded to nanoseconds, hold a nonempty range;
 * false when the marks are reversed, empty or entirely outside (no selection). */
bool view_marks_to_range(double mark_start, double mark_end, uint64_t base_ns, uint64_t window_end_ns,
                         uint64_t *start_ns, uint64_t *end_ns);
/* True when the visible range [start, end] is the whole window [0, win_len]: not zoomed. */
bool view_range_is_fit(double start, double end, double win_len);

void view_select(ViewState *vs, const AggFuncKey *key);
void view_deselect(ViewState *vs);
bool view_is_selected(const ViewState *vs, const AggFuncKey *key);

#endif
