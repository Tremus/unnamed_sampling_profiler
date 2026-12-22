/* The platform layer against the real system: threads, clocks,
 * paths, files, directories, processes. Returns the number of failed checks.
 *
 * The Windows-only parts reach the Win32 API through src/base/win32/test_hooks.h,
 * so this file includes no windows.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_file.h"
#include "base/os_path.h"
#include "base/os_proc.h"
#include "base/os_thread.h"
#include "base/os_time.h"

#ifdef _WIN32
#include "base/win32/test_hooks.h"
#endif

static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* ---- threads ------------------------------------------------------------- */

typedef struct {
    OsMutex mu;
    OsCond  cv;
    int     counter;
    int     ready;
} Shared;

static void *bump(void *arg)
{
    Shared *s = (Shared *)arg;
    for (int i = 0; i < 10000; i++) {
        os_mutex_lock(&s->mu);
        s->counter++;
        os_mutex_unlock(&s->mu);
    }
    return NULL;
}

static void *waiter(void *arg)
{
    Shared *s = (Shared *)arg;
    os_mutex_lock(&s->mu);
    while (!s->ready) os_cond_wait(&s->cv, &s->mu);
    s->counter = -1;
    os_mutex_unlock(&s->mu);
    return NULL;
}

static OsOnce g_once = OS_ONCE_INIT;
static int g_once_runs;
static void once_fn(void) { g_once_runs++; }

static void *once_user(void *arg)
{
    (void)arg;
    os_once(&g_once, once_fn);
    return NULL;
}

static void *detached(void *arg)
{
    Shared *s = (Shared *)arg;
    os_mutex_lock(&s->mu);
    s->ready = 1;
    os_cond_broadcast(&s->cv);
    os_mutex_unlock(&s->mu);
    return NULL;
}

static void test_threads(void)
{
    Shared s;
    memset(&s, 0, sizeof s);
    CHECK(os_mutex_init(&s.mu));
    CHECK(os_cond_init(&s.cv));

    OsThread t[4];
    for (int i = 0; i < 4; i++) CHECK(os_thread_start(&t[i], bump, &s));
    for (int i = 0; i < 4; i++) os_thread_join(&t[i]);
    CHECK(s.counter == 40000);

    OsThread w;
    s.counter = 0;
    CHECK(os_thread_start(&w, waiter, &s));
    os_sleep_ms(20);
    os_mutex_lock(&s.mu);
    CHECK(s.counter == 0);   /* still waiting */
    s.ready = 1;
    os_cond_signal(&s.cv);
    os_mutex_unlock(&s.mu);
    os_thread_join(&w);
    CHECK(s.counter == -1);

    OsThread u[4];
    for (int i = 0; i < 4; i++) CHECK(os_thread_start(&u[i], once_user, NULL));
    for (int i = 0; i < 4; i++) os_thread_join(&u[i]);
    os_once(&g_once, once_fn);
    CHECK(g_once_runs == 1);

    OsThread d;
    s.ready = 0;
    CHECK(os_thread_start(&d, detached, &s));
    os_thread_detach(&d);
    os_mutex_lock(&s.mu);
    while (!s.ready) os_cond_wait(&s.cv, &s.mu);
    os_mutex_unlock(&s.mu);
    os_yield();
    os_sleep_ms(10);   /* let the detached thread leave s before it goes out of scope */

    os_cond_destroy(&s.cv);
    os_mutex_destroy(&s.mu);
}

/* ---- time ---------------------------------------------------------------- */

static void test_time(void)
{
    uint64_t a = os_mono_ns(), ms0 = os_mono_ms();
    os_sleep_ms(30);
    uint64_t b = os_mono_ns(), ms1 = os_mono_ms();
    CHECK(b > a);
    CHECK(b - a >= 25000000ull && b - a < 2000000000ull);
    CHECK(ms1 - ms0 >= 25 && ms1 - ms0 < 2000);
    uint64_t w = os_wall_ns();
    CHECK(w > 1700000000ull * 1000000000ull);    /* after Nov 2023 */
    CHECK(w < 4000000000ull * 1000000000ull);
}

/* ---- paths --------------------------------------------------------------- */

