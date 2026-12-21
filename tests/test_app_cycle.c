/* T4m: captures one after the other in one app (plan 4.9 "New capture"). Runs the
 * real App offscreen (the screenshot path) against the fake helper:
 *   1. fake mode: three captures, each after the previous one ended; a fresh
 *      `profiler-helper --fake --once` per capture. After each: one helper child
 *      at most, one temporary directory at most, the same thread count and the
 *      same virtual size (arenas released) as after the first. After app_destroy:
 *      no child, no temporary directory, threads and virtual size back to the start.
 *   2. a helper that is not --once, reached by socket (the real helper's way):
 *      a launch, the capture ends, a second launch makes a new session on a new
 *      connection to the same helper process.
 * Own main: built twice, plain and under ThreadSanitizer (CMakeLists.txt). */
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>
#include <unistd.h>

#ifdef __APPLE__
#include <libproc.h>
#include <mach/mach.h>
#endif

#include "ipc/protocol.h"
#include "ui/app.h"

#ifndef HELPER_PATH
#define HELPER_PATH "profiler-helper"
#endif

/* ThreadSanitizer's runtime starts one background thread with the first thread created. */
#define TSAN_THREADS 0
#if defined(__SANITIZE_THREAD__)
#undef TSAN_THREADS
#define TSAN_THREADS 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#undef TSAN_THREADS
#define TSAN_THREADS 1
#endif
#endif

extern char **environ;
static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static int children(void)
{
#ifdef __APPLE__
    pid_t pids[64];
    int n = proc_listchildpids(getpid(), pids, sizeof pids);
    return n < 0 ? 0 : n / (int)sizeof(pid_t);
#else
    return 0;
#endif
}

static int threads(void)
{
#ifdef __APPLE__
    thread_act_array_t list;
    mach_msg_type_number_t n = 0;
    if (task_threads(mach_task_self(), &list, &n) != KERN_SUCCESS) return 0;
    for (mach_msg_type_number_t i = 0; i < n; i++) mach_port_deallocate(mach_task_self(), list[i]);
    vm_deallocate(mach_task_self(), (vm_address_t)list, n * sizeof *list);
    return (int)n;
#else
    return 0;
#endif
}

static long long vsize_mb(void)
{
#ifdef __APPLE__
    task_vm_info_data_t info;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &n) != KERN_SUCCESS) return 0;
    return (long long)(info.virtual_size >> 20);
#else
    return 0;
#endif
}

