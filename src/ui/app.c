#include "ui/app.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <process.h> /* _getpid: the --gui-pid of an elevated helper start */
#endif

#include <cui/cui_icons.h>
#include <cui/cui_render.h>

#include "base/atomic.h"
#include "capture/backend.h"
#include "base/os_proc.h"
#include "base/os_thread.h"
#include "base/os_user.h"
#include "ipc/protocol.h"
#include "ipc/transport.h"
#include "session/agg_live.h"
#include "session/agg_resolver.h"
#include "session/session.h"
#include "symbols/symbols.h"
#include "ui/config_dir.h"
#include "ui/feed.h"
#include "ui/filter_bar.h"
#include "ui/filter_ids.h"
#include "ui/notices.h"
#include "ui/rate_label.h"
#include "ui/view.h"
#include "ui/view_attach.h"
#include "ui/view_flame.h"
#include "ui/view_symbols.h"

#define SESSION_RESERVE ((size_t)16 << 30)
#define LAYOUT_FILE     "layout.txt"
#define LAYOUT_MAX      4096
#define VIEWS_MAX       32
#define LIVES           5               /* every AggLiveKind, AGG_LIVE_SOURCE last */

/* The panels, in the order of the View menu. Add a view with one line here. */
static const ViewDesc k_views[] = {
    { "Timeline",      view_timeline_draw,      true },
    { "Call tree",     view_call_tree_draw,     true },
    { "Functions",     view_functions_draw,     true },
    { "Caller/callee", view_caller_callee_draw, true },
    { "Flame graph",   view_flame_draw,         true },
    { "Waits",         view_waits_draw,         true },
    { "Source",        view_source_draw,        true },
    { "Launch",        view_launch_draw,        true  },
    { "Attach",        view_attach_draw,        false },
    { "Symbols",       view_symbols_draw,       false },
};
#define VIEW_COUNT (sizeof k_views / sizeof k_views[0])

/* First run layout: the timeline across the top, the call tree and functions
 * below it on the left, the flame graph, caller/callee, waits and source on
 * the right. Views not named here join the largest leaf. */
static const char k_default_layout[] =
    "dock1 v0.25([*Timeline],v0.72(h0.5([*Launch,Call tree],[*Functions]),h0.4([*Flame graph],h0.5([*Caller/callee],h0.5([*Waits],[*Source])))))";

struct App {
    bool         again_pending; /* the toolbar asked for Launch again */
    AppOptions   opt;
    cui_app     *host;
    Symbols     *symbols;
    Session     *session;
    Feed        *feed;
    AggSymResolver *ui_res;           /* the UI thread's resolver */
    AggSymResolver *worker_res[LIVES];
    AggResolver  shim_res[LIVES + 1]; /* screenshot copies of the resolvers (see shimmed) */
    AggLive     *live[LIVES];         /* indexed by AggLiveKind */
    ViewState    state;
    uint32_t     applied_gen;         /* query_gen last posted to the lives */
    uint32_t     applied_list_gen;    /* list_gen last posted to the timeline (it reads only the lists) */
    uint32_t     filter_epoch;        /* session epoch the thread, process and module filter ids belong to */
    bool         open[VIEWS_MAX];
    bool         layout_loaded;
    uint64_t     frame;
    char         layout[LAYOUT_MAX];  /* the layout to start from */
    bool         only_view;           /* --view: one panel fills the window */
    /* capture controls */
    uint32_t     rate_hz;             /* the rate the user chose; the session's once capturing */
    bool         rate_edited;         /* the user changed rate_hz since this session opened */
    uint32_t     rate_prev;           /* rate_hz before the set-rate in flight, put back if it is refused */
    uint32_t     rate_wait_seq;       /* seq of the CMD_SET_RATE whose reply is outstanding; 0 none */
    bool         helper_starting;     /* Windows: "Start helper" was clicked and the feed has not answered yet */
    uint32_t     helper_attempts;     /* feed_attempts() when it was clicked */
    uint32_t     cmd_seq;             /* last command seq sent */
    uint32_t     watch_seq;           /* the command whose reply we report if it failed; 0 none */
    char         watch_what[64];
    char         watch_state[96];     /* what BACKEND_ERR_STATE means for that command */
    Notice       failed;              /* the failed command's notice */
    bool         has_failed;
    bool         clear_pending;       /* Clear was pressed: start the protocol at the next frame */
    uint32_t     clear_wait;          /* epoch the clear waits for; 0 when none is running */
    /* new capture */
    uint32_t     capture_id;          /* sessions started so far: SessionEnv.capture_id, GUI-wide */
    bool         restart_pending;     /* a new capture starts at the next frame */
    void        *restart_cmd;         /* its CMD_LAUNCH or CMD_ATTACH (malloc), or NULL */
    uint32_t     reset_serial;        /* +1 at every new capture and Clear: views drop per-session state when it changes */
    bool         fresh;               /* the next frame is drawn stale once: views reset their per-session state */
};

/* Screenshots only: the synthetic stream's libraries live under /fake/lib, which
 * the symbols layer (rightly) does not call system libraries, so "hide system
 * libraries" would show nothing. The screenshot's resolvers answer is_system
 * true also for the synthetic libc, pthread and libm. Everything else is the
 * real resolver's. */
