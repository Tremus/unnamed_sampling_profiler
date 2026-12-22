/* prof-dump: a command-line client of the capture helper.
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
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "prof_report.h"
#include "base/os_file.h"
#include "base/os_path.h"
#include "base/os_proc.h"
#include "base/os_time.h"
#include "base/os_user.h"
#include "capture/backend.h"
#include "capture/events.h"
#include "ipc/protocol.h"
#include "ipc/transport.h"

/* ------------------------------------------------------------------ main */

#ifdef _WIN32
#define PATH_LIST_SEP ';'
#else
#define PATH_LIST_SEP ':'
#endif
#define PATH_BUF 4096u

#ifndef _WIN32
extern char **environ;
#endif

static uint64_t now_ms(void) { return os_mono_ms(); }

static char *copy_str(char *dst, const char *src)
{
    size_t n = strlen(src);
    memcpy(dst, src, n + 1);
    return dst + n;
}

/* The default endpoint of the current user, for the usage text and the connect. */
static bool default_endpoint(char *buf, size_t cap)
{
    OsUser me;
    if (os_user_current(&me) != OS_OK) return false;
    bool ok = ipc_default_endpoint(&me, buf, cap);
    os_user_release(&me);
    return ok;
}

static void usage(void)
{
    char def[IPC_ENDPOINT_MAX];
    if (!default_endpoint(def, sizeof def)) snprintf(def, sizeof def, "(unknown)");
    fprintf(stderr,
            "usage: prof-dump [-S socket] [-s seconds] [-r hz] [-W] [-C] -- <program> [args...]\n"
            "       prof-dump [-S socket] [-s seconds] [-r hz] [-W] [-C] -p <pid>\n"
            "  -S socket   the helper's socket or pipe (default %s)\n"
            "  -s seconds  capture length, default 5\n"
            "  -r hz       sample rate, default %u\n"
            "  -W          no wait stacks      -C  do not follow child processes\n",
            def, RATE_HZ_DEFAULT);
    exit(2);
}

/* dir/name if that is an executable (Windows: also with ".exe"); out is then the path. */
static bool exe_candidate(char *out, size_t cap, const char *dir, const char *name)
{
    if (!os_path_join(out, cap, dir, name)) return false;
    if (os_file_is_executable(out)) return true;
#ifdef _WIN32
    size_t n = strlen(out);
    if (n + 5 <= cap) {
        memcpy(out + n, ".exe", 5);
        if (os_file_is_executable(out)) return true;
    }
#endif
    return false;
}

/* name as an absolute path of an executable: as given (against cwd) if it has a
 * directory part, else searched along PATH. */
static bool resolve_exe(const char *name, const char *cwd, char *out, size_t cap)
{
    bool has_dir = false;
    for (const char *c = name; *c; c++)
        if (os_path_is_sep(*c)) has_dir = true;
    if (has_dir) {
        if (os_path_is_absolute(name)) return snprintf(out, cap, "%s", name) < (int)cap;
        return os_path_join(out, cap, cwd, name);
    }
    char path[PATH_BUF];
    if (os_getenv("PATH", path, sizeof path) != OS_OK) snprintf(path, sizeof path, "%s", PATH_LIST_SEP == ';' ? "" : "/usr/bin:/bin");
    const char *p = path;
    for (;;) {
        const char *e = strchr(p, PATH_LIST_SEP);
        size_t dl = e ? (size_t)(e - p) : strlen(p);
        char dir[PATH_BUF], full[PATH_BUF];
        if (dl >= sizeof dir) dl = sizeof dir - 1;
        memcpy(dir, p, dl);
        dir[dl] = 0;
        const char *use = dir;
        if (dl == 0) use = cwd;
        else if (!os_path_is_absolute(dir) && os_path_join(full, sizeof full, cwd, dir)) use = full;
        if (exe_candidate(out, cap, use, name)) return true;
        if (!e) break;
        p = e + 1;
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
    char sockbuf[IPC_ENDPOINT_MAX];
    const char *sock = NULL;
    int optind = 1; /* options end at "--" (then the program) or at -p's pid */
    bool launching = false;
    while (optind < argc && argv[optind][0] == '-') {
        const char *a = argv[optind++];
        if (strcmp(a, "--") == 0) {
            launching = optind < argc;
            break;
        }
        for (const char *o = a + 1; *o; o++) { /* grouped flags: -WC; a value takes the rest or the next argument */
            const char *val = NULL;
            if (*o == 'W') { flags &= ~CAPTURE_WAIT_STACKS; continue; }
            if (*o == 'C') { flags &= ~CAPTURE_FOLLOW_CHILDREN; continue; }
            if (!strchr("Ssrp", *o)) {
                fprintf(stderr, "prof-dump: unknown option -%c\n", *o);
                usage();
            }
            val = o[1] ? o + 1 : (optind < argc ? argv[optind++] : NULL);
            if (!val) {
                fprintf(stderr, "prof-dump: option -%c needs a value\n", *o);
                usage();
            }
            switch (*o) {
            case 'S': sock = val; break;
            case 's': {
                char *end;
                seconds = strtod(val, &end);
                if (end == val || *end || !isfinite(seconds) || seconds > 86400) usage();
                break;
            }
            case 'r': hz = (uint32_t)strtoul(val, NULL, 10); break;
            default: attach_pid = (uint32_t)strtoul(val, NULL, 10); break;
            }
            break; /* the value used the rest of this argument */
        }
    }
    if (launching == (attach_pid != 0) || seconds <= 0) usage();
    uint32_t cflags = 0;
    if (!sock) {
        if (!default_endpoint(sockbuf, sizeof sockbuf)) { fprintf(stderr, "prof-dump: cannot name the default endpoint\n"); return 1; }
        sock = sockbuf;
        cflags = IPC_CONNECT_PRIVILEGED_SERVER; /* the default endpoint only (transport.h) */
    }

    IpcHandle ch = NULL;
    IpcError ce = ipc_connect(sock, cflags, &ch);
    if (ce != IPC_OK) { fprintf(stderr, "prof-dump: cannot connect to %s: %s\n", sock, ipc_error_string(ce)); return 1; }
    IpcConn c;
    if (!ipc_conn_init(&c, ch, 1u << 20)) return 1;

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
        char cwd[PATH_BUF];
        if (os_cwd(cwd, sizeof cwd) != OS_OK) { fprintf(stderr, "prof-dump: cannot read the working directory\n"); return 1; }
        /* The helper wants an absolute path (protocol.h): resolve here, as
         * the user, against our own PATH. */
        char exe[PATH_BUF];
        if (!resolve_exe(argv[optind], cwd, exe, sizeof exe)) {
            fprintf(stderr, "prof-dump: cannot find %s\n", argv[optind]);
            return 1;
        }
        char **envp = environ;
        size_t envc = 0, slen = strlen(exe) + 1 + strlen(cwd) + 1;
        for (int i = 0; i < nargs; i++) slen += strlen(argv[optind + i]) + 1;
        for (char **e = envp; *e; e++) { slen += strlen(*e) + 1; envc++; }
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
        p = copy_str(p, exe) + 1;
        p = copy_str(p, cwd) + 1;
        for (int i = 0; i < nargs; i++) p = copy_str(p, argv[optind + i]) + 1;
        for (char **e = envp; *e; e++) p = copy_str(p, *e) + 1;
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
