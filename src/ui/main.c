/* GUI entry point.
 *   profiler [--fake] [--socket <path>] [--target <program or App.app>]
 *   profiler --fake --screenshot <png> [--view <name>] [--from <seconds>] [--at <seconds>] [--size WxH]
 * --fake starts profiler-helper --fake (next to this executable) and ingests
 * its synthetic stream. Without it the GUI connects to a running helper and
 * says so when there is none. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cui/cui.h>
#include <cui/cui_app.h>

#include "base/os_proc.h"
#include "capture/backend.h"
#include "ui/app.h"
#include "ui/args.h"
#include "ui/rate_label.h"

#ifdef _WIN32
#define HELPER_NAME "profiler-helper.exe"
#else
#define HELPER_NAME "profiler-helper"
#endif

static void usage(void)
{
    fprintf(stderr,
            "usage: profiler [--fake] [--socket <path>] [--target <program or App.app>]\n"
            "       profiler --fake --screenshot <png> [--view <name>] [--from <seconds>] [--at <seconds>]\n"
            "                 [--size WxH]\n"
            "                 [--attach-filter <text>] [--flame-mode graph|chart] [--clear]\n                 [--filter hide-system|collapse-system|inlined|search=<text>[,...]] [--captures 1..5] [--rate 100|500|1000|2000|5000|10000]\n"
            "                 [--helper <path>: the fake helper only, the elevated Start helper ignores it]\n");
}

int main(int argc, char **argv)
{
    AppOptions opt;
    memset(&opt, 0, sizeof opt);
    const char *png = NULL;
    int width = 1280, height = 800;
    for (int i = 1; i < argc; i++) {
        const char *s = argv[i];
        if (!strcmp(s, "--fake")) opt.fake = true;
        else if (!strcmp(s, "--screenshot") && i + 1 < argc) png = argv[++i];
        else if (!strcmp(s, "--target") && i + 1 < argc) opt.target = argv[++i];
        else if (!strcmp(s, "--view") && i + 1 < argc) opt.view = argv[++i];
        else if (!strcmp(s, "--socket") && i + 1 < argc) opt.socket_path = argv[++i];
        else if (!strcmp(s, "--helper") && i + 1 < argc) opt.helper_path = argv[++i];
        else if (!strcmp(s, "--attach-filter") && i + 1 < argc) opt.attach_filter = argv[++i];
        else if (!strcmp(s, "--flame-mode") && i + 1 < argc) opt.flame_mode = argv[++i];
        else if (!strcmp(s, "--filter") && i + 1 < argc) opt.filter = argv[++i];
        else if (!strcmp(s, "--clear")) opt.clear = true;
        else if (!strcmp(s, "--rate") && i + 1 < argc) {
            char *end;
            long n = strtol(argv[++i], &end, 10);
            if (*end || n < 0 || n > 10000 || ui_rate_index((uint32_t)n) < 0) {
                fprintf(stderr, "profiler: --rate takes 100, 500, 1000, 2000, 5000 or 10000\n");
                return 2;
            }
            opt.rate_hz = (uint32_t)n;
        }
        else if (!strcmp(s, "--captures") && i + 1 < argc) {
            char *end;
            long n = strtol(argv[++i], &end, 10);
            if (*end || n < 1 || n > 5) { usage(); return 2; }
            opt.captures = (uint32_t)n;
        }
        else if (!strcmp(s, "--at") && i + 1 < argc) {
            if (!ui_parse_seconds(argv[++i], &opt.at_s)) { usage(); return 2; }
            opt.has_at = true;
        }
        else if (!strcmp(s, "--from") && i + 1 < argc) {
            if (!ui_parse_seconds(argv[++i], &opt.from_s)) { usage(); return 2; }
            opt.has_from = true;
        }
        else if (!strcmp(s, "--size") && i + 1 < argc) {
            if (sscanf(argv[++i], "%dx%d", &width, &height) != 2 || width < 200 || height < 200) { usage(); return 2; }
        } else { usage(); return 2; }
    }
    if (!ui_range_args_ok(opt.has_from, opt.from_s, opt.has_at, opt.at_s)) {
        fprintf(stderr, "profiler: --from must be less than --at\n");
        usage();
        return 2;
    }
    opt.screenshot = png != NULL;
    if (png && !opt.fake && !opt.socket_path) {
        fprintf(stderr, "profiler: --screenshot needs --fake, or --socket at an endpoint nothing serves (the image must not depend on a live capture)\n");
        return 2;
    }

    if (opt.captures && !png) {
        fprintf(stderr, "profiler: --captures is a screenshot option\n");
        return 2;
    }
    if (opt.filter && !png) {
        fprintf(stderr, "profiler: --filter is a screenshot option\n");
        return 2;
    }

    /* the helper sits next to this executable unless --helper says otherwise */
    char helper[1100];
    if (opt.fake && !opt.helper_path) {
        if (os_proc_self_path(helper, sizeof helper) == OS_OK) {
            size_t n = strlen(helper);
            while (n > 0 && helper[n - 1] != '/' && helper[n - 1] != '\\') n--;
            snprintf(helper + n, sizeof helper - n, "%s", HELPER_NAME);
        } else snprintf(helper, sizeof helper, "%s", HELPER_NAME);
        opt.helper_path = helper;
    }

    if (png) {
        App *app = app_create(&opt, NULL);
        if (!app) return 1;
        int rc = app_screenshot(app, png, width, height);
        app_destroy(app);
        return rc;
    }

    cui_app *host = cui_app_create(&(cui_app_desc){ .title = "Profiler", .width = width, .height = height });
    if (!host) return 1;
    App *app = app_create(&opt, host);
    if (!app) {
        cui_app_destroy(host);
        return 1;
    }
    while (cui_app_frame(host)) app_frame(app, cui_app_ui(host));
    app_save_layout(app, cui_app_ui(host));
    app_destroy(app);
    cui_app_destroy(host);
    return 0;
}