static bool (*g_real_is_system)(void *ctx, SymModule m);
static Symbols *g_shim_symbols;

static bool fake_is_system(void *ctx, SymModule m)
{
    if (g_real_is_system(ctx, m)) return true;
    SymModuleInfo mi;
    if (!g_shim_symbols->ops->module_info(g_shim_symbols, m, &mi)) return false;
    return strncmp(mi.path, "/fake/lib/libsystem", 19) == 0 || strncmp(mi.path, "/fake/lib/libpthread", 20) == 0 ||
           strncmp(mi.path, "/fake/lib/libm_", 15) == 0;
}

/* The resolver the workers and the UI use: the real one, or in a screenshot a copy with the shim. */
static const AggResolver *shimmed(App *a, AggResolver *slot, const AggResolver *real)
{
    if (!a->opt.screenshot) return real;
    *slot = *real;
    if (!g_shim_symbols) { /* set once: the workers read these while frames run */
        g_real_is_system = real->is_system;
        g_shim_symbols = a->symbols;
    }
    slot->is_system = fake_is_system;
    return slot;
}

static void wake_host(void *user)
{
    App *a = user;
    if (a->host) cui_app_wake(a->host);
}

static void notify_wake(void *user) { wake_host(user); }

/* ---------------------------------------------------------------- setup */

static void normalize(const char *s, char *out, size_t cap)
{
    size_t n = 0;
    for (; *s && n + 1 < cap; s++)
        if (isalnum((unsigned char)*s)) out[n++] = (char)tolower((unsigned char)*s);
    out[n] = 0;
}

/* A view named on the command line: its normalized title starts with the
 * normalized name ("call-tree", "flame"). -1 when none does. */
static int find_view(const char *name)
{
    char want[64], have[64];
    normalize(name, want, sizeof want);
    if (!want[0]) return -1;
    for (size_t i = 0; i < VIEW_COUNT; i++) {
        normalize(k_views[i].title, have, sizeof have);
        if (strncmp(have, want, strlen(want)) == 0) return (int)i;
    }
    return -1;
}

/* SessionEnv.process_name: the program's file name of a process outside the
 * target, from the OS. 0 when it cannot be read. */
static uint32_t app_process_name(void *user, uint32_t pid, char *buf, uint32_t cap)
{
    (void)user;
    char path[1024];
    if (os_proc_image_path(pid, path, sizeof path) != OS_OK) return 0;
    const char *name = path;
    for (const char *c = path; *c; c++)
        if (*c == '/' || *c == '\\') name = c + 1;
    size_t n = strlen(name);
    if (n > cap) n = cap;
    memcpy(buf, name, n);
    return (uint32_t)n;
}

/* One session with its resolvers, results and feed. epoch_base is
 * the session's first epoch: it keeps rising across sessions, so a view that
 * resets when the epoch changes also resets for a new session. On false the
 * parts built so far stay in `a` for close_session. */
static bool open_session(App *a, uint32_t epoch_base)
{
    a->rate_edited = false;
    a->rate_wait_seq = 0;
    a->helper_starting = false;
    a->session = calloc(1, sizeof *a->session);
    if (!a->session) return false;
    SessionEnv env;
    memset(&env, 0, sizeof env);
    env.symbols = a->symbols;
    env.capture_id = ++a->capture_id; /* A GUI-wide counter, never reused */
    if (!a->opt.fake) env.process_name = app_process_name; /* a fake stream's pids are not real ones */
    if (!session_init(a->session, SESSION_RESERVE, &env)) {
        fprintf(stderr, "profiler: cannot reserve session memory\n");
        free(a->session);
        a->session = NULL;
        return false;
    }
    /* no thread touches the session yet */
    atomic_store_release_u32(&a->session->epoch, epoch_base);
    atomic_store_release_u32(&a->session->clear_request, epoch_base);

    a->ui_res = agg_sym_resolver_create(a->symbols, a->session);
    if (!a->ui_res) return false;
    for (int k = 0; k < LIVES; k++) {
        a->worker_res[k] = agg_sym_resolver_create(a->symbols, a->session);
        if (!a->worker_res[k]) return false;
        a->live[k] = agg_live_create((AggLiveKind)k, a->session, shimmed(a, &a->shim_res[k], agg_sym_resolver(a->worker_res[k])),
                                     notify_wake, a);
        if (!a->live[k]) return false;
    }
    for (int k = 0; k < LIVES; k++) agg_live_set_query(a->live[k], &a->state.query);
    a->applied_gen = a->state.query_gen;
    a->applied_list_gen = a->state.list_gen;
    a->filter_epoch = session_epoch(a->session);

    a->feed = feed_create(a->session, wake_host, a);
    return a->feed != NULL;
}

/* Shutdown in this order: workers and results, the ingest thread
 * (which also closes the connection and reaps a helper this feed spawned), the
 * resolvers, the session. The Symbols instance outlives it. Safe on a part-built
 * or already closed set. */
static void close_session(App *a)
{
    for (int k = 0; k < LIVES; k++) {
        agg_live_destroy(a->live[k]);
        a->live[k] = NULL;
    }
    feed_destroy(a->feed);
    a->feed = NULL;
    for (int k = 0; k < LIVES; k++) {
        agg_sym_resolver_destroy(a->worker_res[k]);
        a->worker_res[k] = NULL;
    }
    agg_sym_resolver_destroy(a->ui_res);
    a->ui_res = NULL;
    if (a->session) {
        session_release(a->session);
        free(a->session);
        a->session = NULL;
    }
}

