/* Launch panel and recent targets. The form edits one
 * LaunchConfig; Launch sends CMD_LAUNCH through the feed and files the
 * configuration at the top of the recent list, which is saved in the user's
 * config directory. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cui/cui.h>
#include <cui/cui_app.h>
#include <cui/cui_icons.h>

#include "base/os_file.h"
#include "base/os_path.h"
#include "base/os_time.h"
#include "capture/backend.h"
#include "capture/events.h"
#include "ipc/protocol.h"
#include "ui/bundle.h"
#include "ui/feed.h"
#include "ui/recents.h"
#include "ui/view.h"

#ifndef _WIN32
extern char **environ; /* Windows: stdlib.h defines the name */
#endif

/* The panel's own state: the form text (the user's editing, not model data)
 * and the persisted list with a cached "executable exists" per entry. */
static struct {
    bool         loaded;
    RecentList   recents;
    bool         exists[RECENTS_MAX];
    char         edit_seen[LAUNCH_EXE_MAX]; /* the field text last seen, and when it last changed */
    double       edit_time;
    uint64_t     checked_frame;
    bool         dirty;      /* recompute `exists` */
    LaunchConfig form;
    uint32_t     seq;        /* of the last launch sent; 0: none */
    char         note[160];  /* what the last button press did */
    LaunchConfig last;       /* the last launch sent, for Launch again */
    bool         have_last;
    char         target[LAUNCH_EXE_MAX]; /* --target, not yet put in the form */
    char         shown_for[LAUNCH_EXE_MAX]; /* the executable text `preview` was made for */
    char         preview[LAUNCH_EXE_MAX + 40];
    bool         preview_ok;
} g;

void view_launch_set_target(const char *path)
{
    if (path) snprintf(g.target, sizeof g.target, "%s", path);
}

bool view_launch_again_ready(void) { return g.have_last; }

/* What launching the form's executable would run: for an application bundle the
 * resolved path, else nothing. */
static double now_s(void)
{
    return (double)os_mono_ns() * 1e-9;
}

static void make_preview(void)
{
    snprintf(g.shown_for, sizeof g.shown_for, "%s", g.form.exe);
    g.preview[0] = 0;
    g.preview_ok = true;
    if (!bundle_is_app(g.form.exe)) return;
    char exe[LAUNCH_EXE_MAX], err[160];
    if (bundle_resolve(g.form.exe, exe, sizeof exe, NULL, 0, err, sizeof err)) snprintf(g.preview, sizeof g.preview, "Runs %s", exe);
    else {
        snprintf(g.preview, sizeof g.preview, "%s", err);
        g.preview_ok = false;
    }
}

/* Once a second, on the UI thread: os_file_is_executable or os_stat per entry, and the plist is read only for the entry
 * that is also shown in the preview (its result is the preview's). */
static void check_exists(void)
{
    for (uint32_t i = 0; i < g.recents.count; i++) {
        const char *exe = g.recents.items[i].exe;
        OsFileInfo fi;
        if (!os_path_is_absolute(exe)) g.exists[i] = false;
        else if (bundle_name_is_app(exe)) {
            g.exists[i] = os_stat(exe, true, &fi) == OS_OK && fi.kind == OS_KIND_DIR;
            if (g.exists[i] && !strcmp(exe, g.shown_for)) g.exists[i] = g.preview_ok;
        } else g.exists[i] = launch_exe_ok(exe);
    }
    g.dirty = false;
}

static void seed_synthetic(void)
{
    /* fixed entries for the screenshot, newest first: a bundle and two programs that exist everywhere, one that does not */
    static const char *const exe[] = { "/System/Applications/Calculator.app", "/bin/ls", "/Users/dev/build/old-target", "/bin/sh" };
    static const char *const args[] = { "", "-la \"My Documents\"", "--threads 8 --input 'data set.bin'", "-c \"sleep 1\"" };
    for (int i = 3; i >= 0; i--) {
        LaunchConfig c;
        memset(&c, 0, sizeof c);
        snprintf(c.exe, sizeof c.exe, "%s", exe[i]);
        snprintf(c.args, sizeof c.args, "%s", args[i]);
        recents_add(&g.recents, &c);
    }
    snprintf(g.form.exe, sizeof g.form.exe, "/System/Applications/Calculator.app");
}

static void browse(cui_ctx *ui, char *buf, size_t cap, cui_file_dialog_kind kind, const char *title)
{
    (void)ui;
    char path[LAUNCH_EXE_MAX];
    cui_file_dialog_opts o = { .kind = kind, .title = title };
    if (cui_app_file_dialog(NULL, &o, path, sizeof path)) snprintf(buf, cap, "%s", path);
}

/* Launch `typed` (an executable, or an application bundle): resolve it, send CMD_LAUNCH, and on success
 * file what the person chose (the bundle, not its inner executable) at the top of the recent list. */
