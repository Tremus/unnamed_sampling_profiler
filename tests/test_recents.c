/* Recent launch configurations: the text form round-trips, including
 * arguments with spaces, quotes, tabs and backslashes; list rules; argument
 * splitting; the CMD_LAUNCH record. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_file.h"
#include "base/os_path.h"
#include "base/os_proc.h"
#include "ipc/protocol.h"
#include "ui/recents.h"

/* An absolute path written "/x" needs a drive in front on Windows. */
#ifdef _WIN32
#define ABS "C:"
#else
#define ABS ""
#endif

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static LaunchConfig cfg(const char *exe, const char *args, const char *cwd, const char *env)
{
    LaunchConfig c;
    memset(&c, 0, sizeof c);
    snprintf(c.exe, sizeof c.exe, "%s", exe);
    snprintf(c.args, sizeof c.args, "%s", args);
    snprintf(c.cwd, sizeof c.cwd, "%s", cwd);
    snprintf(c.env, sizeof c.env, "%s", env);
    return c;
}

int test_recents(void)
{
    int failures = 0;
    RecentList *a = calloc(1, sizeof *a), *b = calloc(1, sizeof *b);

    LaunchConfig c1 = cfg("/usr/bin/my app", "--name \"Mary \\\"Q\\\" Jones\" 'it''s' tab\there", "/tmp/dir with space", "A=1\nB=two words\n");
    LaunchConfig c2 = cfg("/bin/ls", "", "", "");
    LaunchConfig c3 = cfg("C:\\prog\\x.exe", "back\\slash \\\\ \"x y\"", "", "P=a\tb\r\nQ=\\n");
    CHECK(recents_add(a, &c1) && recents_add(a, &c2) && recents_add(a, &c3));
    CHECK(a->count == 3 && strcmp(a->items[0].exe, c3.exe) == 0);

    size_t need = recents_format(a, NULL, 0);
    char *text = malloc(need + 1);
    CHECK(recents_format(a, text, need + 1) == need && strlen(text) == need);
    CHECK(recents_parse(b, text));
    CHECK(b->count == 3);
    for (uint32_t i = 0; i < 3 && i < b->count; i++) CHECK(launch_config_equal(&a->items[i], &b->items[i]));
    free(text);

    CHECK(!recents_parse(b, "garbage\n") && b->count == 0);
    CHECK(recents_parse(b, "profiler-recents 1\n/a\tx\ty\tz\nbad line\n\n/b\t\t\t\n") && b->count == 2);
    CHECK(recents_parse(b, "profiler-recents 1\n/a\tx\ty\tz\textra\n/c\t\t\t\n") && b->count == 1 &&
          strcmp(b->items[0].exe, "/c") == 0); /* more than four fields: malformed, skipped */

    /* list rules */
    CHECK(!recents_add(a, &(LaunchConfig){ 0 })); /* no executable */
    recents_add(a, &c1);                          /* moves, does not repeat */
    CHECK(a->count == 3 && launch_config_equal(&a->items[0], &c1));
    recents_remove(a, 1);
    CHECK(a->count == 2 && launch_config_equal(&a->items[1], &c2));
    recents_remove(a, 9);
    CHECK(a->count == 2);
    for (int i = 0; i < 40; i++) {
        char n[32];
        snprintf(n, sizeof n, "/bin/p%d", i);
        LaunchConfig c = cfg(n, "", "", "");
        recents_add(a, &c);
    }
    CHECK(a->count == RECENTS_MAX && strcmp(a->items[0].exe, "/bin/p39") == 0);
    recents_clear(a);
    CHECK(a->count == 0);

    /* argument splitting (the Windows rules are in test_launch_args) */
    char w[256];
    CHECK(launch_split_args("", w, sizeof w) == 0);
#ifndef _WIN32
    CHECK(launch_split_args("  a  \"b c\" 'd \"e\"' f\\ g \"h\\\"i\" ''", w, sizeof w) == 6);
    CHECK(strcmp(w, "a") == 0 && strcmp(w + 2, "b c") == 0 && strcmp(w + 6, "d \"e\"") == 0);
    CHECK(strcmp(w + 12, "f g") == 0 && strcmp(w + 16, "h\"i") == 0 && w[20] == 0);
#endif
    CHECK(launch_split_args("\"open", w, sizeof w) == -1);
    CHECK(launch_split_args("aaaaaaaaaa", w, 5) == -1);

    /* the launch record */
    char err[128] = "";
    char *env[] = { "HOME=/h", "A=old", "PATH=/bin", NULL };
    LaunchConfig lc = cfg(ABS "/bin/echo", "hi \"a b\"", "/tmp", "A=new\nZ=1");
    CmdLaunch *m = launch_build_command(&lc, 7, 1000, 3, env, err, sizeof err);
    CHECK(m != NULL);
    if (m) {
        CHECK(m->h.type == CMD_LAUNCH && m->seq == 7 && m->rate_hz == 1000 && m->flags == 3);
        CHECK(m->argc == 3 && m->envc == 4 && m->h.size == RECORD_PAD(sizeof *m + m->strings_len));
        const char *s = m->strings;
        const char *want[] = { ABS "/bin/echo", "/tmp", ABS "/bin/echo", "hi", "a b", "A=new", "Z=1", "HOME=/h", "PATH=/bin" };
        for (int i = 0; i < 9; i++) {
            CHECK(strcmp(s, want[i]) == 0);
            s += strlen(s) + 1;
        }
        CHECK((size_t)(s - m->strings) == m->strings_len);
        free(m);
    }
    lc = cfg(ABS "/bin/echo", "\"open", "", "");
    CHECK(launch_build_command(&lc, 1, 1000, 0, env, err, sizeof err) == NULL && err[0]);
    lc = cfg(ABS "/bin/echo", "", "", "NOEQUALS");
    CHECK(launch_build_command(&lc, 1, 1000, 0, env, err, sizeof err) == NULL);
    lc = cfg("", "", "", "");
    CHECK(launch_build_command(&lc, 1, 1000, 0, env, err, sizeof err) == NULL);
    lc = cfg(ABS "/bin/echo", "", "", "");
    m = launch_build_command(&lc, 1, 1000, 0, env, err, sizeof err); /* blank cwd: the GUI's own */
    CHECK(m && m->strings[strlen(m->strings) + 1] != 0);
    free(m);

    /* the executable path is made absolute before launching; the program under test is the executable that exists on every OS */
    char cwd0[1024], self[1024], real[1024], sdir[1024], rel[1100];
    CHECK(os_cwd(cwd0, sizeof cwd0) == OS_OK);
    CHECK(os_proc_self_path(self, sizeof self) == OS_OK && os_real_path(self, real, sizeof real) == OS_OK);
    size_t dl = os_path_dir_len(real);
    memcpy(sdir, real, dl);
    sdir[dl] = 0;
    const char *base = os_path_basename(real);
    const char *dbase = os_path_basename(sdir);
    snprintf(rel, sizeof rel, "%s%s..%s%s%s%s", sdir, OS_PATH_SEP_STR, OS_PATH_SEP_STR, dbase, OS_PATH_SEP_STR, base);
    lc = cfg(rel, "", "", "");
    CHECK(launch_resolve_exe(&lc, err, sizeof err) && os_path_equal(lc.exe, real));
    CHECK(os_chdir(sdir) == OS_OK);
    snprintf(rel, sizeof rel, ".%s%s", OS_PATH_SEP_STR, base);
    lc = cfg(rel, "", "", "");
    CHECK(launch_resolve_exe(&lc, err, sizeof err) && os_path_equal(lc.exe, real));
    lc = cfg(base, "", "", ""); /* a bare name is a file in the directory, not a PATH search */
    CHECK(launch_resolve_exe(&lc, err, sizeof err) && os_path_equal(lc.exe, real));
    CHECK(os_chdir(cwd0) == OS_OK);
    lc = cfg("./no-such-file-here", "", "", "");
    CHECK(!launch_resolve_exe(&lc, err, sizeof err) && err[0]);
    lc = cfg(sdir, "", "", ""); /* a directory */
    CHECK(!launch_resolve_exe(&lc, err, sizeof err));
    lc = cfg("./relative", "", "", "");
    CHECK(launch_build_command(&lc, 1, 1000, 0, env, err, sizeof err) == NULL && strstr(err, "absolute"));

#ifdef _WIN32
    /* environment names are case-insensitive: the user's "path" replaces the inherited "PATH" */
    lc = cfg(ABS "/bin/echo", "", "", "path=x");
    m = launch_build_command(&lc, 1, 1000, 0, env, err, sizeof err);
    CHECK(m && m->envc == 3);   /* path=x, HOME, A (PATH dropped) */
    free(m);
#endif

    free(a);
    free(b);
    return failures;
}
