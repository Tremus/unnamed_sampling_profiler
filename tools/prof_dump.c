/* prof-dump: a command-line client of the capture helper (plan 5.1, T1i).
 *
 * Connects to the helper's socket, starts a launch or an attach, reads the
 * event stream for N seconds (or until the helper ends the capture), and
 * prints a report shaped like the spike's: samples received against the count
 * predicted from on-CPU time, wait stacks, per-thread on-CPU time and
 * preemptions, top wakers, modules, lost events. Addresses stay raw.
 *
 *   prof-dump [-S socket] [-s seconds] [-r hz] [-W] [-C] -- program [args...]
 *   prof-dump [-S socket] [-s seconds] [-r hz] [-W] [-C] -p pid
 *
 * Exit status: 0 the capture ended and was reported, 1 a failure, 2 usage. */
#define _GNU_SOURCE 1
#define _DARWIN_C_SOURCE 1 /* stpcpy, getopt, clock_gettime under -std=c99 */
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <limits.h>

#include "prof_report.h"
#include "capture/backend.h"
#include "capture/events.h"
#include "ipc/protocol.h"
#include "ipc/transport.h"

/* ------------------------------------------------------------------ main */

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void usage(void)
{
    fprintf(stderr,
            "usage: prof-dump [-S socket] [-s seconds] [-r hz] [-W] [-C] -- <program> [args...]\n"
            "       prof-dump [-S socket] [-s seconds] [-r hz] [-W] [-C] -p <pid>\n"
            "  -S socket   the helper's socket (default %s with your uid)\n"
            "  -s seconds  capture length, default 5\n"
            "  -r hz       sample rate, default %u\n"
            "  -W          no wait stacks      -C  do not follow child processes\n",
            SOCKET_PATH_FORMAT, RATE_HZ_DEFAULT);
    exit(2);
}

static bool resolve_exe(const char *name, const char *cwd, char *out, size_t cap)
{
    if (strchr(name, '/')) {
        int n = name[0] == '/' ? snprintf(out, cap, "%s", name) : snprintf(out, cap, "%s/%s", cwd, name);
        return n > 0 && (size_t)n < cap;
    }
    const char *path = getenv("PATH");
    if (!path) path = "/usr/bin:/bin";
    for (;;) {
        const char *e = strchr(path, ':');
        size_t dl = e ? (size_t)(e - path) : strlen(path);
        int n;
        if (dl == 0) n = snprintf(out, cap, "%s/%s", cwd, name);
        else if (path[0] == '/') n = snprintf(out, cap, "%.*s/%s", (int)dl, path, name);
        else n = snprintf(out, cap, "%s/%.*s/%s", cwd, (int)dl, path, name);
        if (n > 0 && (size_t)n < cap && access(out, X_OK) == 0) return true;
        if (!e) break;
        path = e + 1;
    }
    return false;
}

/* Reads records until the reply to seq; events seen on the way are counted. */
static bool wait_reply(IpcConn *c, uint32_t seq, ProtoReply *rep)
{
    for (;;) {
        const RecordHeader *h;
        IpcRecStatus st = ipc_conn_recv(c, 5000, &h);
        if (st != IPC_REC_OK) return false;
        if (h->type == PROTO_REPLY) {
            if (h->size < sizeof *rep) return false;
            memcpy(rep, h, sizeof *rep);
            if (rep->seq == seq) return true;
        } else if (h->type < 0x100) {
            prof_report_event(h);
        }
    }
}