static void launch_config(ViewCtx *vc, const LaunchConfig *typed)
{
    char err[160] = "";
    LaunchConfig run = *typed;
    if (!launch_resolve_exe(&run, err, sizeof err)) {
        snprintf(g.note, sizeof g.note, "%s", err);
        return;
    }
    uint32_t seq = vc->cmd_seq ? ++*vc->cmd_seq : g.seq + 1;
    void *m = launch_build_command(&run, seq, vc->rate_hz ? vc->rate_hz : RATE_HZ_DEFAULT, CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN,
                                   environ, err, sizeof err);
    if (!m) {
        snprintf(g.note, sizeof g.note, "%s", err);
        return;
    }
    bool sent = !vc->screenshot && (vc->send ? vc->send(vc->send_user, m) : vc->feed && feed_send(vc->feed, m));
    free(m);
    if (!sent) {
        snprintf(g.note, sizeof g.note, "Could not queue the launch.");
        return;
    }
    g.seq = seq;
    snprintf(g.note, sizeof g.note, "Launch sent.");
    LaunchConfig keep = run;
    if (bundle_is_app(typed->exe)) {
        keep = *typed;
        char real[LAUNCH_EXE_MAX + 16];
        if (os_real_path(typed->exe, real, sizeof real) == OS_OK && strlen(real) < sizeof keep.exe) memcpy(keep.exe, real, strlen(real) + 1);
    }
    g.last = keep;
    g.have_last = true;
    if (recents_add(&g.recents, &keep)) {
        recents_save(&g.recents);
        g.dirty = true;
    }
}

void view_launch_again(ViewCtx *vc)
{
    if (!g.have_last) return;
    g.form = g.last;
    launch_config(vc, &g.last);
}

/* The helper's answer to the last launch, once it arrives. */
static const char *reply_text(ViewCtx *vc, char *buf, size_t cap)
{
    uint32_t seq;
    int32_t status;
    if (!g.seq || !vc->feed || !feed_last_reply(vc->feed, &seq, &status) || seq != g.seq) return g.note;
    if (status == 0) return "The target is running.";
    snprintf(buf, cap, "The helper refused the launch (status %d).", (int)status);
    return buf;
}

static void browse_app(char *buf, size_t cap)
{
    char path[LAUNCH_EXE_MAX];
    cui_file_dialog_opts o = { .kind = CUI_FILE_OPEN, .title = "Choose an application", .filter_name = "Applications", .filter = "app" };
    if (cui_app_file_dialog(NULL, &o, path, sizeof path)) snprintf(buf, cap, "%s", path);
}

static void field_row(cui_ctx *ui, const char *id, const char *label, char *buf, size_t cap, const char *placeholder,
                      bool browse_btn, cui_file_dialog_kind kind, const char *dialog_title, bool app_btn)
{
    cui_push_id(ui, id);
    cui_row(ui, .gap = 6, .align = CUI_ALIGN_END) {
        cui_input(ui, id, buf, cap, .label = label, .placeholder = placeholder, .width = CUI_FILL, .clearable = true);
        if (app_btn && cui_button(ui, "App", .icon = CUI_ICON_PACKAGE, .tooltip = "Choose an application (.app)"))
            browse_app(buf, cap);
        if (browse_btn && cui_button(ui, "Browse", .icon = CUI_ICON_FOLDER_OPEN, .tooltip = dialog_title))
            browse(ui, buf, cap, kind, dialog_title);
    }
    cui_pop_id(ui);
}

static void recent_label(const LaunchConfig *c, char *out, size_t cap)
{
    /* a bundle is known by its name; the full path is the tooltip */
    const char *name = c->exe;
    if (bundle_name_is_app(c->exe)) {
        const char *slash = strrchr(c->exe, '/');
        if (slash && slash[1]) name = slash + 1;
    }
    if (c->args[0]) snprintf(out, cap, "%s  %s", name, c->args);
    else snprintf(out, cap, "%s", name);
}

