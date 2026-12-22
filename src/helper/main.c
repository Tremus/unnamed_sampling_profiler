/* Privileged capture helper entry point. */
#if !defined(_WIN32) && !defined(__APPLE__)
#define _POSIX_C_SOURCE 200809L /* sigaction, geteuid, getpwuid under -std=c99 (glibc) */
#endif
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <pwd.h>
#include <unistd.h>
#endif

#include "base/os_user.h"
#include "capture/fake/fake_backend.h"
#include "capture/fake/fake_modules.h"
#include "capture/selftest.h"
#include "helper/helper.h"
#include "ipc/protocol.h"
#include "ipc/transport.h"

#ifdef _WIN32
#include <windows.h> /* after the project headers: winerror.h defines SEVERITY_ERROR, an events.h name */
#endif

static volatile int g_stop;

static void on_signal(int sig)
{
#ifdef _WIN32
    /* The C runtime resets the handler to the default before calling it: a
     * second Ctrl-C would then kill the helper before it restores tracing and
     * ends its targets. */
    signal(sig, on_signal);
#else
    (void)sig;
#endif
    g_stop = 1;
}

#ifdef _WIN32
static HANDLE g_gui;

static DWORD WINAPI gui_wait(LPVOID arg)
{
    (void)arg;
    WaitForSingleObject(g_gui, INFINITE);
    g_stop = 1;
    return 0;
}

/* Watch the GUI's process: g_stop is set when it ends. False when it cannot
 * be opened (gone already). */
static bool gui_watch(uint32_t pid)
{
    g_gui = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!g_gui) return false;
    HANDLE t = CreateThread(NULL, 0, gui_wait, NULL, 0, NULL);
    if (!t) return false;
    CloseHandle(t);
    return true;
}
#endif

static bool fake_belongs(uint32_t pid, const OsUser *user)
{
    (void)user;
    return pid == FAKE_PID_TARGET;
}

static void usage(const char *argv0)
{
#ifdef _WIN32
    fprintf(stderr,
            "usage: %s [--fake] [--socket <pipe>] [--once] [--queue-bytes <n>] [--gui-pid <pid>]\n"
            "       %s --selfcheck   (elevated)\n"
            "       %s --selftest [--fake]   (elevated; --fake: the synthetic backend, unelevated)\n"
            "Capture helper for the profiler. Without --fake it serves the real backend and\n"
            "must run elevated (an administrator terminal); targets run as the connected\n"
            "user, unelevated. --fake serves the synthetic backend and needs no elevation.\n"
            "--socket takes a pipe name, \\\\.\\pipe\\<name>.\n",
            argv0, argv0, argv0);
#else
    fprintf(stderr,
            "usage: %s [--fake] [--socket <path>] [--uid <n>] [--gid <n>] [--once] [--queue-bytes <n>]\n"
            "       %s --selfcheck   (macOS, root)\n"
            "       %s --selftest [--fake]   (macOS, root; --fake: the synthetic backend, no root)\n"
            "Capture helper for the profiler. Without --fake it serves the real backend and\n"
            "must run as root (sudo); targets run as the invoking user. --fake serves the\n"
            "synthetic backend and needs no root.\n",
            argv0, argv0, argv0);
#endif
}

static bool parse_id(const char *s, uint32_t *out)
{
    if (!s || !*s || *s == '-') return false;
    char *end;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || *end || v > 0xfffffffeul) return false;
    *out = (uint32_t)v;
    return true;
}

#ifndef _WIN32
/* The served user: never root. As root the identity
 * must be given (--uid, or SUDO_UID from the elevation that started us).
 * Returns 0, or the exit status after a message. */
static int served_user(OsUser *user, bool have_uid, uint32_t uid, bool have_gid, uint32_t gid)
{
    bool uid_from_sudo = false;
    if (!have_uid) {
        if (geteuid() == 0) {
            if (!parse_id(getenv("SUDO_UID"), &uid)) {
                fprintf(stderr, "profiler-helper: running as root without --uid or a valid SUDO_UID\n");
                return 2;
            }
            uid_from_sudo = true;
        } else uid = (uint32_t)getuid();
    }
    if (!have_gid) {
        /* SUDO_GID goes with SUDO_UID only; a uid from --uid gets its own group. */
        struct passwd *pw;
        if (uid_from_sudo && parse_id(getenv("SUDO_GID"), &gid)) {}
        else if (have_uid || uid_from_sudo) {
            if ((pw = getpwuid((uid_t)uid)) == NULL) {
                fprintf(stderr, "profiler-helper: no gid for uid %u; pass --gid\n", uid);
                return 2;
            }
            gid = (uint32_t)pw->pw_gid;
        } else gid = (uint32_t)getgid();
    }
    if (uid == 0 || gid == 0 || os_user_from_ids(user, uid, gid) != OS_OK) {
        fprintf(stderr, "profiler-helper: refusing to launch targets as root (uid %u gid %u)\n", uid, gid);
        return 2;
    }
    return 0;
}
#endif