static void test_path(void)
{
    char buf[64];
    CHECK(os_path_is_sep('/') && os_path_is_sep('\\') == (OS_PATH_SEP == '\\'));
    CHECK(!os_path_is_sep('a'));
#ifdef _WIN32
    CHECK(os_path_is_absolute("C:\\a") && os_path_is_absolute("c:/a") && os_path_is_absolute("\\\\srv\\sh\\x"));
    CHECK(os_path_is_absolute("\\\\?\\C:\\a"));
    CHECK(!os_path_is_absolute("\\x") && !os_path_is_absolute("C:x") && !os_path_is_absolute("a\\b"));
    CHECK(!os_path_is_absolute("") && !os_path_is_absolute("C:"));
    CHECK(strcmp(os_path_basename("C:\\a\\b.txt"), "b.txt") == 0);
    CHECK(strcmp(os_path_basename("C:b"), "b") == 0);
    CHECK(strcmp(os_path_basename("a/b\\c"), "c") == 0);
    CHECK(strcmp(os_path_basename("C:\\a\\"), "") == 0);
    CHECK(os_path_dir_len("C:\\a") == 3 && os_path_dir_len("C:\\a\\b") == 4);
    CHECK(os_path_dir_len("\\\\srv\\share\\a") == 12);
    CHECK(os_path_dir_len("a") == 0 && os_path_dir_len("\\a") == 1);
    CHECK(os_path_join(buf, sizeof buf, "C:\\a", "b") && strcmp(buf, "C:\\a\\b") == 0);
    CHECK(os_path_join(buf, sizeof buf, "C:\\a\\", "b") && strcmp(buf, "C:\\a\\b") == 0);
    CHECK(os_path_join(buf, sizeof buf, "C:/a/", "b") && strcmp(buf, "C:/a/b") == 0);
    CHECK(os_path_equal("C:\\Dir/x", "c:/dir\\X") && !os_path_equal("C:\\a", "C:\\ab"));
    CHECK(!os_path_equal("\xC3\x89", "\xC3\xA9"));   /* non-ASCII compares exactly */
    CHECK(os_path_has_prefix("C:\\Usr\\Lib\\x", "c:/usr/lib") && os_path_has_prefix("C:\\usr\\lib", "C:\\usr\\lib"));
    CHECK(os_path_has_prefix("C:\\usr\\lib\\x", "C:\\usr\\lib\\") && !os_path_has_prefix("C:\\usr\\libx", "C:\\usr\\lib"));
#else
    CHECK(os_path_is_absolute("/a") && !os_path_is_absolute("a/b") && !os_path_is_absolute(""));
    CHECK(strcmp(os_path_basename("/a/b.txt"), "b.txt") == 0);
    CHECK(os_path_dir_len("/a/b") == 2 && os_path_dir_len("/a") == 1 && os_path_dir_len("a") == 0);
    CHECK(os_path_join(buf, sizeof buf, "/a", "b") && strcmp(buf, "/a/b") == 0);
    CHECK(os_path_join(buf, sizeof buf, "/a/", "b") && strcmp(buf, "/a/b") == 0);
    CHECK(!os_path_equal("/A", "/a") && os_path_equal("/a/b", "/a/b"));
    CHECK(os_path_has_prefix("/usr/lib/x", "/usr/lib") && os_path_has_prefix("/usr/lib/x", "/usr/lib/"));
    CHECK(!os_path_has_prefix("/usr/libx", "/usr/lib"));
#endif
    CHECK(os_path_join(buf, sizeof buf, "", "b") && strcmp(buf, "b") == 0);
    CHECK(!os_path_join(buf, 4, "abc", "d") && buf[0] == 0);
    CHECK(os_path_join(buf, 6, "abc", "d") && strcmp(buf, "abc" OS_PATH_SEP_STR "d") == 0);
}

/* ---- files --------------------------------------------------------------- */

static char g_tmp[512];

static void path_in(char *out, size_t cap, const char *dir, const char *name)
{
    CHECK(os_path_join(out, cap, dir, name));
}