/* Point the new feed at a helper. Fake: a fresh `profiler-helper --fake --once`
 * per capture, which launches the synthetic target itself, so cmd is ignored.
 * Else the helper's socket and, if there is one, the command; the feed sends it
 * as soon as the hello exchange is done. */
static bool begin_capture(App *a, const void *cmd)
{
    if (a->opt.fake) {
        const char *hp = a->opt.helper_path ? a->opt.helper_path : "profiler-helper";
        if (!feed_start_fake(a->feed, hp, a->rate_hz)) {
            fprintf(stderr, "profiler: cannot start %s --fake\n", hp);
            return false;
        }
        return true;
    }
    char path[IPC_ENDPOINT_MAX];
    if (a->opt.socket_path) snprintf(path, sizeof path, "%s", a->opt.socket_path);
    else {
        OsUser me;
        if (os_user_current(&me) != OS_OK) return false;
        bool ok = ipc_default_endpoint(&me, path, sizeof path);
        os_user_release(&me);
        if (!ok) return false;
    }
    if (!feed_connect(a->feed, path)) return false;
    if (cmd && !feed_send(a->feed, cmd)) return false;
    return true;
}

/* ---------------------------------------------------------- new capture */

bool app_request_capture(App *a)
{
    if (a->restart_pending || feed_state(a->feed) != FEED_STOPPED) return false;
    a->restart_pending = true;
    wake_host(a);
    return true;
}

bool app_send_command(App *a, const void *rec)
{
    const RecordHeader *h = rec;
    if (!feed_record_ok(rec)) return false;
    bool starts = h->type == CMD_LAUNCH || h->type == CMD_ATTACH;
    if (!starts || feed_state(a->feed) != FEED_STOPPED) return feed_send(a->feed, rec);
    if (a->restart_pending) return false;
    void *copy = malloc(h->size);
    if (!copy) return false;
    memcpy(copy, rec, h->size);
    a->restart_cmd = copy;
    a->restart_pending = true;
    wake_host(a);
    return true;
}

static bool send_from_view(void *user, const void *rec) { return app_send_command(user, rec); }

/* The capture has ended and the user starts another.
 * UI thread, at the start of a frame: nothing holds a result or the session.
 *   1. Shut the old set down as close_session does (lives, feed, session).
 *   2. Symbols: trim with an empty keep list. No session is open, so every
 *      table is dropped; modules seen again are read again.
 *   3. The ids of the old session mean nothing in the new one, so the view
 *      state is reset the way Clear resets it, and a little more: the thread,
 *      process and module lists are emptied, the selected function is dropped,
 *      the range is the whole capture following the present. Kept: mode, flags
 *      and search text (the query), follow, layout, panel choices, the rate.
 *   4. Build the new session, results and feed (open_session), then point the
 *      feed at the helper (begin_capture).
 * If open_session fails there is no session to draw and the process ends; if
 * only begin_capture fails the empty session stays and a notice says so. */
static void restart_capture(App *a)
{
    void *cmd = a->restart_cmd;
    a->restart_cmd = NULL;
    a->restart_pending = false;
    uint32_t base = session_epoch(a->session) + 1u;

    close_session(a);
    a->symbols->ops->trim(a->symbols, NULL, 0);

    view_filters_reset_lists(&a->state);
    view_deselect(&a->state);
    view_set_range(&a->state, 0, SESSION_TIME_OPEN);
    a->clear_pending = false;
    a->clear_wait = 0;
    a->has_failed = false;
    if (a->opt.fake) a->watch_seq = 0; /* the command is dropped: no reply will come */

    a->reset_serial++;
    if (!open_session(a, base)) {
        fprintf(stderr, "profiler: cannot start a new capture\n");
        free(cmd);
        app_destroy(a);
        exit(1);
    }
    if (!begin_capture(a, cmd)) { /* the new session stays, empty, and says so */
        a->failed.severity = NOTICE_ERROR;
        snprintf(a->failed.text, sizeof a->failed.text, "Could not start the new capture: no connection to the helper.");
        a->has_failed = true;
    }
    free(cmd);
    a->fresh = true;
    wake_host(a);
}

const Session *app_session(const App *a) { return a->session; }
uint32_t app_captures_started(const App *a) { return a->capture_id; }

