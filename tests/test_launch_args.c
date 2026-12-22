/* Launch panel argument parsing and executable checks. POSIX: sh-like rules. Windows: the rules of
 * CommandLineToArgvW, and what launch_split_args reads must round-trip with the command line os_argv_to_cmdline writes
 * for the target. The executable must be a PE image named .exe. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_file.h"
#include "base/os_path.h"
#include "base/os_proc.h"
#include "ipc/protocol.h"
#include "ui/recents.h"

#ifdef _WIN32
#include "base/win32/test_hooks.h"
#include "test_env.h"
#endif

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* The words launch_split_args found, as strings, for comparing. */
static int split(const char *line, char words[][64], int max)
{
    char buf[512];
    int n = launch_split_args(line, buf, sizeof buf);
    const char *w = buf;
    for (int i = 0; i < n && i < max; i++) {
        snprintf(words[i], 64, "%s", w);
        w += strlen(w) + 1;
    }
    return n;
}

#ifdef _WIN32
static bool write_file(const char *path, const void *data, size_t n)
{
    return os_file_write_atomic(path, data, n) == OS_OK;
}

/* split(line) must give exactly argv, and so must CommandLineToArgvW on what os_argv_to_cmdline builds from it. */
static int roundtrip(const char *const *argv, int argc)
{
    int failures = 0;
    char cmd[1024];
    char words[16][64];
    CHECK(os_argv_to_cmdline(argv, cmd, sizeof cmd));
    /* the first token is the program; the panel parses what follows it */
    const char *rest = cmd + strlen(argv[0]);
    if (cmd[0] == '"') rest += 2;
    CHECK(split(rest, words, 16) == argc - 1);
    for (int i = 1; i < argc; i++) CHECK(strcmp(words[i - 1], argv[i]) == 0);
    char sys[16][512];
    CHECK(os_win_test_split_cmdline(cmd, sys, 16) == argc);
    for (int i = 1; i < argc; i++) CHECK(strcmp(sys[i], argv[i]) == 0);
    return failures;
}
#endif