static void test_files(void)
{
    char p[1024], q[1024], rp[1024];
    OsFile f = OS_FILE_INIT;
    OsFileInfo fi;
    static const char text[] = "hello, platform layer";

    CHECK(os_temp_dir("ostest-", g_tmp, sizeof g_tmp) == OS_OK);
    CHECK(os_path_is_absolute(g_tmp));
    CHECK(strstr(g_tmp, "ostest-") != NULL);
    {
        char tiny8[8];
        CHECK(os_temp_dir("ostest-", tiny8, sizeof tiny8) == OS_ERR_TOO_LONG && tiny8[0] == 0);
    }
    CHECK(os_stat(g_tmp, true, &fi) == OS_OK && fi.kind == OS_KIND_DIR);
    /* a real path: the walk below must not meet a link in the temp dir's own ancestry */
    CHECK(os_real_path(g_tmp, rp, sizeof rp) == OS_OK);
    snprintf(g_tmp, sizeof g_tmp, "%s", rp);

    /* write_atomic, read_all, open/read_at/size, stat */
    path_in(p, sizeof p, g_tmp, "a.txt");
    CHECK(os_file_write_atomic(p, text, sizeof text - 1) == OS_OK);
    {
        char *data = NULL;
        size_t len = 0;
        CHECK(os_file_read_all(p, 0, 1000, &data, &len) == OS_OK);
        CHECK(data && len == sizeof text - 1 && memcmp(data, text, len) == 0 && data[len] == 0);
        free(data);
        CHECK(os_file_read_all(p, 0, 5, &data, &len) == OS_ERR_TOO_BIG && data == NULL && len == 0);
    }
    CHECK(os_file_write_atomic(p, "xy", 2) == OS_OK);   /* replaces */
    CHECK(os_stat(p, true, &fi) == OS_OK && fi.kind == OS_KIND_FILE && fi.size == 2);
    snprintf(q, sizeof q, "%s.tmp", p);
    CHECK(os_stat(q, true, &fi) == OS_ERR_NOT_FOUND);   /* temporary gone */
    CHECK(os_file_write_atomic(p, text, sizeof text - 1) == OS_OK);

    CHECK(os_file_open_read(p, OS_OPEN_REGULAR, &f) == OS_OK && f.h != -1);
    {
        uint64_t size = 0;
        char b[8];
        size_t got = 99;
        CHECK(os_file_size(f, &size) == OS_OK && size == sizeof text - 1);
        CHECK(os_file_read_at(f, b, 5, 7, &got) == OS_OK && got == 5 && memcmp(b, "platf", 5) == 0);
        CHECK(os_file_read_at(f, b, 5, 7, &got) == OS_OK && got == 5);   /* no file position */
        CHECK(os_file_read_at(f, b, 8, sizeof text - 4, &got) == OS_OK && got == 3 && memcmp(b, "yer", 3) == 0);
        CHECK(os_file_read_at(f, b, 8, 1000, &got) == OS_OK && got == 0);
    }
    os_file_close(&f);
    CHECK(f.h == -1);
    os_file_close(&f);   /* harmless twice */

    {
        const void *m = NULL;
        uint64_t msz = 0;
        CHECK(os_file_map(p, &m, &msz) == OS_OK && m && msz == sizeof text - 1);
        CHECK(m && memcmp(m, text, 5) == 0);
        os_file_unmap(m, msz);
        path_in(q, sizeof q, g_tmp, "empty.txt");
        CHECK(os_file_write_atomic(q, "", 0) == OS_OK);
        CHECK(os_file_map(q, &m, &msz) == OS_ERR_NOT_FILE && m == NULL && msz == 0);
        CHECK(os_remove_file(q) == OS_OK);
    }

    /* errors */
    path_in(q, sizeof q, g_tmp, "missing.txt");
    CHECK(os_file_open_read(q, 0, &f) == OS_ERR_NOT_FOUND && f.h == -1);
    CHECK(os_stat(q, true, &fi) == OS_ERR_NOT_FOUND && fi.kind == OS_KIND_NONE);
    CHECK(os_file_open_read("", 0, &f) == OS_ERR_BAD_PATH);
#ifdef _WIN32
    CHECK(os_file_open_read("C:\\\xff\xfe", 0, &f) == OS_ERR_BAD_PATH);   /* not UTF-8 */
#endif
    CHECK(os_file_open_read(g_tmp, OS_OPEN_REGULAR, &f) == OS_ERR_NOT_FILE && f.h == -1);
    CHECK(!os_file_is_executable(p));

    /* directories, rename, remove */
    path_in(q, sizeof q, g_tmp, "sub");
    CHECK(os_mkdir(q) == OS_OK);
    CHECK(os_mkdir(q) == OS_ERR_EXISTS);
    CHECK(os_mkdir(p) == OS_ERR_EXISTS);   /* a file has that name */
    {
        char sub_f[1024];
        path_in(sub_f, sizeof sub_f, q, "b.txt");
        CHECK(os_rename(p, sub_f) == OS_OK);
        CHECK(os_stat(p, true, &fi) == OS_ERR_NOT_FOUND);
        CHECK(os_file_write_atomic(p, "new", 3) == OS_OK);
        CHECK(os_rename(p, sub_f) == OS_OK);   /* replaces */
        CHECK(os_stat(sub_f, true, &fi) == OS_OK && fi.size == 3);
        CHECK(os_remove_dir(q) != OS_OK);      /* not empty */
        CHECK(os_remove_file(sub_f) == OS_OK);
        CHECK(os_remove_file(sub_f) == OS_ERR_NOT_FOUND);
        CHECK(os_remove_dir(q) == OS_OK);
        CHECK(os_remove_dir(q) == OS_ERR_NOT_FOUND);
    }

    /* UTF-8 names: listing returns what was created */
    {
        static const char uname[] = "d\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80.txt";   /* e-acute, euro, emoji */
        char up[1024];
        path_in(up, sizeof up, g_tmp, uname);
        CHECK(os_file_write_atomic(up, "u", 1) == OS_OK);
        OsDir *d = NULL;
        CHECK(os_dir_open(g_tmp, &d) == OS_OK && d);
        const char *name;
        OsKind kind;
        int seen_u = 0, seen_other = 0;
        while ((name = os_dir_next(d, &kind)) != NULL) {
            CHECK(strcmp(name, ".") != 0 && strcmp(name, "..") != 0);
            if (strcmp(name, uname) == 0) {
                seen_u++;
                CHECK(kind == OS_KIND_FILE);
            } else {
                seen_other++;
            }
        }
        CHECK(seen_u == 1 && seen_other == 0);
        CHECK(os_dir_next(d, &kind) == NULL);
        os_dir_close(&d);
        CHECK(d == NULL);
        os_dir_close(&d);
        CHECK(os_remove_file(up) == OS_OK);
        CHECK(os_dir_open(up, &d) == OS_ERR_NOT_FOUND && d == NULL);
        CHECK(os_dir_open(g_tmp, &d) == OS_OK);
        os_dir_close(&d);
        CHECK(os_file_write_atomic(up, "u", 1) == OS_OK);
        CHECK(os_dir_open(up, &d) == OS_ERR_NOT_DIR && d == NULL);
        CHECK(os_remove_file(up) == OS_OK);
    }

    /* a path over MAX_PATH works */
    {
        char lp[2048], deep[2048];
        char seg[121];
        memset(seg, 'l', 120);
        seg[120] = 0;
        snprintf(deep, sizeof deep, "%s", g_tmp);
        char dirs[3][2048];
        int made = 0;
        for (int i = 0; i < 3; i++) {
            CHECK(os_path_join(lp, sizeof lp, deep, seg));
            snprintf(deep, sizeof deep, "%s", lp);
            CHECK(os_mkdir(deep) == OS_OK);
            snprintf(dirs[made++], sizeof dirs[0], "%s", deep);
        }
        CHECK(strlen(deep) > 260);
        path_in(lp, sizeof lp, deep, "f.txt");
        CHECK(os_file_write_atomic(lp, "long", 4) == OS_OK);
        char *data = NULL;
        size_t len = 0;
        CHECK(os_file_read_all(lp, 0, 100, &data, &len) == OS_OK && len == 4 && memcmp(data, "long", 4) == 0);
        free(data);
        CHECK(os_stat(lp, true, &fi) == OS_OK && fi.size == 4);
        CHECK(os_file_open_read(lp, OS_OPEN_NO_LINKS | OS_OPEN_REGULAR, &f) == OS_OK);
        os_file_close(&f);
        {
            OsDir *d = NULL;
            CHECK(os_dir_open(deep, &d) == OS_OK);
            const char *n = os_dir_next(d, NULL);
            CHECK(n && strcmp(n, "f.txt") == 0);
            os_dir_close(&d);
        }
        CHECK(os_remove_file(lp) == OS_OK);
        for (int i = made - 1; i >= 0; i--) CHECK(os_remove_dir(dirs[i]) == OS_OK);
    }

    /* links: skipped when the system will not make one */
    {
        char real[1024], link[1024], lt[1024], dlink[1024], sub[1024], viadir[1024];
        path_in(real, sizeof real, g_tmp, "real.txt");
        path_in(link, sizeof link, g_tmp, "link.txt");
        CHECK(os_file_write_atomic(real, "target", 6) == OS_OK);
        OsError le = os_symlink("real.txt", link, false);
        if (le == OS_ERR_UNSUPPORTED) {
            fprintf(stderr, "test_os: symlinks not available here, link checks skipped\n");
        } else {
            CHECK(le == OS_OK);
            CHECK(os_stat(link, false, &fi) == OS_OK && fi.kind == OS_KIND_LINK);
            CHECK(os_stat(link, true, &fi) == OS_OK && fi.kind == OS_KIND_FILE && fi.size == 6);
            CHECK(os_file_open_read(link, 0, &f) == OS_OK);
            os_file_close(&f);
            CHECK(os_file_open_read(link, OS_OPEN_NOFOLLOW, &f) == OS_ERR_LINK && f.h == -1);
            CHECK(os_file_open_read(link, OS_OPEN_NO_LINKS, &f) == OS_ERR_LINK);
            CHECK(os_real_path(link, lt, sizeof lt) == OS_OK && os_path_equal(lt, real));

            path_in(sub, sizeof sub, g_tmp, "subdir");
            path_in(dlink, sizeof dlink, g_tmp, "dlink");
            CHECK(os_mkdir(sub) == OS_OK);
            CHECK(os_symlink("subdir", dlink, true) == OS_OK);
            path_in(viadir, sizeof viadir, dlink, "x.txt");
            {
                char subx[1024];
                path_in(subx, sizeof subx, sub, "x.txt");
                CHECK(os_file_write_atomic(subx, "x", 1) == OS_OK);
                CHECK(os_file_open_read(viadir, OS_OPEN_NOFOLLOW, &f) == OS_OK);   /* last part only */
                os_file_close(&f);
                CHECK(os_file_open_read(viadir, OS_OPEN_NO_LINKS, &f) == OS_ERR_LINK);
                CHECK(os_file_open_read(subx, OS_OPEN_NO_LINKS | OS_OPEN_REGULAR, &f) == OS_OK);
                os_file_close(&f);
                CHECK(os_remove_file(subx) == OS_OK);
            }
            /* write_atomic replaces a link, never writes through it */
            CHECK(os_file_write_atomic(link, "over", 4) == OS_OK);
            CHECK(os_stat(link, false, &fi) == OS_OK && fi.kind == OS_KIND_FILE);
            {
                char *data = NULL;
                size_t len = 0;
                CHECK(os_file_read_all(real, 0, 100, &data, &len) == OS_OK && len == 6 && memcmp(data, "target", 6) == 0);
                free(data);
            }
            CHECK(os_remove_file(dlink) == OS_OK);   /* the link, not the directory */
            CHECK(os_stat(sub, true, &fi) == OS_OK && fi.kind == OS_KIND_DIR);
            CHECK(os_remove_dir(sub) == OS_OK);
            CHECK(os_remove_file(link) == OS_OK);
        }
        CHECK(os_remove_file(real) == OS_OK);
    }

    /* executables */
    {
        char self[1024];
        CHECK(os_proc_self_path(self, sizeof self) == OS_OK);
        CHECK(os_path_is_absolute(self));
        CHECK(os_file_is_executable(self));
        CHECK(os_stat(self, true, &fi) == OS_OK && fi.kind == OS_KIND_FILE && fi.size > 0);
        CHECK(!os_file_is_executable(g_tmp));
        char tiny[4];
        CHECK(os_proc_self_path(tiny, sizeof tiny) == OS_ERR_TOO_LONG);
    }

    CHECK(os_remove_dir(g_tmp) == OS_OK);
}