App *app_create(const AppOptions *opt, cui_app *host)
{
    App *a = calloc(1, sizeof *a);
    if (!a) return NULL;
    a->opt = *opt;
    a->host = host;
    a->rate_hz = opt->rate_hz ? opt->rate_hz : RATE_HZ_DEFAULT;
    a->cmd_seq = 100; /* above the seqs the feed uses itself (its fake launch is 1) */
    view_attach_configure(opt->screenshot, opt->attach_filter);
    view_launch_set_target(opt->target);
    view_flame_configure(opt->screenshot, opt->flame_mode);
    view_state_init(&a->state);
    if (opt->filter) { /* screenshot only (main.c refuses it otherwise) */
        FilterSpec fs;
        if (!filter_spec_parse(opt->filter, &fs)) {
            fprintf(stderr, "profiler: bad --filter \"%s\" (hide-system, collapse-system, inlined, search=<text>)\n", opt->filter);
            goto fail;
        }
        view_set_flags(&a->state, a->state.query.flags | fs.flags);
        if (fs.has_search) {
            uint32_t len;
            const char *t = filter_search_trim(fs.search, &len);
            view_set_search(&a->state, t, len);
        }
    }

    for (size_t i = 0; i < VIEW_COUNT; i++) a->open[i] = k_views[i].default_open;
    snprintf(a->layout, sizeof a->layout, "%s", k_default_layout);
    if (opt->view) {
        int v = find_view(opt->view);
        if (v < 0) {
            fprintf(stderr, "profiler: no view named \"%s\"\n", opt->view);
            goto fail;
        }
        for (size_t i = 0; i < VIEW_COUNT; i++) a->open[i] = (int)i == v;
        snprintf(a->layout, sizeof a->layout, "dock1 [*%s]", k_views[v].title);
        a->only_view = true;
    }

    a->symbols = symbols_create(notify_wake, a);
    if (!a->symbols) goto fail;
    view_symbols_init(a->symbols, opt->screenshot);
    if (!open_session(a, 0)) goto fail;
    if (!begin_capture(a, NULL)) goto fail;
    return a;
fail:
    app_destroy(a);
    return NULL;
}

void app_destroy(App *a)
{
    if (!a) return;
    close_session(a);
    free(a->restart_cmd);
    if (a->symbols) a->symbols->ops->destroy(a->symbols);
    view_state_free(&a->state);
    free(a);
}

/* ---------------------------------------------------------------- frame */

static const char *state_text(App *a, cui_tone *tone, char *buf, size_t cap)
{
    *tone = CUI_TONE_NEUTRAL;
    switch (feed_state(a->feed)) {
    case FEED_IDLE:
    case FEED_CONNECTING: return "Looking for the capture helper";
    case FEED_NO_HELPER:
        feed_message(a->feed, buf, (uint32_t)cap);
        *tone = CUI_TONE_DANGER;
        return buf[0] ? buf : "No capture helper is running";
    case FEED_CONNECTED: return "Helper connected, no capture yet";
    case FEED_CAPTURING:
        return atomic_load_acquire_u32(&a->session->state) == CAPTURE_PAUSED ? "Capture paused" : "Capturing";
    case FEED_STOPPED: return "Capture stopped";
    case FEED_LOST_HELPER:
        feed_message(a->feed, buf, (uint32_t)cap);
        *tone = CUI_TONE_DANGER;
        return buf[0] ? buf : "The helper went away";
    }
    return "";
}

#ifdef _WIN32
/* The helper's file: beside this executable. --helper is for the fake helper only; an
 * elevated start never takes a path from the command line. */
static bool helper_file(char *buf, size_t cap)
{
    if (os_proc_self_path(buf, cap) != OS_OK) return false;
    size_t n = strlen(buf);
    while (n > 0 && buf[n - 1] != '/' && buf[n - 1] != '\\') n--;
    return snprintf(buf + n, cap - n, "profiler-helper.exe") < (int)(cap - n);
}

/* The "Start helper" item: one UAC prompt, then the feed looks for the
 * helper again. Blocks the UI thread while the prompt is open. */
static void start_helper(App *a)
{
    char path[1100];
    /* Hidden console; --gui-pid: the helper ends when this GUI does, so no invisible
     * helper is left behind. */
    char params[48];
    snprintf(params, sizeof params, "--gui-pid %d", _getpid());
    OsError e = helper_file(path, sizeof path) ? os_proc_start_elevated(path, params) : OS_ERR_TOO_LONG;
    if (e == OS_OK) {
        a->has_failed = false;
        a->helper_attempts = feed_attempts(a->feed);
        a->helper_starting = begin_capture(a, NULL);
        return;
    }
    a->failed.severity = NOTICE_ERROR;
    snprintf(a->failed.text, sizeof a->failed.text, "%s",
             e == OS_ERR_DENIED ? "The helper was not started: the elevation prompt was declined."
           : e == OS_ERR_NOT_FOUND ? "The helper was not started: profiler-helper.exe is not next to the profiler."
           : "The helper could not be started.");
    a->has_failed = true;
}
#endif

static void status_line(App *a, cui_ctx *ui, const SessionSnapshot *snap)
{
    char msg[256], text[96];
    cui_tone tone;
    const char *st = state_text(a, &tone, msg, sizeof msg);
    cui_status_bar(ui, "status") {
        cui_status_bar_text(ui, st, .tone = tone);
#ifdef _WIN32
        /* clear once the feed has looked: it left no-helper, or failed again (the attempt count moved) */
        if (feed_state(a->feed) != FEED_NO_HELPER || feed_attempts(a->feed) != a->helper_attempts) a->helper_starting = false;
        if (feed_state(a->feed) == FEED_NO_HELPER && !a->opt.fake && !a->helper_starting &&
            cui_status_bar_item(ui, "Start helper", .tooltip = "Run profiler-helper.exe elevated (one administrator prompt), then connect"))
            start_helper(a);
#endif
        cui_status_bar_spacer(ui);
        snprintf(text, sizeof text, "%u threads###threads", snap->threads);
        cui_status_bar_text(ui, text);
        snprintf(text, sizeof text, "%u waits###waits", snap->wait_samples);
        cui_status_bar_text(ui, text);
        snprintf(text, sizeof text, "%u samples###samples", snap->cpu_samples);
        cui_status_bar_text(ui, text);
    }
}