void view_launch_draw(ViewCtx *vc)
{
    cui_ctx *ui = vc->ui;
    bool first = !g.loaded;
    if (!g.loaded) {
        g.loaded = true;
        if (vc->screenshot) seed_synthetic();
        else recents_load(&g.recents);
        g.shown_for[0] = 1; /* differs from any text: the first preview is made below */
        if (g.target[0]) snprintf(g.form.exe, sizeof g.form.exe, "%s", g.target); /* --target */
        g.dirty = true;
    }
    /* the preview reads the plist: only once the field has stayed as it is for a moment */
    if (strcmp(g.edit_seen, g.form.exe) != 0) {
        snprintf(g.edit_seen, sizeof g.edit_seen, "%s", g.form.exe);
        g.edit_time = now_s();
        if (!first) cui_request_wakeup(ui, 0.35f);
    }
    if (strcmp(g.shown_for, g.form.exe) != 0 && (first || now_s() - g.edit_time >= 0.3)) make_preview();
    if (g.dirty || vc->frame - g.checked_frame >= 60) {
        check_exists();
        g.checked_frame = vc->frame;
    }

    FeedState fs = vc->feed ? feed_state(vc->feed) : FEED_IDLE;
    /* after a capture ended, Launch starts a new one: the app replaces the session */
    bool can_launch = vc->screenshot || fs == FEED_CONNECTED || fs == FEED_STOPPED;

    cui_scroll(ui, .id = "launch-scroll", .width = CUI_FILL, .height = CUI_FILL, .pad = 10, .gap = 8) {
        cui_heading(ui, "Launch", 4);
        field_row(ui, "exe", "Executable or application", g.form.exe, sizeof g.form.exe, "/path/to/program or /path/to/App.app", true,
                  CUI_FILE_OPEN, "Choose the executable", true);
        if (g.preview[0] && !strcmp(g.shown_for, g.form.exe)) cui_muted(ui, g.preview);
        cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
            if (cui_button(ui, "Launch", .variant = CUI_BUTTON_PRIMARY, .icon = CUI_ICON_PLAY, .disabled = !can_launch ||
                           !g.form.exe[0]))
                launch_config(vc, &g.form);
            char rb[96];
            const char *msg = reply_text(vc, rb, sizeof rb);
            if (!can_launch) msg = fs == FEED_NO_HELPER || fs == FEED_IDLE ? "No capture helper to launch with." :
                                   "A capture is already in this session.";
            if (can_launch && fs == FEED_STOPPED && !vc->screenshot) msg = "Launching starts a new capture; this one is discarded.";
            if (msg && msg[0]) cui_muted(ui, msg);
        }

        cui_separator(ui);
        cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_heading(ui, "Recent targets", 4);
            cui_spacer(ui);
            if (cui_button(ui, "Clear all", .size = CUI_SIZE_SM, .variant = CUI_BUTTON_OUTLINE,
                           .disabled = g.recents.count == 0)) {
                recents_clear(&g.recents);
                if (!vc->screenshot) recents_save(&g.recents);
                g.dirty = true;
            }
        }
        if (g.recents.count == 0) cui_muted(ui, "Nothing launched yet.");
        int drop = -1;
        for (uint32_t i = 0; i < g.recents.count; i++) {
            const LaunchConfig *c = &g.recents.items[i];
            char label[LAUNCH_EXE_MAX + LAUNCH_ARGS_LEN + 4];
            recent_label(c, label, sizeof label);
            cui_push_id_int(ui, (int)i);
            cui_row(ui, .gap = 4, .align = CUI_ALIGN_CENTER) {
                if (cui_button(ui, label, .variant = CUI_BUTTON_GHOST, .width = CUI_FILL,
                               .color = g.exists[i] ? (cui_color){ 0 } : CUI_COLOR_DANGER,
                               .tooltip = g.exists[i] ? c->exe : "This executable no longer exists"))
                    g.form = *c;
                if (cui_button(ui, "Launch", .size = CUI_SIZE_SM, .variant = CUI_BUTTON_PRIMARY, .icon = CUI_ICON_PLAY,
                               .disabled = !can_launch || !g.exists[i], .tooltip = "Launch this entry now")) {
                    LaunchConfig again = *c; /* launching moves the entry in the list */
                    g.form = again;
                    launch_config(vc, &again);
                }
                if (cui_icon_button(ui, CUI_ICON_X, .size = CUI_SIZE_SM, .tooltip = "Remove from the list")) drop = (int)i;
            }
            cui_pop_id(ui);
        }
        if (drop >= 0) {
            recents_remove(&g.recents, (uint32_t)drop);
            if (!vc->screenshot) recents_save(&g.recents);
            g.dirty = true;
        }
        cui_separator(ui);
        cui_heading(ui, "More options", 4);
        cui_input(ui, "args", g.form.args, sizeof g.form.args, .label = "Arguments",
                  .placeholder = "--flag \"value with spaces\"", .width = CUI_FILL, .clearable = true);
        field_row(ui, "cwd", "Working directory", g.form.cwd, sizeof g.form.cwd, bundle_name_is_app(g.form.exe) ? "default: the folder holding the application"
                                                                                                          : "default: the profiler's own",
                  true, CUI_FILE_FOLDER, "Choose the working directory", false);
        cui_textarea(ui, "env", g.form.env, sizeof g.form.env, .label = "Environment",
                     .placeholder = "NAME=value, one per line; added to the profiler's own", .height = 64,
                     .width = CUI_FILL);

    }
}