/* ---- processes ----------------------------------------------------------- */

static void test_proc_env(void)
{
    static char big[65536];
    char buf[1024];
    char cwd[1024], cwd2[1024], tmp[512];

    CHECK(os_getenv("PATH", big, sizeof big) == OS_OK && big[0]);
    CHECK(os_getenv("OS_TEST_SURELY_UNSET_VARIABLE", buf, sizeof buf) == OS_ERR_NOT_FOUND && buf[0] == 0);
    CHECK(os_getenv("PATH", buf, 3) == OS_ERR_TOO_LONG);
#ifdef _WIN32
    os_win_test_setenv("OS_TEST_EMPTY", "");
    CHECK(os_getenv("OS_TEST_EMPTY", buf, sizeof buf) == OS_ERR_NOT_FOUND);
    os_win_test_setenv("OS_TEST_UTF", "h\xC3\xA9llo \xE2\x82\xAC \xF0\x9F\x98\x80");
    CHECK(os_getenv("OS_TEST_UTF", buf, sizeof buf) == OS_OK &&
          strcmp(buf, "h\xC3\xA9llo \xE2\x82\xAC \xF0\x9F\x98\x80") == 0);
    os_win_test_setenv("OS_TEST_UTF", NULL);
    CHECK(os_getenv("OS_TEST_UTF", buf, sizeof buf) == OS_ERR_NOT_FOUND);
#endif

    CHECK(os_cwd(cwd, sizeof cwd) == OS_OK && os_path_is_absolute(cwd));
    CHECK(os_temp_dir("oscwd-", tmp, sizeof tmp) == OS_OK);
    CHECK(os_chdir(tmp) == OS_OK);
    {
        char real[512];
        CHECK(os_cwd(cwd2, sizeof cwd2) == OS_OK);
        CHECK(os_real_path(tmp, real, sizeof real) == OS_OK && os_path_equal(cwd2, real));
        CHECK(os_file_write_atomic("rel.txt", "r", 1) == OS_OK);   /* relative paths use the cwd */
        char rf[1024];
        path_in(rf, sizeof rf, tmp, "rel.txt");
        OsFileInfo fi;
        CHECK(os_stat(rf, true, &fi) == OS_OK && fi.size == 1);
        CHECK(os_remove_file("rel.txt") == OS_OK);
    }
    CHECK(os_chdir(cwd) == OS_OK);
    CHECK(os_remove_dir(tmp) == OS_OK);
    CHECK(os_chdir(tmp) == OS_ERR_NOT_FOUND);
}