/* ------------------------------------------------- capture controls */

#define k_rates ui_rates
#define k_rate_names ui_rate_names
#define RATE_COUNT UI_RATE_COUNT

/* Send a command and remember it, so a refusal from the helper is shown. */
static bool send_cmd(App *a, void *rec, const char *what, const char *state_why)
{
    uint32_t seq = ++a->cmd_seq; /* one counter for every command, the launch panel's included */
    memcpy((char *)rec + sizeof(RecordHeader), &seq, sizeof seq); /* every command's first field */
    if (!app_send_command(a, rec)) {
        a->failed.severity = NOTICE_ERROR;
        snprintf(a->failed.text, sizeof a->failed.text, "Could not %s: too many commands are waiting to be sent.", what);
        a->has_failed = true;
        return false;
    }
    a->watch_seq = seq;
    snprintf(a->watch_what, sizeof a->watch_what, "%s", what);
    snprintf(a->watch_state, sizeof a->watch_state, "%s", state_why);
    a->has_failed = false;
    return true;
}

static void send_simple(App *a, uint16_t type, const char *what, const char *state_why)
{
    CmdSimple m;
    memset(&m, 0, sizeof m);
    m.h.size = sizeof m;
    m.h.type = type;
    send_cmd(a, &m, what, state_why);
}

static bool send_rate(App *a, uint32_t hz)
{
    CmdSetRate m;
    memset(&m, 0, sizeof m);
    m.h.size = sizeof m;
    m.h.type = CMD_SET_RATE;
    m.rate_hz = hz;
    return send_cmd(a, &m, "change the sample rate", "no capture is running");
}

static void send_attach(App *a, uint32_t pid)
{
    CmdAttach m;
    memset(&m, 0, sizeof m);
    m.h.size = sizeof m;
    m.h.type = CMD_ATTACH;
    m.rate_hz = a->rate_hz;
    m.flags = CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN;
    m.pid = pid;
    char what[64];
    snprintf(what, sizeof what, "attach to process %u", (unsigned)pid);
    send_cmd(a, &m, what, "a capture is already running");
}

/* True while a capture is running or paused and the helper can be told things. */
static bool capture_live(App *a)
{
    return feed_state(a->feed) == FEED_CAPTURING && atomic_load_acquire_u32(&a->session->stop_reason) == 0;
}

static void capture_controls(App *a, cui_ctx *ui)
{
    bool live = capture_live(a) && !a->clear_wait;
    bool again_ok = feed_state(a->feed) == FEED_STOPPED && !a->restart_pending && view_launch_again_ready();
    bool paused = atomic_load_acquire_u32(&a->session->state) == CAPTURE_PAUSED;
    FeedState fs = feed_state(a->feed);

    cui_toolbar_separator(ui);
    if (cui_toolbar_button(ui, NULL, .label = paused ? "Resume" : "Pause", .disabled = !live,
                           .tooltip = paused ? "Resume sampling" : "Stop sampling; the target keeps running"))
        {
            if (paused) send_simple(a, CMD_RESUME, "resume", "the capture is not paused");
            else send_simple(a, CMD_PAUSE, "pause", "no capture is running, or it is already paused");
        }
    if (cui_toolbar_button(ui, NULL, .label = "Stop", .disabled = !live,
                           .tooltip = "End the capture; a program launched from here is stopped too"))
        send_simple(a, CMD_STOP, "stop the capture", "no capture is running");
    if (cui_toolbar_button(ui, NULL, .label = "Launch again", .disabled = !again_ok,
                           .tooltip = "Start a new capture of the last program launched from the Launch panel"))
        a->again_pending = true;
    bool can_clear = (fs == FEED_CAPTURING || fs == FEED_STOPPED) && !a->clear_wait && !a->clear_pending;
    if (cui_toolbar_button(ui, NULL, .label = "Clear", .disabled = !can_clear,
                           .tooltip = "Discard everything recorded so far; the capture goes on"))
        a->clear_pending = true;

    /* the rate in effect while capturing, else the one the next capture will use. When the
     * system clamps, the control stays at the rate asked and its label says the one applied. */
    bool shows_session = fs == FEED_CAPTURING || (fs == FEED_STOPPED && !a->rate_edited);
    uint32_t hz = shows_session ? atomic_load_acquire_u32(&a->session->rate_hz) : a->rate_hz;
    bool clamped = shows_session && ui_rate_is_clamped(a->rate_hz, hz, a->rate_wait_seq != 0);
    const char *names[RATE_COUNT];
    char eff[16], tip[160];
    for (size_t i = 0; i < RATE_COUNT; i++) names[i] = k_rate_names[i];
    const char *tooltip = "Samples per second per thread (1 kHz default, up to 10 kHz)";
    int idx = ui_rate_index(a->rate_hz);
    if (idx < 0) idx = 2; /* not reachable: rate_hz only takes values from the list */
    if (clamped) {
        ui_rate_short_label(hz, eff, sizeof eff);
        names[idx] = eff;
        ui_rate_tooltip(a->rate_hz, hz, tip, sizeof tip);
        tooltip = tip;
    }
    /* also after a capture ended: Launch and Attach start the next one at this rate (nothing is sent) */
    bool rate_ok = fs == FEED_CONNECTED || live || (fs == FEED_STOPPED && !a->restart_pending);
    if (cui_toolbar_cycle(ui, "rate", names, (int)RATE_COUNT, &idx, .disabled = !rate_ok,
                          .tooltip = tooltip)) {
        uint32_t prev = a->rate_hz;
        a->rate_hz = k_rates[idx];
        a->rate_edited = true;
        if (live) {
            a->rate_prev = prev;
            if (send_rate(a, a->rate_hz)) a->rate_wait_seq = a->cmd_seq;
            else a->rate_hz = prev;
        }
    }
}

