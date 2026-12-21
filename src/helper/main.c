/* Privileged capture helper entry point (plan 4.1). */
#include <errno.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "capture/fake/fake_backend.h"
#include "capture/fake/fake_modules.h"
#include "capture/selftest.h"
#include "helper/helper.h"
#include "ipc/protocol.h"
#include "ipc/transport.h"

static volatile int g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static bool fake_belongs(uint32_t pid, uint32_t uid)
{
    (void)uid;
    return pid == FAKE_PID_TARGET;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [--fake] [--socket <path>] [--uid <n>] [--gid <n>] [--once] [--queue-bytes <n>]\n"
            "       %s --selfcheck   (macOS, root)\n"
            "       %s --selftest [--fake]   (macOS, root; --fake: the synthetic backend, no root)\n"
            "Capture helper for the profiler. Without --fake it serves the real backend and\n"
            "must run as root (sudo); targets run as the invoking user. --fake serves the\n"
            "synthetic backend and needs no root.\n",
            argv0, argv0, argv0);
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

int main(int argc, char **argv)
{
    HelperConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.queue_bytes = 4u << 20;
    cfg.stop_flag = &g_stop;
    bool fake = false, have_uid = false, have_gid = false, uid_from_sudo = false, selftest = false;
    const char *sock = NULL;
#ifdef __APPLE__
    /* The selftest's workload (T5c): launched as the user by --selftest. */
    if (argc >= 2 && !strcmp(argv[1], "--selftest-workload")) return backend_native_selftest_workload(argc - 2, argv + 2);
#endif
    for (int i = 1; i < argc; i++) {
#ifdef __APPLE__
        if (!strcmp(argv[i], "--selfcheck")) return backend_native_selfcheck(); /* root; T1d */
#endif
        if (!strcmp(argv[i], "--selftest")) selftest = true; /* T5c */
        else if (!strcmp(argv[i], "--fake")) fake = true;
        else if (!strcmp(argv[i], "--once")) cfg.once = true;
        else if (!strcmp(argv[i], "--socket") && i + 1 < argc) sock = argv[++i];
        else if (!strcmp(argv[i], "--uid") && i + 1 < argc) {
            if (!parse_id(argv[++i], &cfg.uid)) { fprintf(stderr, "profiler-helper: bad --uid\n"); return 2; }
            have_uid = true;
        } else if (!strcmp(argv[i], "--gid") && i + 1 < argc) {
            if (!parse_id(argv[++i], &cfg.gid)) { fprintf(stderr, "profiler-helper: bad --gid\n"); return 2; }
            have_gid = true;
        } else if (!strcmp(argv[i], "--queue-bytes") && i + 1 < argc) {
            uint32_t n;
            if (!parse_id(argv[++i], &n)) { fprintf(stderr, "profiler-helper: bad --queue-bytes\n"); return 2; }
            cfg.queue_bytes = n; /* clamped up to IPC_QUEUE_MIN by the transport */
        } else { usage(argv[0]); return 2; }
    }
    /* Whose targets to launch: never root. As root the identity must be given
     * (--uid, or SUDO_UID from the elevation that started us). */
    if (!have_uid) {
        if (geteuid() == 0) {
            if (!parse_id(getenv("SUDO_UID"), &cfg.uid)) {
                fprintf(stderr, "profiler-helper: running as root without --uid or a valid SUDO_UID\n");
                return 2;
            }
            uid_from_sudo = true;
        } else cfg.uid = (uint32_t)getuid();
    }
    if (!have_gid) {
        /* SUDO_GID goes with SUDO_UID only; a uid from --uid gets its own group. */
        struct passwd *pw;
        if (uid_from_sudo && parse_id(getenv("SUDO_GID"), &cfg.gid)) {}
        else if (have_uid || uid_from_sudo) {
            if ((pw = getpwuid((uid_t)cfg.uid)) == NULL) {
                fprintf(stderr, "profiler-helper: no gid for uid %u; pass --gid\n", cfg.uid);
                return 2;
            }
            cfg.gid = (uint32_t)pw->pw_gid;
        } else cfg.gid = (uint32_t)getgid();
    }
    if (cfg.uid == 0 || cfg.gid == 0) {
        fprintf(stderr, "profiler-helper: refusing to launch targets as root (uid %u gid %u)\n", cfg.uid, cfg.gid);
        return 2;
    }
    if (selftest) {
        if (fake) {
            SelftestEnv env;
            fake_selftest_env(&env, stdout);
            return selftest_run(&env, NULL);
        }
#ifdef __APPLE__
        return backend_native_selftest(cfg.uid, cfg.gid);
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
#ifdef __APPLE__
        /* The real backend (T1g): kernel tracing needs root. */
        if (geteuid() != 0) {
            fprintf(stderr, "profiler-helper: the real backend needs root (run it with sudo), or use --fake\n");
            return 2;
        }
        cfg.create = backend_create_native;
        cfg.belongs = backend_native_belongs;
        cfg.start_error = backend_native_start_error;
        cfg.kill_target = true; /* a launched target goes when the GUI does (plan 4.6 "Disconnect") */
#else
        usage(argv[0]);
        return 2;
#endif
    }

    char path[256];
    if (!sock) {
        if (!ipc_prepare_dir(SOCKET_DIR)) { fprintf(stderr, "profiler-helper: %s is not usable\n", SOCKET_DIR); return 1; }
        snprintf(path, sizeof path, SOCKET_PATH_FORMAT, cfg.uid);
        sock = path;
    }
    cfg.socket_path = sock;

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal; /* no SA_RESTART: poll returns */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    return helper_serve(&cfg);
}