#ifdef _WIN32

static void test_spawn(void)
{
    char sysroot[512], exe[1024], ping[1024];
    OsProc p;
    int code = -1;
    CHECK(os_getenv("SystemRoot", sysroot, sizeof sysroot) == OS_OK);
    CHECK(os_path_join(exe, sizeof exe, sysroot, "System32\\cmd.exe"));
    CHECK(os_path_join(ping, sizeof ping, sysroot, "System32\\ping.exe"));
    CHECK(os_file_is_executable(exe));

    {
        const char *argv[] = { exe, "/c", "exit 7", NULL };
        CHECK(os_proc_spawn(&p, exe, argv) == OS_OK && p.pid != 0 && p.h != 0);
        CHECK(os_proc_wait(&p, OS_WAIT_FOREVER, &code) == OS_PROC_EXITED);
        CHECK(code == 7);
        CHECK(os_proc_wait(&p, 0, &code) == OS_PROC_GONE);   /* spent */
    }
    {
        const char *argv[] = { ping, "-n", "60", "127.0.0.1", NULL };
        CHECK(os_proc_spawn(&p, ping, argv) == OS_OK);
        CHECK(os_proc_wait(&p, 50, &code) == OS_PROC_RUNNING);
        {
            char img[1024];
            CHECK(os_proc_image_path(p.pid, img, sizeof img) == OS_OK && os_path_is_absolute(img));
            CHECK(strlen(img) >= 8 && _stricmp(img + strlen(img) - 8, "ping.exe") == 0);
            CHECK(os_proc_image_path(p.pid, img, 4) == OS_ERR_TOO_LONG && img[0] == 0);
        }
        CHECK(os_proc_terminate(&p));
        CHECK(os_proc_wait(&p, 10000, &code) == OS_PROC_EXITED && code == 1);
        CHECK(!os_proc_terminate(&p));
    }
    {
        const char *argv[] = { ping, "-n", "60", "127.0.0.1", NULL };
        CHECK(os_proc_spawn(&p, ping, argv) == OS_OK);
        OsProc keep = p;
        os_proc_release(&p);
        CHECK(p.h == 0);
        CHECK(os_proc_wait(&p, 0, &code) == OS_PROC_GONE);
        /* clean up the child we let go: we still hold the same handle value? no: it is closed;
         * end it by pid through a fresh handle */
        os_win_test_kill_pid(keep.pid);
    }
    {
        const char *argv[] = { "a\"b", NULL };
        CHECK(os_proc_spawn(&p, exe, argv) == OS_ERR_BAD_PATH && p.h == 0);
    }
    {
        const char *argv[] = { "x", NULL };
        CHECK(os_proc_spawn(&p, "C:\\no\\such\\program.exe", argv) == OS_ERR_NOT_FOUND && p.h == 0);
    }
}