/* Under the toolbar: what the user must know about the capture. */
static void notices_row(App *a, cui_ctx *ui, const SessionSnapshot *snap, bool stale)
{
    Notice n[NOTICES_MAX + 1];
    uint32_t k = stale ? 0 : notices_collect(a->session, snap, n, NOTICES_MAX);
    uint32_t seq;
    int32_t status;
    if (a->rate_wait_seq && feed_last_reply(a->feed, &seq, &status) && seq >= a->rate_wait_seq) {
        /* the set-rate was answered (or a later reply overwrote it: then assume it was taken) */
        if (seq == a->rate_wait_seq && status != 0) a->rate_hz = a->rate_prev;
        a->rate_wait_seq = 0;
    }
    if (a->watch_seq && feed_last_reply(a->feed, &seq, &status) && seq == a->watch_seq) {
        a->has_failed = notice_command_failed(a->watch_what, a->watch_state, status, &a->failed) != 0;
        a->watch_seq = 0;
    }
    if (a->has_failed && k < NOTICES_MAX + 1) n[k++] = a->failed;
    if (k == 0) return;
    cui_row(ui, .pad = 6, .gap = 8, .width = CUI_FILL, .align = CUI_ALIGN_CENTER) {
        for (uint32_t i = 0; i < k; i++) {
            cui_tone tone = n[i].severity == NOTICE_ERROR ? CUI_TONE_DANGER
                          : n[i].severity == NOTICE_WARNING ? CUI_TONE_WARNING : CUI_TONE_INFO;
            cui_push_id_int(ui, (int)i);
            cui_badge(ui, n[i].text, .tone = tone, .dot = true);
            cui_pop_id(ui);
        }
    }
}

/* Clear, UI thread, before anything reads the session
 * this frame. Returns true while the ingest thread has not yet advanced the
 * epoch: the frame draws with stale set and reads nothing. */
static bool clear_step(App *a)
{
    if (a->clear_pending && !a->clear_wait) {
        a->clear_pending = false;
        a->reset_serial++;
        SessionSnapshot snap;
        session_snapshot(a->session, &snap);
        for (int k = 0; k < LIVES; k++) agg_live_drop(a->live[k]);
        SymModule *keep = snap.modules ? malloc((size_t)snap.modules * sizeof *keep) : NULL;
        uint32_t nkeep = 0;
        if (keep || !snap.modules) {
            for (uint32_t i = 0; i < snap.modules; i++) keep[nkeep++] = session_module(a->session, i)->sym;
            a->symbols->ops->trim(a->symbols, keep, nkeep);
        }
        free(keep);
        a->clear_wait = session_request_clear(a->session);
    }
    if (!a->clear_wait) return false;
    if (session_epoch(a->session) != a->clear_wait) {
        wake_host(a); /* keep frames coming until the ingest thread has cleared */
        return true;
    }
    a->clear_wait = 0;
    /* the whole new capture, following the present */
    view_set_range(&a->state, 0, SESSION_TIME_OPEN);
    for (int k = 0; k < LIVES; k++) agg_live_rebuild(a->live[k]);
    return false;
}

static void toolbar(App *a, cui_ctx *ui, const SessionSnapshot *snap)
{
    ViewState *vs = &a->state;
    cui_toolbar(ui, "toolbar") {
        static const char *const modes[] = { "On CPU", "Waiting" };
        int mode = vs->query.mode == QUERY_WAITING ? 1 : 0;
        if (cui_toolbar_cycle(ui, "mode", modes, 2, &mode, .tooltip = "Time shown: on CPU or waiting"))
            view_set_mode(vs, mode ? QUERY_WAITING : QUERY_ON_CPU);
        cui_toolbar_separator(ui);
        bool follow = vs->follow;
        cui_toolbar_button(ui, NULL, .label = "Follow", .toggle = &follow,
                           .tooltip = "Follow the present while recording, or freeze the view");
        if (follow != vs->follow) view_set_follow(vs, follow, snap->time_ns);
        capture_controls(a, ui);
    }
}

static void menu_bar(App *a, cui_ctx *ui)
{
    cui_menu_bar(ui, "menu") {
        cui_menu_bar_menu(ui, "View") {
            for (size_t i = 0; i < VIEW_COUNT; i++)
                if (cui_menu_item(ui, k_views[i].title, .checked = a->open[i])) a->open[i] = !a->open[i];
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "Reset layout")) {
                for (size_t i = 0; i < VIEW_COUNT; i++) a->open[i] = k_views[i].default_open;
                cui_dock_load(ui, "main", k_default_layout);
            }
        }
    }
}