int main(int argc, char **argv)
{
    HelperConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.queue_bytes = 4u << 20;
    cfg.stop_flag = &g_stop;
    bool fake = false, selftest = false;
#ifdef _WIN32
    uint32_t gui_pid = 0;
#endif
    const char *endpoint = NULL;
#ifndef _WIN32
    bool have_uid = false, have_gid = false;
    uint32_t uid = 0, gid = 0;
#endif
#if defined(__APPLE__) || defined(_WIN32)
    /* The selftest's workload: launched as the user by --selftest. */
    if (argc >= 2 && !strcmp(argv[1], "--selftest-workload")) return backend_native_selftest_workload(argc - 2, argv + 2);
#endif
#ifdef _WIN32
    /* The selfcheck's burner child: started by --selfcheck, attached to. */
    if (argc == 4 && !strcmp(argv[1], "--selfcheck-burn")) {
        uint32_t ms, parent;
        if (!parse_id(argv[2], &ms) || ms > 600000 || !parse_id(argv[3], &parent)) return 2;
        return backend_native_selfcheck_burn(ms, parent);
    }

#endif

    for (int i = 1; i < argc; i++) {
#if defined(__APPLE__) || defined(_WIN32)
        if (!strcmp(argv[i], "--selfcheck")) return backend_native_selfcheck(); /* root, elevated */
#endif
        if (!strcmp(argv[i], "--selftest")) selftest = true;
        else if (!strcmp(argv[i], "--fake")) fake = true;
        else if (!strcmp(argv[i], "--once")) cfg.once = true;
        else if (!strcmp(argv[i], "--socket") && i + 1 < argc) endpoint = argv[++i];
#ifndef _WIN32
        else if (!strcmp(argv[i], "--uid") && i + 1 < argc) {
            if (!parse_id(argv[++i], &uid)) { fprintf(stderr, "profiler-helper: bad --uid\n"); return 2; }
            have_uid = true;
        } else if (!strcmp(argv[i], "--gid") && i + 1 < argc) {
            if (!parse_id(argv[++i], &gid)) { fprintf(stderr, "profiler-helper: bad --gid\n"); return 2; }
            have_gid = true;
        }
#endif
#ifdef _WIN32
        else if (!strcmp(argv[i], "--gui-pid") && i + 1 < argc) {
            if (!parse_id(argv[++i], &gui_pid) || !gui_pid) { fprintf(stderr, "profiler-helper: bad --gui-pid\n"); return 2; }
        }
#endif
        else if (!strcmp(argv[i], "--queue-bytes") && i + 1 < argc) {
            uint32_t n;
            if (!parse_id(argv[++i], &n)) { fprintf(stderr, "profiler-helper: bad --queue-bytes\n"); return 2; }
            cfg.queue_bytes = n; /* clamped up to IPC_QUEUE_MIN by the transport */
        } else { usage(argv[0]); return 2; }
    }

    /* The served user: the endpoint's owner and the peer check. Windows: this
     * process's own token user (an elevated process of the GUI's
     * account); each connection brings its own OsUser for launches. */
    OsUser user;
#ifdef _WIN32
    if (os_user_current(&user) != OS_OK) {
        fprintf(stderr, "profiler-helper: cannot read this process's user\n");
        return 2;
    }
#else
    int ust = served_user(&user, have_uid, uid, have_gid, gid);
    if (ust) return ust;
#endif
    cfg.user = &user;

    if (selftest) {
        if (fake) {
            SelftestEnv env;
            fake_selftest_env(&env, stdout);
            return selftest_run(&env, NULL);
        }
#if defined(__APPLE__) || defined(_WIN32)
        return backend_native_selftest(&user); /* Windows too */
#else
        usage(argv[0]);
        return 2;
#endif
    }
    if (fake) {
        cfg.create = backend_create_fake;
        cfg.belongs = fake_belongs;
        cfg.kill_target = false; /* the fake target is not a process */
    } else {
#if defined(__APPLE__)
        /* The real backend: kernel tracing needs root. */
        if (geteuid() != 0) {
            fprintf(stderr, "profiler-helper: the real backend needs root (run it with sudo), or use --fake\n");
            return 2;
        }
        cfg.create = backend_create_native;
        cfg.belongs = backend_native_belongs;
        cfg.start_error = backend_native_start_error;
        cfg.kill_target = true; /* a launched target goes when the GUI does */
#elif defined(_WIN32)
        /* The real backend: ETW's system logger needs an elevated token (High
         * integrity or above). The served user's integrity is this process's. */
        if (os_user_integrity(&user) < 0x3000u) {
            fprintf(stderr, "profiler-helper: the real backend needs an elevated terminal (run as administrator), or use --fake\n");
            return 2;
        }
        cfg.create = backend_create_native; /* ETW (src/capture/windows) */
        cfg.belongs = backend_native_belongs;
        cfg.start_error = backend_native_start_error;
        cfg.target_proc = backend_native_target_proc; /* required here: a handle, never a bare pid */
        cfg.kill_target = true; /* a launched target goes when the GUI does */
#else
        usage(argv[0]);
        return 2;
#endif
    }

    char path[IPC_ENDPOINT_MAX];
    if (!endpoint) {
        if (!ipc_default_endpoint(&user, path, sizeof path)) {
            fprintf(stderr, "profiler-helper: no default endpoint for this user\n");
            return 1;
        }
        endpoint = path;
    }
    cfg.endpoint = endpoint;

#ifdef _WIN32
    /* Ctrl-C and Ctrl-Break: the C runtime's signal() sits on
     * SetConsoleCtrlHandler and calls these on a thread of its own; the loop
     * sees the flag within 100 ms. */
    signal(SIGINT, on_signal);
    signal(SIGBREAK, on_signal);
    signal(SIGTERM, on_signal);
    /* --gui-pid: started hidden by the GUI's "Start helper", the helper
     * ends with that GUI, as Ctrl-C would end it (tracing restored, targets
     * ended), so no invisible helper is left behind. */
    if (gui_pid && !gui_watch(gui_pid)) {
        fprintf(stderr, "profiler-helper: the GUI (pid %u) is not running\n", gui_pid);
        return 2;
    }
#else
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal; /* no SA_RESTART: poll returns */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
#endif
    return helper_serve(&cfg);
}