/* A junction is a reparse point that needs no privilege; mklink /J makes one. */
static void test_junction(void)
{
    char tmp[512], rp[512], target[1024], link[1024], viaj[1024], sysroot[512], cmd[1024];
    OsFileInfo fi;
    OsFile f = OS_FILE_INIT;
    OsProc p;
    int code = -1;
    CHECK(os_temp_dir("osjunc-", tmp, sizeof tmp) == OS_OK);
    CHECK(os_real_path(tmp, rp, sizeof rp) == OS_OK);
    path_in(target, sizeof target, rp, "target");
    path_in(link, sizeof link, rp, "jlink");
    CHECK(os_mkdir(target) == OS_OK);
    path_in(viaj, sizeof viaj, target, "x.txt");
    CHECK(os_file_write_atomic(viaj, "x", 1) == OS_OK);

    CHECK(os_getenv("SystemRoot", sysroot, sizeof sysroot) == OS_OK);
    CHECK(os_path_join(cmd, sizeof cmd, sysroot, "System32\\cmd.exe"));
    const char *argv[] = { cmd, "/c", "mklink", "/J", link, target, NULL };
    CHECK(os_proc_spawn(&p, cmd, argv) == OS_OK);
    CHECK(os_proc_wait(&p, OS_WAIT_FOREVER, &code) == OS_PROC_EXITED && code == 0);

    path_in(viaj, sizeof viaj, link, "x.txt");
    CHECK(os_stat(link, false, &fi) == OS_OK && fi.kind == OS_KIND_LINK);
    CHECK(os_stat(link, true, &fi) == OS_OK && fi.kind == OS_KIND_DIR);
    CHECK(os_file_open_read(viaj, 0, &f) == OS_OK);
    os_file_close(&f);
    CHECK(os_file_open_read(viaj, OS_OPEN_NOFOLLOW, &f) == OS_OK);   /* only the last part is checked */
    os_file_close(&f);
    CHECK(os_file_open_read(viaj, OS_OPEN_NO_LINKS, &f) == OS_ERR_LINK && f.h == -1);
    CHECK(os_file_open_read(link, OS_OPEN_NOFOLLOW, &f) == OS_ERR_LINK);
    {
        char real[1024], want[1024];
        path_in(want, sizeof want, target, "x.txt");
        CHECK(os_real_path(viaj, real, sizeof real) == OS_OK && os_path_equal(real, want));
    }
    {
        OsDir *d = NULL;
        const char *name;
        OsKind kind;
        int saw_link = 0;
        CHECK(os_dir_open(rp, &d) == OS_OK);
        while ((name = os_dir_next(d, &kind)) != NULL)
            if (strcmp(name, "jlink") == 0 && kind == OS_KIND_LINK) saw_link++;
        os_dir_close(&d);
        CHECK(saw_link == 1);
    }
    CHECK(os_remove_file(link) == OS_OK);   /* the junction, not what it points to */
    path_in(viaj, sizeof viaj, target, "x.txt");
    CHECK(os_stat(viaj, true, &fi) == OS_OK);
    CHECK(os_remove_file(viaj) == OS_OK);
    CHECK(os_remove_dir(target) == OS_OK);
    CHECK(os_remove_dir(tmp) == OS_OK);
}

