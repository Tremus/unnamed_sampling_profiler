#ifndef UI_VIEW_H
#define UI_VIEW_H

#include <stdbool.h>
#include <stdint.h>

#include <cui/cui.h>

#include "session/session.h"
#include "ui/view_state.h"

/* The view interface (plan 4.9). One file and one draw function per view.
 * Everything a view needs arrives in a ViewCtx; everything shared between
 * views lives in the ViewState inside it. A view keeps no copy of model data:
 * it reads the aggregates in the context and draws them again each frame. */

/* ViewState: the shared state, in view_state.h (no CUI types, so tests can use it). */

/* ----------------------------------------------------------------- context */

/* One frame's inputs, built by the app and passed to every draw function.
 * Results are the current ones from the app's AggLives and are NULL until the
 * first build arrives; all stay valid until the end of the frame (the app
 * folds and swaps only at the start of the next). A result whose h.serial is
 * not state->query serial of the same generation is the previous query's: it
 * is fine to draw while the new one builds (plan 4.4). */
typedef struct ViewCtx {
    cui_ctx              *ui;
    ViewState            *state;
    const Session        *session;   /* read only through the snapshot's counts */
    const SessionSnapshot *snap;     /* this frame's snapshot: nothing at or above its counts */
    struct Symbols       *symbols;   /* symbols.h: lookups never block */
    const AggResolver    *resolver;  /* the UI thread's resolver, for names and system flags */
    const AggProfile     *profile;   /* call tree, functions, caller/callee, flame graph, source */
    const AggWaits       *waits;     /* waits (always waiting mode) */
    const AggChart       *chart;     /* flame chart */
    const AggTimeline    *timeline;  /* timeline and its CPU graph */
    const AggSource      *source;    /* per-address hits of the selected function (AGG_LIVE_SOURCE, T4l); NULL until built; may be of a previous selection: compare func */
    struct Feed          *feed;      /* the helper connection: feed_send, feed_state, feed_last_reply (feed.h); NULL in no view run */
    bool                  screenshot; /* offscreen deterministic run: views read and write no user files and show synthetic data */
    uint32_t              rate_hz;    /* the sample rate chosen on the toolbar, for the next capture */
    uint32_t             *cmd_seq;    /* the app's command counter: a view sending a command uses ++*cmd_seq as its seq */
    bool                (*send)(void *user, const void *rec); /* send a command record through the app (app_send_command): a launch or attach after
                                                                the capture ended starts a new capture. Views never hold the helper connection. */
    void                 *send_user;
    uint32_t              reset_serial; /* +1 at every new capture and Clear; a view with per-session state compares it with its own copy, so a hidden tab resets when next drawn */
    bool                  stale;     /* the session is being cleared: results are NULL, read nothing */
    uint64_t              frame;
} ViewCtx;

/* ---------------------------------------------------------------- registry */

/* A panel. title is its tab text and identity in the saved layout, unique;
 * draw runs only while its tab is showing. default_open: shown in the first
 * run layout (others start closed and are opened from the View menu). */
typedef struct ViewDesc {
    const char *title;
    void      (*draw)(ViewCtx *vc);
    bool        default_open;
} ViewDesc;

/* One draw function per view, each in its own file. To add a view: declare it
 * here, add the file to CMakeLists.txt, add one line to k_views in app.c. */
void view_timeline_draw(ViewCtx *vc);
void view_call_tree_draw(ViewCtx *vc);
void view_functions_draw(ViewCtx *vc);
void view_caller_callee_draw(ViewCtx *vc);
void view_flame_draw(ViewCtx *vc);
void view_waits_draw(ViewCtx *vc);
void view_source_draw(ViewCtx *vc);
void view_launch_draw(ViewCtx *vc);
/* --target PATH: the executable or .app the Launch form starts with (before its first draw). */
void view_launch_set_target(const char *path);
/* Launch again (toolbar, after a capture ended): the last launch sent from the panel, resolved and sent again. */
bool view_launch_again_ready(void);
void view_launch_again(ViewCtx *vc);
void view_attach_draw(ViewCtx *vc);
void view_symbols_draw(ViewCtx *vc);

/* The body of a view with nothing to show yet: its name and one line of what
 * it will hold. */
void view_placeholder(ViewCtx *vc, const char *title, const char *what);

#endif
