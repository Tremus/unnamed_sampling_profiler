#ifndef IPC_PROTOCOL_H
#define IPC_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#include "capture/events.h"

/* The helper-GUI protocol. One connection (ipc/transport.h: a
 * Unix-domain stream socket on POSIX, a named pipe on Windows) carries
 * records in both directions, framed as in capture/events.h: an 8-byte
 * RecordHeader whose size covers the whole record, padded to 8, at most
 * RECORD_SIZE_MAX.
 *
 *   helper -> GUI   PROTO_HELLO first, then PROTO_REPLY and EVENT_* records
 *   GUI -> helper   CMD_HELLO first, then CMD_* records
 *
 * Connection. The endpoint, its permissions and the peer check are the
 * transport's (ipc/transport.h, "Endpoints", "Server rules", "Peer check"):
 * the helper accepts one GUI at a time, and only a peer that is the served
 * user. The user is the connection's (ipc_peer_is_user), never a field of a
 * record: ProtoHello carries no uid.
 *
 * Versions. PROTOCOL_VERSION 2 changed EventModule (a module id with a kind
 * in place of the 16-byte UUID) and ProtoHello (the uid became reserved), and
 * added LOST_STACK to EventLost's flags (capture/events.h). A version 1 stream cannot be read as version 2, nor the other way: each side
 * closes the connection on a hello of another version.
 *
 * Belongs. A process belongs to the user when (POSIX) its real, effective and
 * saved uids all equal the user's uid and it is not set-id tainted (it has not
 * exec'd a set-uid or set-gid image or changed its ids), or (Windows) its
 * token's user SID is the user's and its integrity level is not above the
 * connected GUI's (an elevated process of the same account does not belong).
 * Attach is refused
 * with BACKEND_ERR_PERMISSION unless the process belongs to the user. Launch
 * runs the target as the user; if it, or any followed child, later stops
 * belonging (an exec of a set-id image), the backend forwards nothing more of
 * that process and sends MESSAGE_SETID_EXCLUDED, and if it is the target the
 * capture stops with STOP_SETID (capture/backend.h). Windows has neither exec
 * nor set-id images; there only a followed child that does not belong (an
 * elevated child of the same account) is excluded, checked when it is
 * created, with the same MESSAGE_SETID_EXCLUDED.
 *
 * Trust. Every byte from the GUI is untrusted. The helper closes the
 * connection, which stops any capture, on: a size below 8, not a multiple of
 * 8, above RECORD_SIZE_MAX, or not matching the type's own length fields; a
 * nonzero reserved field (in the header or the record body; both of
 * CMD_HELLO's reserved words); an unknown or helper-to-GUI type; a first record
 * that is not CMD_HELLO with PROTOCOL_VERSION. A well-framed command with bad
 * values (rate out of range, a flag bit outside CAPTURE_FLAGS_ALL, string
 * without its NUL, attach to a process that does not belong to the user) gets
 * PROTO_REPLY with BACKEND_ERR_INVALID or _PERMISSION and the connection stays
 * open.
 *
 * Ordering. Commands are handled one at a time in order. Each gets exactly one
 * PROTO_REPLY, sent when the backend call returns; the events the command
 * caused (EVENT_CAPTURE_STARTED, _STATE, _STOPPED) follow it in the stream.
 *
 * Back-pressure. The helper never blocks the capture on the GUI. When its
 * outgoing queue is full it drops EVENT_SAMPLE, EVENT_CONTEXT_SWITCH and
 * EVENT_WAKEUP, counts them, and sends one EVENT_LOST (LOST_IN_HELPER |
 * LOST_COUNT_KNOWN) when space returns. Every other record is never dropped.
 *
 * Disconnect. The helper stops the capture and restores the trace state. A
 * target the helper launched is sent SIGTERM (TerminateProcess on Windows); an
 * attached one is left alone. */

#define PROTOCOL_MAGIC     0x464f5250u /* "PROF" in a little-endian dump */
#define PROTOCOL_VERSION   2u          /* 2: EventModule id with a kind, ProtoHello uid reserved */