/* Post a changed query to every live result, and keep the
 * timeline's window on the capture. */
static void update_lives(App *a, cui_ctx *ui, const SessionSnapshot *snap)
{
    ViewState *vs = &a->state;
    if (vs->query_gen != a->applied_gen) {
        /* The timeline reads only the thread and process lists: a range, mode or
         * flag change must not restart its whole-capture build every drag frame. */
        for (int k = 0; k < LIVES; k++)
            if (k != AGG_LIVE_TIMELINE || vs->list_gen != a->applied_list_gen)
                agg_live_set_query(a->live[k], &vs->query);
        a->applied_gen = vs->query_gen;
        a->applied_list_gen = vs->list_gen;
    }
    /* the Source view's AggSource follows the selection; an unchanged one is a no-op */
    bool sel = vs->has_selected && !(vs->selected.flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED));
    agg_live_set_func(a->live[AGG_LIVE_SOURCE], sel ? &vs->selected : NULL);
    if (snap->time_ns) {
        /* The timeline always shows the whole capture; the query's range is the
         * selection drawn on it. Its width is the Timeline panel's, once known. */
        uint64_t start = a->session->capture.start_ns;
        uint64_t end = snap->time_ns;
        if (end <= start) end = start + 1;
        uint32_t px = vs->timeline_px ? vs->timeline_px : (uint32_t)cui_viewport_size(ui).x;
        agg_live_set_window(a->live[AGG_LIVE_TIMELINE], start, end, px);
    }
    if (a->opt.screenshot)
        for (int k = 0; k < LIVES; k++) agg_live_wait_idle(a->live[k]);
}

void app_frame(App *a, cui_ctx *ui)
{
    if (!a->layout_loaded) {
        a->layout_loaded = true;
        char saved[LAYOUT_MAX];
        if (!a->opt.screenshot && !a->only_view && ui_config_read(LAYOUT_FILE, saved, sizeof saved))
            cui_dock_load(ui, "main", saved); /* malformed: the default stays */
    }

    if (a->restart_pending) restart_capture(a);
    SessionSnapshot snap;
    bool stale = clear_step(a) || a->fresh;
    a->fresh = false;
    if (stale) memset(&snap, 0, sizeof snap);
    else {
        session_snapshot(a->session, &snap);
        /* thread, process and module ids are indices of one epoch */
        uint32_t epoch = session_epoch(a->session);
        if (epoch != a->filter_epoch) {
            a->filter_epoch = epoch;
            view_filters_reset_lists(&a->state);
        }
        update_lives(a, ui, &snap);
    }
    const AggResolver *res = shimmed(a, &a->shim_res[LIVES], agg_sym_resolver(a->ui_res));

    ViewCtx vc;
    memset(&vc, 0, sizeof vc);
    vc.ui = ui;
    vc.state = &a->state;
    vc.session = a->session;
    vc.snap = &snap;
    vc.symbols = a->symbols;
    vc.resolver = res;
    vc.profile = stale ? NULL : agg_live_frame(a->live[AGG_LIVE_PROFILE], &snap, res);
    vc.waits = stale ? NULL : agg_live_frame(a->live[AGG_LIVE_WAITS], &snap, res);
    vc.chart = stale ? NULL : agg_live_frame(a->live[AGG_LIVE_CHART], &snap, res);
    vc.timeline = stale ? NULL : agg_live_frame(a->live[AGG_LIVE_TIMELINE], &snap, res);
    vc.source = stale ? NULL : agg_live_frame(a->live[AGG_LIVE_SOURCE], &snap, res);
    vc.frame = a->frame++;
    vc.stale = stale;
    vc.feed = a->feed;
    vc.rate_hz = a->rate_hz;
    vc.cmd_seq = &a->cmd_seq;
    vc.reset_serial = a->reset_serial;
    vc.send = send_from_view;
    vc.send_user = a;
    vc.screenshot = a->opt.screenshot;

    if (a->restart_pending) view_attach_set_enabled(false, "A new capture is starting.");
    else if (feed_state(a->feed) == FEED_CONNECTED || feed_state(a->feed) == FEED_STOPPED) view_attach_set_enabled(true, "");
    else {
        char msg[256];
        feed_message(a->feed, msg, sizeof msg);
        view_attach_set_enabled(false, feed_state(a->feed) == FEED_NO_HELPER && msg[0] ? msg
            : feed_state(a->feed) == FEED_CAPTURING ? "A capture is running."
            : "Waiting for the capture helper.");
    }

    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .gap = 0) {
        if (!a->only_view) {
            menu_bar(a, ui);
            toolbar(a, ui, &snap);
            view_filter_bar_draw(&vc);
            notices_row(a, ui, &snap, stale);
        }
        cui_dockspace_begin(ui, "main", .layout = a->layout, .min_panel_height = 60, .shortcuts = true);
        for (size_t i = 0; i < VIEW_COUNT; i++) {
            if (!a->open[i] && a->only_view) continue;
            if (cui_dock_panel_begin(ui, k_views[i].title, a->only_view ? NULL : &a->open[i])) {
                k_views[i].draw(&vc);
                cui_dock_panel_end(ui);
            }
        }
        cui_dockspace_end(ui);
        uint32_t attach_pid;
        if (view_attach_take_request(&attach_pid)) send_attach(a, attach_pid);
        if (a->again_pending) {
            a->again_pending = false;
            view_launch_again(&vc);
        }
        status_line(a, ui, &snap);
    }
}