static int entries(const char *dir)
{
    DIR *d = opendir(dir);
    int n = 0;
    struct dirent *e;
    if (!d) return -1;
    while ((e = readdir(d)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n++;
    closedir(d);
    return n;
}

static uint32_t cpu_samples(const App *a)
{
    SessionSnapshot snap;
    session_snapshot(app_session(a), &snap);
    return snap.cpu_samples;
}

static size_t launch_record(unsigned char *buf, size_t cap, uint32_t seq)
{
    static const char strs[] = "/bin/target\0/tmp\0target\0-x\0HOME=/tmp";
    CmdLaunch *m = (CmdLaunch *)(void *)buf;
    if (cap < sizeof *m + sizeof strs + 8) return 0;
    memset(buf, 0, sizeof *m + sizeof strs + 8);
    m->h.type = CMD_LAUNCH;
    m->seq = seq;
    m->rate_hz = 1000;
    m->flags = CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN;
    m->argc = 2;
    m->envc = 1;
    m->strings_len = sizeof strs;
    memcpy(m->strings, strs, sizeof strs);
    m->h.size = (uint32_t)RECORD_PAD(sizeof(CmdLaunch) + sizeof strs);
    return m->h.size;
}

static void fake_captures(const char *tmp)
{
    int t0 = threads(), c0 = children();
    long long v0 = vsize_mb();
    AppOptions opt;
    memset(&opt, 0, sizeof opt);
    opt.fake = true;
    opt.screenshot = true;
    opt.helper_path = HELPER_PATH;
    opt.captures = 1;
    App *a = app_create(&opt, NULL);
    CHECK(a != NULL);
    if (!a) return;

    CHECK(!app_request_capture(a)); /* refused while the first capture runs */
    int t1 = 0;
    long long v1 = 0;
    uint32_t last_epoch = 0;
    for (uint32_t i = 0; i < 3; i++) {
        if (i > 0) {
            unsigned char rec[256];
            CHECK(launch_record(rec, sizeof rec, 300) > 0);
            ((RecordHeader *)(void *)rec)->size = 12; /* not a multiple of 8: refused, like feed_send */
            CHECK(!app_send_command(a, rec));
            CHECK(app_request_capture(a));
            CHECK(launch_record(rec, sizeof rec, 301) > 0);
            CHECK(!app_send_command(a, rec)); /* one request is already pending */
            CHECK(!app_request_capture(a));
        }
        char png[600];
        snprintf(png, sizeof png, "%s/cycle%u.png", tmp, (unsigned)i);
        CHECK(app_screenshot(a, png, 640, 480) == 0);
        CHECK(app_captures_started(a) == i + 1);
        CHECK(cpu_samples(a) == 190);                   /* the whole synthetic stream, from this capture only */
        CHECK(i == 0 || session_epoch(app_session(a)) > last_epoch); /* epochs rise across sessions */
        last_epoch = session_epoch(app_session(a));
        CHECK(children() - c0 <= 1);                    /* at most this capture's helper (an exited one is a zombie the list skips); older ones are reaped */
        CHECK(entries(tmp) <= 4);                       /* the pngs and one fake dir: never an older dir */
        if (i == 0) { t1 = threads(); v1 = vsize_mb(); }
        else {
            CHECK(threads() == t1);
            CHECK(llabs(vsize_mb() - v1) < 1024);
        }
    }
    app_destroy(a);
    CHECK(children() == c0);
    if (threads() != t0 + TSAN_THREADS) fprintf(stderr, "threads: %d at the start, %d after app_destroy\n", t0, threads());
    CHECK(threads() == t0 + TSAN_THREADS);
    CHECK(llabs(vsize_mb() - v0) < 1024);
    int st;
    CHECK(waitpid(-1, &st, WNOHANG) == -1 && errno == ECHILD);
}

/* One helper process that stays up, two GUI connections after each other. */
static void persistent_helper(const char *tmp)
{
    char sock[600];
    snprintf(sock, sizeof sock, "%s/persist.sock", tmp);
    char *argv[] = { (char *)HELPER_PATH, (char *)"--fake", (char *)"--socket", sock, NULL };
    pid_t hp;
    CHECK(posix_spawn(&hp, HELPER_PATH, NULL, NULL, argv, environ) == 0);
    struct stat sb;
    for (int i = 0; i < 500 && stat(sock, &sb) != 0; i++) usleep(10000);
    CHECK(stat(sock, &sb) == 0);

    AppOptions opt;
    memset(&opt, 0, sizeof opt);
    opt.screenshot = true;
    opt.socket_path = sock;
    opt.captures = 1;
    App *a = app_create(&opt, NULL);
    CHECK(a != NULL);
    if (a) {
        unsigned char rec[256];
        for (uint32_t i = 0; i < 2; i++) {
            CHECK(launch_record(rec, sizeof rec, 200 + i) > 0);
            CHECK(app_send_command(a, rec)); /* first: queued for the connection; second: the capture ended, so a new session */
            char png[600];
            snprintf(png, sizeof png, "%s/persist%u.png", tmp, (unsigned)i);
            CHECK(app_screenshot(a, png, 640, 480) == 0);
            CHECK(app_captures_started(a) == i + 1);
            CHECK(cpu_samples(a) > 0);
        }
        app_destroy(a);
    }
    int st;
    CHECK(kill(hp, 0) == 0);                  /* the helper outlived both connections */
    kill(hp, SIGTERM);
    CHECK(waitpid(hp, &st, 0) == hp);
    unlink(sock);
    snprintf(sock, sizeof sock, "%s/persist.sock.lock", tmp);
    unlink(sock);
}

int main(void)
{
    char tmp[512];
    const char *base = getenv("TMPDIR");
    snprintf(tmp, sizeof tmp, "%s/t4m-XXXXXX", base && *base ? base : "/tmp");
    if (!mkdtemp(tmp)) { perror("mkdtemp"); return 1; }
    setenv("TMPDIR", tmp, 1); /* feed_start_fake's directories land here, and nowhere else */

    fake_captures(tmp);
    persistent_helper(tmp);

    char p[700];
    for (int i = 0; i < 3; i++) { snprintf(p, sizeof p, "%s/cycle%d.png", tmp, i); unlink(p); }
    for (int i = 0; i < 2; i++) { snprintf(p, sizeof p, "%s/persist%d.png", tmp, i); unlink(p); }
    CHECK(rmdir(tmp) == 0); /* nothing else was left behind */
    printf(failures ? "test_app_cycle: %d failures\n" : "test_app_cycle: ok\n", failures);
    return failures != 0;
}