/* ---- command line quoting ------------------------------------------------ */

static void expect_cmdline(const char *const *argv, const char *want)
{
    char buf[1024];
    CHECK(os_argv_to_cmdline(argv, buf, sizeof buf));
    if (strcmp(buf, want) != 0) {
        fprintf(stderr, "cmdline: got [%s] want [%s]\n", buf, want);
        failures++;
    }
}

static void test_cmdline(void)
{
    /* exact output, the MSVCRT rules */
    {
        const char *a[] = { "prog", "plain", NULL };
        expect_cmdline(a, "prog plain");
    }
    {
        const char *a[] = { "prog", "a b", "", "c\td", NULL };
        expect_cmdline(a, "prog \"a b\" \"\" \"c\td\"");
    }
    {
        const char *a[] = { "prog", "say \"hi\"", NULL };
        expect_cmdline(a, "prog \"say \\\"hi\\\"\"");
    }
    {
        const char *a[] = { "prog", "C:\\dir\\", "C:\\my dir\\", NULL };   /* only the closing quote doubles */
        expect_cmdline(a, "prog C:\\dir\\ \"C:\\my dir\\\\\"");
    }
    {
        const char *a[] = { "prog", "a\\\\\"b", NULL };   /* two backslashes then a quote */
        expect_cmdline(a, "prog \"a\\\\\\\\\\\"b\"");
    }
    {
        const char *a[] = { "C:\\Program Files\\x.exe", "-v", NULL };   /* argv[0] quoted, no escapes */
        expect_cmdline(a, "\"C:\\Program Files\\x.exe\" -v");
    }
    {
        char buf[16];
        const char *a[] = { "prog", "some long argument", NULL };
        CHECK(!os_argv_to_cmdline(a, buf, sizeof buf) && buf[0] == 0);
        const char *b[] = { "a\"b", NULL };   /* argv[0] cannot hold a quote */
        CHECK(!os_argv_to_cmdline(b, buf, sizeof buf));
        const char *c[] = { "ab", NULL };
        CHECK(os_argv_to_cmdline(c, buf, 2) == false);   /* no room for the NUL */
        CHECK(os_argv_to_cmdline(c, buf, 3) && strcmp(buf, "ab") == 0);
    }

    /* round trip through CommandLineToArgvW */
    static const char *const vecs[20][8] = {
        { "prog", NULL },
        { "prog", "a", "b", "c", NULL },
        { "prog", "a b", "c  d", NULL },
        { "prog", "", "", NULL },
        { "prog", "\"", NULL },
        { "prog", "\"\"", "\"a\"", NULL },
        { "prog", "trailing\\", NULL },
        { "prog", "trailing space\\", NULL },
        { "prog", "two\\\\", "two space\\\\", NULL },
        { "prog", "\\\"", "\\\\\"", "\\\\\\\"", NULL },
        { "prog", "a\\b\\c", "C:\\path\\to\\file", NULL },
        { "prog", "a b\\\"c d\\\\", NULL },
        { "prog", "tab\there", "\t", " ", NULL },
        { "prog", "--opt=\"quoted value\"", "-x=a b", NULL },
        { "prog", "caf\xC3\xA9 \xE2\x82\xAC", "\xF0\x9F\x98\x80", NULL },
        { "prog", "a\"b\"c", "\"a b\" \"c d\"", NULL },
        { "C:\\Program Files\\app\\app.exe", "x", NULL },
        { "C:\\dir with space\\", "y", NULL },
        { "prog", "\\\\server\\share\\dir with space\\", "\\\\?\\C:\\a b", NULL },
        { "prog", "=", "a=b c", ";", "&|<>^%PATH%", "*?", "a\nb", NULL },
    };
    for (int v = 0; v < 20; v++) {
        const char *const *argv = vecs[v];
        int want = 0;
        while (argv[want]) want++;
        char buf[1024];
        char got[16][512];
        if (!os_argv_to_cmdline(argv, buf, sizeof buf)) {
            fprintf(stderr, "vector %d: os_argv_to_cmdline failed\n", v);
            failures++;
            continue;
        }
        int n = os_win_test_split_cmdline(buf, got, 16);
        bool same = n == want;
        for (int i = 0; same && i < want; i++)
            if (strcmp(got[i], argv[i]) != 0) same = false;
        if (!same) {
            fprintf(stderr, "vector %d: round trip differs; cmdline [%s], %d args back, want %d\n", v, buf, n, want);
            for (int i = 0; i < n; i++) fprintf(stderr, "   [%s]\n", got[i]);
            failures++;
        }
    }
}

#endif /* _WIN32 */

int test_os(void)
{
    failures = 0;
    test_threads();
    test_time();
    test_path();
    test_files();
    test_proc_env();
#ifdef _WIN32
    test_spawn();
    test_junction();
    test_cmdline();
#endif
    return failures;
}