int main(int argc, char **argv)
{
    double seconds = 5;
    uint32_t hz = RATE_HZ_DEFAULT, flags = CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN, attach_pid = 0;
    char sockbuf[PATH_MAX];
    const char *sock = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "S:s:r:p:WC")) != -1) {
        switch (opt) {
        case 'S': sock = optarg; break;
        case 's': {
            char *end;
            seconds = strtod(optarg, &end);
            if (end == optarg || *end || !isfinite(seconds) || seconds > 86400) usage();
            break;
        }
        case 'r': hz = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 'p': attach_pid = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 'W': flags &= ~CAPTURE_WAIT_STACKS; break;
        case 'C': flags &= ~CAPTURE_FOLLOW_CHILDREN; break;
        default: usage();
        }
    }
    bool launching = optind > 1 && optind < argc && strcmp(argv[optind - 1], "--") == 0;
    if (launching == (attach_pid != 0) || seconds <= 0) usage();
    if (!sock) {
        snprintf(sockbuf, sizeof sockbuf, SOCKET_PATH_FORMAT, (unsigned)getuid());
        sock = sockbuf;
    }

    int fd = ipc_connect(sock);
    if (fd < 0) { fprintf(stderr, "prof-dump: cannot connect to %s: %s\n", sock, strerror(errno)); return 1; }
    IpcConn c;
    if (!ipc_conn_init(&c, fd, 1u << 20)) { close(fd); return 1; }

    const RecordHeader *h;
    if (ipc_conn_recv(&c, 5000, &h) != IPC_REC_OK || h->type != PROTO_HELLO || h->size < sizeof(ProtoHello)) {
        fprintf(stderr, "prof-dump: no hello from the helper\n");
        return 1;
    }
    const ProtoHello *ph = (const ProtoHello *)(const void *)h;
    if (ph->magic != PROTOCOL_MAGIC || ph->version != PROTOCOL_VERSION) {
        fprintf(stderr, "prof-dump: helper speaks another protocol version (%u)\n", ph->version);
        return 1;
    }
    ProtoHello hello;
    memset(&hello, 0, sizeof hello);
    hello.h.size = sizeof hello;
    hello.h.type = CMD_HELLO;
    hello.magic = PROTOCOL_MAGIC;
    hello.version = PROTOCOL_VERSION;
    if (!ipc_conn_send_blocking(&c, &hello, 2000)) return 1;

    /* the start command */
    uint8_t *buf = NULL;
    size_t len = 0;
    if (launching) {
        int nargs = argc - optind;
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof cwd)) { perror("prof-dump: getcwd"); return 1; }
        /* The helper wants an absolute path (protocol.h): resolve here, as
         * the user, against our own PATH. */
        char exe[PATH_MAX];
        if (!resolve_exe(argv[optind], cwd, exe, sizeof exe)) {
            fprintf(stderr, "prof-dump: cannot find %s\n", argv[optind]);
            return 1;
        }
        extern char **environ;
        size_t envc = 0, slen = strlen(exe) + 1 + strlen(cwd) + 1;
        for (int i = 0; i < nargs; i++) slen += strlen(argv[optind + i]) + 1;
        for (char **e = environ; *e; e++) { slen += strlen(*e) + 1; envc++; }
        if (nargs > (int)LAUNCH_ARGS_MAX || envc > LAUNCH_ENV_MAX || sizeof(CmdLaunch) + slen > RECORD_SIZE_MAX) {
            fprintf(stderr, "prof-dump: command line or environment too large\n");
            return 1;
        }
        len = RECORD_PAD(sizeof(CmdLaunch) + slen);
        buf = calloc(1, len);
        if (!buf) return 1;
        CmdLaunch *m = (CmdLaunch *)(void *)buf;
        m->h.size = (uint32_t)len;
        m->h.type = CMD_LAUNCH;
        m->seq = 1;
        m->rate_hz = hz;
        m->flags = flags;
        m->argc = (uint32_t)nargs;
        m->envc = (uint32_t)envc;
        m->strings_len = (uint32_t)slen;
        char *p = m->strings;
        p = stpcpy(p, exe) + 1;
        p = stpcpy(p, cwd) + 1;
        for (int i = 0; i < nargs; i++) p = stpcpy(p, argv[optind + i]) + 1;
        for (char **e = environ; *e; e++) p = stpcpy(p, *e) + 1;
    } else {
        len = sizeof(CmdAttach);
        buf = calloc(1, len);
        if (!buf) return 1;
        CmdAttach *m = (CmdAttach *)(void *)buf;
        m->h.size = (uint32_t)len;
        m->h.type = CMD_ATTACH;
        m->seq = 1;
        m->rate_hz = hz;
        m->flags = flags;
        m->pid = attach_pid;
    }
    if (!ipc_conn_send_blocking(&c, buf, 5000)) { fprintf(stderr, "prof-dump: send failed\n"); return 1; }
    free(buf);
    ProtoReply rep;
    if (!wait_reply(&c, 1, &rep)) { fprintf(stderr, "prof-dump: no reply to the start command\n"); return 1; }
    if (rep.status != BACKEND_OK) {
        fprintf(stderr, "prof-dump: the helper refused the start: status %d\n", rep.status);
        return 1;
    }

    /* Collect until the capture ends, or ask it to stop after the time is up. */
    uint64_t deadline = now_ms() + (uint64_t)(seconds * 1000), hard = deadline + 10000;
    bool stop_sent = false;
    while (!prof_report_stopped()) {
        uint64_t t = now_ms();
        if (t >= hard) { fprintf(stderr, "prof-dump: the helper did not stop the capture\n"); break; }
        if (!stop_sent && t >= deadline) {
            CmdSimple s;
            memset(&s, 0, sizeof s);
            s.h.size = sizeof s;
            s.h.type = CMD_STOP;
            s.seq = 2;
            if (!ipc_conn_send_blocking(&c, &s, 2000)) break;
            stop_sent = true;
        }
        uint64_t limit = stop_sent ? hard : deadline;
        int wait = (int)(limit > t ? limit - t : 1);
        IpcRecStatus st = ipc_conn_recv(&c, wait > 200 ? 200 : wait, &h);
        if (st == IPC_REC_AGAIN) continue;
        if (st != IPC_REC_OK) break;
        if (h->type < 0x100) prof_report_event(h);
    }
    ipc_conn_close(&c);
    prof_report_print(stdout, seconds);
    return prof_report_stopped() ? 0 : 1;
}
