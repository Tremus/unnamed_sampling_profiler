#ifndef UI_APP_H
#define UI_APP_H

#include <stdbool.h>
#include <stdint.h>

#include <cui/cui.h>
#include <cui/cui_app.h>

#include "session/session.h"

/* The application shell: the session and its feed, the symbols,
 * the live aggregates, the shared view state, and the frame that draws the
 * menu, toolbar, docked panels and status line. Windowed and screenshot runs
 * draw through the same app_frame. */

typedef struct {
    bool        fake;        /* start `profiler-helper --fake` and ingest its stream */
    const char *helper_path; /* the profiler-helper binary for --fake (default: next to this executable) */
    const char *socket_path; /* not fake: the helper's socket (default ipc_default_endpoint for this user) */
    const char *target;      /* --target: executable or .app the Launch form starts with (view_launch_set_target) */
    const char *view;        /* screenshot: show only this view, full window */
    bool        has_at;      /* screenshot: freeze the query's end at `at_s` seconds into the capture */
    double      at_s;
    bool        has_from;    /* screenshot: start the query's range `from_s` seconds into the capture (a selected range with --at) */
    double      from_s;
    bool        screenshot;  /* deterministic: no saved layout, aggregates settled before each frame */
    const char *flame_mode;  /* screenshot only: "chart" starts the flame view in its time-ordered mode (ignored otherwise) */
    const char *attach_filter; /* screenshot: initial text of the attach picker's name filter */
    const char *filter;      /* screenshot: initial filters, "hide-system,collapse-system,inlined,search=<text>" (filter_ids.h) */
    bool        clear;       /* screenshot: press Clear after the stream ended */
    uint32_t    rate_hz;     /* --rate: the rate the first capture asks for (0: RATE_HZ_DEFAULT) */
    uint32_t    captures;    /* screenshot: run this many captures one after the other in one app, each after the
                                previous one ended (0 and 1: one); later ones run at 500 Hz, so the count differs */
} AppOptions;

typedef struct App App;

/* host is the window's cui_app (woken when data arrives); NULL offscreen.
 * NULL when something cannot be set up (a message is on stderr). */
App *app_create(const AppOptions *opt, cui_app *host);
/* Shutdown in this order: workers, ingest thread, session. */
void app_destroy(App *a);

/* UI thread: send a command record (CMD_*, seq field set by the caller) to the
 * helper. A CMD_LAUNCH or CMD_ATTACH while the capture has ended (FEED_STOPPED)
 * starts a new capture instead: at the start of the next
 * frame the old session, results and feed are shut down in the order of 4.7 and
 * new ones are built, and the command goes to the new feed. In --fake runs the
 * command is dropped and a new synthetic capture starts at the toolbar's rate.
 * False when it could not be queued, or a new capture is already pending. */
bool app_send_command(App *a, const void *rec);
/* UI thread: start a new capture after the current one ended, without a command
 * (fake: a new synthetic capture; else a fresh connection, no launch). Same
 * rules as above. */
bool app_request_capture(App *a);
/* The current session, and how many have been started (1 for the first). */
const Session *app_session(const App *a);
uint32_t app_captures_started(const App *a);

/* One frame between cui_begin_frame and cui_end_frame (or inside cui_app_frame). */
void app_frame(App *a, cui_ctx *ui);
/* Window runs: write the dock layout to the user's config directory. Call
 * after the loop, before cui_app_destroy. */
void app_save_layout(App *a, cui_ctx *ui);

/* Screenshot runs: wait for the fake stream to end (up to ~20 s), apply --at,
 * render `frames` frames offscreen at width x height points and write a PNG.
 * Returns 0 on success. */
int app_screenshot(App *a, const char *png_path, int width, int height);

#endif