int test_launch_args(void)
{
    int failures = 0;
    char w[16][64];

#ifdef _WIN32
    CHECK(split("", w, 16) == 0);
    CHECK(split("   \t ", w, 16) == 0);
    CHECK(split("a  b\tc", w, 16) == 3 && !strcmp(w[0], "a") && !strcmp(w[1], "b") && !strcmp(w[2], "c"));
    CHECK(split("\"b c\" d", w, 16) == 2 && !strcmp(w[0], "b c") && !strcmp(w[1], "d"));
    CHECK(split("a\"b c\"d", w, 16) == 1 && !strcmp(w[0], "ab cd"));
    CHECK(split("\"\" x", w, 16) == 2 && w[0][0] == 0 && !strcmp(w[1], "x"));   /* an empty argument */
    /* backslashes: literal unless a quote follows */
    CHECK(split("C:\\dir\\file.txt", w, 16) == 1 && !strcmp(w[0], "C:\\dir\\file.txt"));
    CHECK(split("\\\\srv\\share\\x", w, 16) == 1 && !strcmp(w[0], "\\\\srv\\share\\x"));
    CHECK(split("\"C:\\My Dir\\\\\" x", w, 16) == 2 && !strcmp(w[0], "C:\\My Dir\\") && !strcmp(w[1], "x"));
    CHECK(split("\"a\\\"b\"", w, 16) == 1 && !strcmp(w[0], "a\"b"));            /* \" is a quote */
    CHECK(split("a\\\\\\\"b", w, 16) == 1 && !strcmp(w[0], "a\\\"b"));           /* 3 backslashes and a quote: one and a quote */
    CHECK(split("a\\\\\"b c\" d", w, 16) == 2 && !strcmp(w[0], "a\\b c") && !strcmp(w[1], "d")); /* 2 and a quote group */
    /* single quotes are ordinary characters */
    CHECK(split("'a b'", w, 16) == 2 && !strcmp(w[0], "'a") && !strcmp(w[1], "b'"));
    CHECK(split("it's", w, 16) == 1 && !strcmp(w[0], "it's"));
    /* "" inside quotes: one quote, and the quoting ends; checked against CommandLineToArgvW */
    {
        const char *lines[] = { "x \"a\"\"b c\" d", "x \"a\"\"\"b\" c" };
        const char *want[2][3] = { { "a\"b", "c d", NULL }, { "a\"b", "c", NULL } };
        for (int k = 0; k < 2; k++) {
            char sys[16][512];
            if (k == 0) {
                /* CommandLineToArgvW takes the last quote as quoting to the end; the panel calls that an unclosed quote */
                CHECK(split(lines[k] + 2, w, 16) == -1);
                CHECK(split("\"a\"\"b c\" d\"", w, 16) == 2 && !strcmp(w[0], "a\"b") && !strcmp(w[1], "c d"));
            } else {
                CHECK(split(lines[k] + 2, w, 16) == 2);
                CHECK(!strcmp(w[0], want[k][0]) && !strcmp(w[1], want[k][1]));
            }
            CHECK(os_win_test_split_cmdline(lines[k], sys, 16) == 3);
            CHECK(!strcmp(sys[1], want[k][0]) && !strcmp(sys[2], want[k][1]));
        }
    }
    /* a quote left open */
    CHECK(split("\"open", w, 16) == -1);
    CHECK(split("a \"b c", w, 16) == -1);
    CHECK(launch_split_args("aaaaaaaaaa", w[0], 5) == -1);

    /* round trips with the builder os_proc uses */
    {
        const char *a1[] = { "C:\\prog\\x.exe", "plain", "two words", "tab\there", "q\"uote", "", "C:\\My Dir\\", "end\\", "\\\\srv\\share\\", "a\\\\\"b", NULL };
        failures += roundtrip(a1, 10);
        const char *a2[] = { "C:\\Program Files\\x.exe", "--flag=\"v w\"", "\\\"", "\"\"", "x\\\\\\", NULL };
        failures += roundtrip(a2, 5);
    }

    /* launch_build_command carries the same words */
    {
        char err[128] = "";
        LaunchConfig lc;
        memset(&lc, 0, sizeof lc);
        snprintf(lc.exe, sizeof lc.exe, "C:\\prog\\x.exe");
        snprintf(lc.args, sizeof lc.args, "--p C:\\a\\b \"C:\\My Dir\\\\\" 'q'");
        snprintf(lc.cwd, sizeof lc.cwd, "C:\\work");
        CmdLaunch *m = launch_build_command(&lc, 1, 1000, 0, NULL, err, sizeof err);
        CHECK(m != NULL && m->argc == 5);
        if (m) {
            const char *s = m->strings;
            const char *want[] = { "C:\\prog\\x.exe", "C:\\work", "C:\\prog\\x.exe", "--p", "C:\\a\\b", "C:\\My Dir\\", "'q'" };
            for (int i = 0; i < 7; i++) {
                CHECK(strcmp(s, want[i]) == 0);
                s += strlen(s) + 1;
            }
            free(m);
        }
    }

    /* executables: a PE .exe, not a text file, not a stub with only "MZ", not a non-.exe PE, not a directory */
    {
        char self[1024], root[300], p[1100], err[128] = "";
        CHECK(os_proc_self_path(self, sizeof self) == OS_OK);
        CHECK(launch_exe_ok(self));
        CHECK(os_temp_dir("launch_args_", root, sizeof root) == OS_OK);
        const unsigned char mz[2] = { 'M', 'Z' };
        os_path_join(p, sizeof p, root, "stub.exe");
        CHECK(write_file(p, mz, sizeof mz));
        CHECK(!launch_exe_ok(p));
        LaunchConfig lc;
        memset(&lc, 0, sizeof lc);
        snprintf(lc.exe, sizeof lc.exe, "%s", p);
        CHECK(!launch_resolve_exe(&lc, err, sizeof err) && strstr(err, "PE"));
        os_path_join(p, sizeof p, root, "notes.txt");
        CHECK(write_file(p, "hello", 5));
        CHECK(!launch_exe_ok(p));
        snprintf(lc.exe, sizeof lc.exe, "%s", p);
        CHECK(!launch_resolve_exe(&lc, err, sizeof err) && strstr(err, ".exe"));
        /* the image of this program under another name is refused: the name must end in .exe */
        char copy[1100];
        char *data = NULL;
        size_t len = 0;
        if (os_file_read_all(self, 0, (size_t)64 << 20, &data, &len) == OS_OK) {
            os_path_join(copy, sizeof copy, root, "image.bin");
            CHECK(write_file(copy, data, len));
            CHECK(!launch_exe_ok(copy));
            os_path_join(copy, sizeof copy, root, "image.EXE");
            CHECK(write_file(copy, data, len));
            CHECK(launch_exe_ok(copy));
            /* forward slashes are accepted and written back with backslashes */
            snprintf(lc.exe, sizeof lc.exe, "%s", copy);
            for (char *c = lc.exe; *c; c++)
                if (*c == '\\') *c = '/';
            CHECK(launch_resolve_exe(&lc, err, sizeof err) && os_path_equal(lc.exe, copy) && !strchr(lc.exe, '/'));
            free(data);
        }
        snprintf(lc.exe, sizeof lc.exe, "%s", root);
        CHECK(!launch_resolve_exe(&lc, err, sizeof err));
        snprintf(lc.exe, sizeof lc.exe, "%s%sno-such.exe", root, OS_PATH_SEP_STR);
        CHECK(!launch_resolve_exe(&lc, err, sizeof err) && err[0]);
        test_rm_rf(root);
    }
#else
    CHECK(split("a b", w, 16) == 2);
    CHECK(split("'a b' \"c d\" e\\ f", w, 16) == 3 && !strcmp(w[0], "a b") && !strcmp(w[1], "c d") && !strcmp(w[2], "e f"));
    CHECK(split("\"a\\\"b\"", w, 16) == 1 && !strcmp(w[0], "a\"b"));
    CHECK(split("'open", w, 16) == -1);
    CHECK(launch_exe_ok("/bin/ls") || launch_exe_ok("/usr/bin/ls"));
    CHECK(!launch_exe_ok("/etc"));
#endif
    return failures;
}