void app_save_layout(App *a, cui_ctx *ui)
{
    char buf[LAYOUT_MAX];
    if (a->opt.screenshot || a->only_view) return;
    size_t n = cui_dock_save(ui, "main", buf, sizeof buf);
    if (n > 0 && n < sizeof buf) ui_config_write(LAYOUT_FILE, buf);
}

/* ----------------------------------------------------------- screenshot */

/* Screenshots must show names, not module+0x1234: ask for every registered
 * module (offset 0 queues its read) and wait, up to 10 s (then the screenshot fails), until none is queued
 * or being read. The AggLives then regroup on the generation change, which
 * update_lives waits for each frame. */
static bool settle_symbols(App *a)
{
    for (int i = 0; i < 1000; i++) {
        bool busy = false;
        uint32_t n = a->symbols->ops->module_count(a->symbols);
        for (uint32_t m = 1; m <= n; m++) {
            SymModuleInfo mi;
            if (!a->symbols->ops->module_info(a->symbols, m, &mi)) continue;
            if (mi.state == SYM_STATE_UNREAD) {
                SymLookup lk;
                a->symbols->ops->lookup(a->symbols, m, 0, 0, &lk);
                busy = true;
            } else if (mi.state != SYM_STATE_DONE) busy = true;
        }
        if (!busy) return true;
        os_sleep_ms(10);
    }
    return false;
}

int app_screenshot(App *a, const char *png_path, int width, int height)
{
    /* --captures N: the first capture, then N-1 more, each started after the
     * previous one ended, as Launch does in the window. */
    for (;;) {
        if (a->restart_pending) restart_capture(a); /* the caller asked for another */
        for (int i = 0; i < 2000 && !feed_done(a->feed); i++) os_sleep_ms(10);
        if (a->capture_id >= a->opt.captures || !feed_done(a->feed) || feed_state(a->feed) != FEED_STOPPED) break;
        a->rate_hz = k_rates[1]; /* 500 Hz: the second capture is visibly not the first */
        if (!app_request_capture(a)) break;
    }
    /* The whole fake stream, then --at, so the image does not depend on timing. */
    if (!feed_done(a->feed)) {
        fprintf(stderr, "profiler: the capture stream did not end\n");
        return 1;
    }
    /* --socket without --fake: nothing is listening there, and the image is the no-helper state */
    bool no_helper = !a->opt.fake && feed_state(a->feed) == FEED_NO_HELPER;
    if (feed_state(a->feed) != FEED_STOPPED && !no_helper) {
        char msg[256];
        feed_message(a->feed, msg, sizeof msg);
        fprintf(stderr, "profiler: the synthetic capture did not complete: %s\n", msg[0] ? msg : "no stream");
        return 1;
    }
    if (!settle_symbols(a)) {
        fprintf(stderr, "profiler: symbols were not ready after 10 s; no screenshot\n");
        return 1;
    }
    SessionSnapshot snap;
    session_snapshot(a->session, &snap);
    if (a->opt.has_at || a->opt.has_from) {
        uint64_t t0 = a->session->capture.start_ns;
        uint64_t start = a->opt.has_from ? t0 + (uint64_t)(a->opt.from_s * 1e9 + 0.5) : 0;
        uint64_t end = a->opt.has_at ? t0 + (uint64_t)(a->opt.at_s * 1e9 + 0.5) : SESSION_TIME_OPEN;
        view_set_range(&a->state, start, end);
    }
    if (a->opt.clear) { /* the clear protocol, as the Clear button runs it */
        a->clear_pending = true;
        for (int i = 0; i < 1000 && clear_step(a); i++) os_sleep_ms(5);
        if (a->clear_wait) {
            fprintf(stderr, "profiler: the session did not clear\n");
            return 1;
        }
        session_snapshot(a->session, &snap);
    }

    cui_sw_renderer *sw = cui_sw_create();
    cui_ctx *ui = cui_create(&(cui_ctx_desc){ .renderer = cui_sw_iface(sw), .theme = CUI_THEME_DARK });
    if (!sw || !ui) return 1;
    cui_set_viewport(ui, (float)width, (float)height, 1.0f);
    cui_input_mouse_leave(ui);
    for (int f = 0; f < 60; f++) {
        cui_begin_frame(ui, 1.0f / 60.0f);
        app_frame(a, ui);
        cui_end_frame(ui);
    }
    const cui_draw_data *dd = cui_get_draw_data(ui);
    int w = dd->width_px, h = dd->height_px;
    unsigned char *px = malloc((size_t)w * (size_t)h * 4);
    int rc = 1;
    if (px) {
        cui_sw_render(sw, dd, px, w, h, w * 4, CUI_SW_RGBA);
        if (cui_write_png(png_path, px, w, h, w * 4)) {
            printf("wrote %s (%dx%d, %u samples)\n", png_path, w, h, (unsigned)snap.cpu_samples);
            rc = 0;
        } else fprintf(stderr, "profiler: cannot write %s\n", png_path);
    }
    free(px);
    cui_destroy(ui);
    cui_sw_destroy(sw);
    return rc;
}
