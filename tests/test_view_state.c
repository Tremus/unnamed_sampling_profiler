#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif
/* T4a: the shared view state (src/ui/view_state.c) and the config file helpers. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ui/args.h"
#include "ui/config_dir.h"
#include "ui/view_state.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

int test_view_state(void)
{
    int failures = 0;
    ViewState vs;
    view_state_init(&vs);
    CHECK(vs.follow && vs.query.end_ns == SESSION_TIME_OPEN && vs.query.mode == QUERY_ON_CPU);
    uint32_t g = vs.query_gen;

    view_set_mode(&vs, QUERY_ON_CPU);
    CHECK(vs.query_gen == g); /* no change, no rebuild */
    view_set_mode(&vs, QUERY_WAITING);
    CHECK(vs.query_gen == g + 1 && vs.query.mode == QUERY_WAITING);

    view_set_follow(&vs, false, 5000);
    CHECK(!vs.follow && vs.query.end_ns == 5000 && vs.query_gen == g + 2);
    view_set_follow(&vs, false, 7000); /* already frozen: stays at 5000 */
    CHECK(vs.query.end_ns == 5000 && vs.query_gen == g + 2);
    view_set_range(&vs, 100, 200);
    CHECK(!vs.follow && vs.query.start_ns == 100 && vs.query.end_ns == 200);
    view_set_follow(&vs, true, 0);
    CHECK(vs.follow && vs.query.end_ns == SESSION_TIME_OPEN);

    uint32_t t[2] = { 3, 9 };
    g = vs.query_gen;
    view_set_threads(&vs, t, 2);
    CHECK(vs.query_gen == g + 1 && vs.query.thread_count == 2 && vs.query.threads[1] == 9);
    view_set_threads(&vs, t, 2);
    CHECK(vs.query_gen == g + 1);
    t[0] = 4; /* the state holds a copy */
    CHECK(vs.query.threads[0] == 3);
    view_set_threads(&vs, NULL, 0);
    CHECK(vs.query.thread_count == 0 && vs.query_gen == g + 2);

    view_set_search(&vs, "burn", 4);
    CHECK(vs.query.search_len == 4 && memcmp(vs.query.search, "burn", 4) == 0);
    view_set_search(&vs, "", 0);
    CHECK(vs.query.search_len == 0);

    AggFuncKey k1, k2;
    memset(&k1, 0, sizeof k1);
    k2 = k1;
    k2.start = 0x1000;
    uint32_t sg = vs.selection_gen;
    CHECK(!view_is_selected(&vs, &k1));
    view_select(&vs, &k1);
    CHECK(view_is_selected(&vs, &k1) && !view_is_selected(&vs, &k2) && vs.selection_gen == sg + 1);
    view_select(&vs, &k1);
    CHECK(vs.selection_gen == sg + 1);
    view_select(&vs, &k2);
    CHECK(view_is_selected(&vs, &k2) && vs.selection_gen == sg + 2);
    view_deselect(&vs);
    CHECK(!vs.has_selected);
    view_state_free(&vs);

    /* --at: whole argument, finite, not negative */
    double sec = -1;
    CHECK(ui_parse_seconds("0.25", &sec) && sec == 0.25);
    CHECK(ui_parse_seconds("0", &sec) && sec == 0);
    CHECK(!ui_parse_seconds("-1", &sec) && !ui_parse_seconds("abc", &sec) && !ui_parse_seconds("", &sec));
    CHECK(!ui_parse_seconds("1x", &sec) && !ui_parse_seconds("nan", &sec) && !ui_parse_seconds("inf", &sec));

    /* config files: round trip under a private HOME, never the real one */
    char home[] = "/tmp/prof-t4a-XXXXXX";
    CHECK(mkdtemp(home) != NULL);
    const char *old_home = getenv("HOME");
    char saved_home[1100];
    snprintf(saved_home, sizeof saved_home, "%s", old_home ? old_home : "");
    setenv("HOME", home, 1);
    unsetenv("XDG_CONFIG_HOME");
    char buf[64], path[1100];
    CHECK(!ui_config_read("x.txt", buf, sizeof buf));
    CHECK(ui_config_write("x.txt", "dock1 [*A]"));
    CHECK(ui_config_read("x.txt", buf, sizeof buf) && strcmp(buf, "dock1 [*A]") == 0);
    CHECK(!ui_config_read("x.txt", buf, 4)); /* too big for the buffer */
    CHECK(ui_config_path(path, sizeof path, "x.txt"));
    if (old_home) setenv("HOME", saved_home, 1); else unsetenv("HOME");
    char cmd[1300];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", home);
    CHECK(system(cmd) == 0);

    /* T4d: marks to range, the fit test, --from/--at, the list generation */
    {
        uint64_t a = 0, b = 0, base = 1000000000, end = 1200000000;
        CHECK(view_marks_to_range(0.05, 0.12, base, end, &a, &b) && a == base + 50000000 && b == base + 120000000);
        CHECK(view_marks_to_range(-0.5, 0.1, base, end, &a, &b) && a == base && b == base + 100000000); /* negative */
        CHECK(!view_marks_to_range(0.12, 0.05, base, end, &a, &b));   /* reversed */
        CHECK(!view_marks_to_range(0.05, 0.05, base, end, &a, &b));   /* zero width */
        CHECK(view_marks_to_range(0.1, 5.0, base, end, &a, &b) && b == end); /* past the end */
        CHECK(!view_marks_to_range(0.3, 0.5, base, end, &a, &b));     /* entirely past the end */
        CHECK(!view_marks_to_range(-2, -1, base, end, &a, &b));       /* entirely before */
        CHECK(view_marks_to_range(0.0500000004, 0.1, base, end, &a, &b) && a == base + 50000000); /* rounds */
        CHECK(view_range_is_fit(0, 0.2, 0.2) && !view_range_is_fit(0.01, 0.2, 0.2) && !view_range_is_fit(0, 0.1, 0.2)
              && !view_range_is_fit(0, 0, 0.2));
        CHECK(ui_range_args_ok(false, 0, false, 0) && ui_range_args_ok(true, 0.1, false, 0)
              && ui_range_args_ok(true, 0.1, true, 0.2) && !ui_range_args_ok(true, 0.2, true, 0.1)
              && !ui_range_args_ok(true, 0.1, true, 0.1));
        ViewState v2;
        view_state_init(&v2);
        uint32_t lg = v2.list_gen;
        view_set_range(&v2, 5, 9);
        view_set_mode(&v2, QUERY_WAITING);
        CHECK(v2.list_gen == lg);
        uint32_t th[2] = { 1, 4 };
        view_set_threads(&v2, th, 2);
        CHECK(v2.list_gen == lg + 1);
        view_state_free(&v2);
    }
    return failures;
}