#define LAUNCH_ARGS_MAX    4096u /* argv entries, argv[0] included */
#define LAUNCH_ENV_MAX     4096u /* environment entries */

typedef enum {
    /* helper -> GUI, besides EVENT_* */
    PROTO_HELLO    = 0x0100,
    PROTO_REPLY    = 0x0101,
    /* GUI -> helper */
    CMD_HELLO      = 0x0200,
    CMD_LAUNCH     = 0x0201,
    CMD_ATTACH     = 0x0202,
    CMD_PAUSE      = 0x0203,
    CMD_RESUME     = 0x0204,
    CMD_SET_RATE   = 0x0205,
    CMD_STOP       = 0x0206
} ProtocolType;

/* PROTO_HELLO and CMD_HELLO. The layout is version 1's; reserved[0] was the
 * served uid there. */
typedef struct {
    RecordHeader h;
    uint32_t magic;       /* PROTOCOL_MAGIC */
    uint32_t version;     /* PROTOCOL_VERSION */
    uint32_t reserved[2]; /* zero both ways; nonzero in CMD_HELLO closes the connection */
} ProtoHello;

typedef struct {
    RecordHeader h;
    uint32_t seq;      /* the command's seq */
    int32_t  status;   /* BackendStatus (capture/backend.h) */
    uint32_t pid;      /* CMD_LAUNCH, CMD_ATTACH: the target; else 0 */
    uint32_t reserved;
} ProtoReply;

/* Every command starts with seq, chosen by the GUI and echoed in the reply. */

/* Launch a target as the invoking user. strings[] holds, each NUL-terminated
 * and in this order: the executable path, the working directory, argv[0..argc),
 * then envp[0..envc) as "NAME=value". The helper checks that strings_len bytes
 * hold exactly 2 + argc + envc NULs, the last byte is one, path and cwd are
 * non-empty and at most PATH_LEN_MAX, and every env entry has a '='. The user
 * the target runs as comes from the connection, never from here. */
typedef struct {
    RecordHeader h;
    uint32_t seq;
    uint32_t rate_hz;     /* RATE_HZ_MIN..RATE_HZ_MAX */
    uint32_t flags;       /* CaptureFlags; other bits: BACKEND_ERR_INVALID */
    uint32_t argc;        /* 1..LAUNCH_ARGS_MAX */
    uint32_t envc;        /* 0..LAUNCH_ENV_MAX */
    uint32_t strings_len; /* h.size == RECORD_PAD(sizeof(CmdLaunch) + strings_len) */
    char     strings[];
} CmdLaunch;

/* Attach to a running process. Refused with BACKEND_ERR_PERMISSION unless the
 * process belongs to the connected user (see "Belongs" above). */
typedef struct {
    RecordHeader h;
    uint32_t seq;
    uint32_t rate_hz;
    uint32_t flags;       /* CaptureFlags; other bits: BACKEND_ERR_INVALID */
    uint32_t pid;
} CmdAttach;

typedef struct {
    RecordHeader h;
    uint32_t seq;
    uint32_t rate_hz;
} CmdSetRate;

/* CMD_PAUSE, CMD_RESUME, CMD_STOP. reserved must be 0. Clearing the session is the GUI's own
 * business and has no command. */
typedef struct {
    RecordHeader h;
    uint32_t seq;
    uint32_t reserved;
} CmdSimple;

#define PROTOCOL_STATIC_ASSERT(name, cond) typedef char protocol_assert_##name[(cond) ? 1 : -1]

PROTOCOL_STATIC_ASSERT(hello,    sizeof(ProtoHello) == 24 && offsetof(ProtoHello, reserved) == 16);
PROTOCOL_STATIC_ASSERT(reply,    sizeof(ProtoReply) == 24);
PROTOCOL_STATIC_ASSERT(launch,   offsetof(CmdLaunch, strings) == 32);
PROTOCOL_STATIC_ASSERT(attach,   sizeof(CmdAttach) == 24);
PROTOCOL_STATIC_ASSERT(set_rate, sizeof(CmdSetRate) == 16);
PROTOCOL_STATIC_ASSERT(simple,   sizeof(CmdSimple) == 16);

#endif
