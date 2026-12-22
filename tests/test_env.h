#ifndef TEST_ENV_H
#define TEST_ENV_H

/* Test helpers on the platform layer (src/base): a private config home for the tests that read and
 * write the user's config directory, and a recursive delete for their temporary directories. Every
 * function is static inline so a test file only includes this header. */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "base/os_file.h"
#include "base/os_path.h"
#include "base/os_proc.h"
#ifdef _WIN32
#include "base/win32/test_hooks.h"
#else
#include <stdlib.h>
#include <sys/stat.h>
#endif

static inline void test_env_put(const char *name, const char *value)
{
#ifdef _WIN32
    os_win_test_setenv(name, value);
#else
    if (value) setenv(name, value, 1); else unsetenv(name);
#endif
}

/* The variables ui_config_path reads on any OS: HOME and XDG_CONFIG_HOME (POSIX), APPDATA (Windows). */
typedef struct {
    bool set[3];
    char val[3][1100];
} TestEnv;

static inline const char *test_env_name(int i)
{
    static const char *const n[3] = { "HOME", "XDG_CONFIG_HOME", "APPDATA" };
    return n[i];
}

/* Remember the three, then point the config directory at root. */
static inline void test_env_private(TestEnv *e, const char *root)
{
    for (int i = 0; i < 3; i++) {
        e->val[i][0] = 0;
        e->set[i] = os_getenv(test_env_name(i), e->val[i], sizeof e->val[i]) == OS_OK;
    }
    test_env_put("HOME", root);
    test_env_put("XDG_CONFIG_HOME", NULL);
    test_env_put("APPDATA", root);
}

static inline void test_env_restore(const TestEnv *e)
{
    for (int i = 0; i < 3; i++) test_env_put(test_env_name(i), e->set[i] ? e->val[i] : NULL);
}

#ifndef _WIN32
/* POSIX only: a FIFO, and a file's permission bits. */
static inline bool test_mkfifo(const char *path) { return mkfifo(path, 0600) == 0; }

static inline unsigned test_file_mode(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (unsigned)(st.st_mode & 0777) : 0;
}
#endif

/* Remove a directory tree (links are removed, never followed). */
static inline void test_rm_rf(const char *path)
{
    for (int pass = 0; pass < 3; pass++) {
        OsDir *d = NULL;
        if (os_dir_open(path, &d) != OS_OK) break;
        int removed = 0, left = 0;
        const char *nm;
        OsKind k;
        while ((nm = os_dir_next(d, &k)) != NULL) {
            char sub[1200];
            if (!os_path_join(sub, sizeof sub, path, nm)) { left++; continue; }
            OsFileInfo fi;
            if (os_stat(sub, false, &fi) != OS_OK) continue;
            if (fi.kind == OS_KIND_DIR) { test_rm_rf(sub); removed++; }
            else if (os_remove_file(sub) == OS_OK) removed++;
            else left++;
        }
        os_dir_close(&d);
        if (!removed && !left) break;
    }
    if (os_remove_dir(path) != OS_OK) os_remove_file(path);
}

#endif
