#ifndef CAPTURE_EVENTS_H
#define CAPTURE_EVENTS_H

#include <stddef.h>
#include <stdint.h>

#include "base/module_id.h"

/* The platform-neutral event stream. Every capture backend
 * produces these records and nothing else; the helper forwards them to the GUI
 * byte for byte over the connection (src/ipc/protocol.h).
 *
 * Framing. A stream is a sequence of records. Each record starts with a
 * RecordHeader whose size is the whole record in bytes, header included,
 * rounded up to a multiple of 8. Padding bytes are zero. Every struct below has
 * explicit padding only, so its layout is the same on every compiler; integers
 * are in the machine's byte order (helper and GUI share one machine).
 *
 * Variable parts (stack frames, strings) follow the fixed struct as a flexible
 * array member. Strings carry their length and are not NUL-terminated on the
 * wire; a reader must use the length.
 *
 * Times. Every event carries time_ns: nanoseconds on the machine's monotonic
 * clock (the same clock for every event of a capture, never adjusted).
 * EVENT_CAPTURE_STARTED gives the wall-clock time that matches one value.
 *
 * Order. time_ns never decreases along the stream, across all CPUs, threads
 * and processes. A backend whose source is ordered but which builds one record
 * from several source events (a sample's stack) holds later records back until
 * the earlier one is complete. Records the helper or backend make up
 * themselves take the time of the last event already in the stream, or a
 * later one: EVENT_LOST from the helper gets the time of the last event it
 * forwarded; EVENT_CAPTURE_STATE and _STOPPED the time of the call, never
 * less than the last event; the target's EVENT_PROCESS_EXEC and the threads
 * and modules that exist at attach carry the capture start time and follow
 * EVENT_CAPTURE_STARTED directly.
 *
 * Ids. Threads are 64-bit system-wide thread ids, processes 32-bit pids.
 * 0 means "unknown" for both. */

#define RECORD_ALIGN      8u
#define RECORD_SIZE_MAX   (256u * 1024u) /* either direction; larger is malformed */
#define RECORD_PAD(n)     (((n) + (RECORD_ALIGN - 1u)) & ~(size_t)(RECORD_ALIGN - 1u))

#define STACK_FRAMES_MAX  256u   /* frames in one sample, link register not counted */
#define PATH_LEN_MAX      4096u  /* bytes in a path, no NUL */
#define THREAD_NAME_MAX   64u    /* bytes in a thread name, no NUL */
#define MESSAGE_LEN_MAX   1024u  /* bytes in a message text, no NUL */

typedef struct {
    uint32_t size;     /* whole record in bytes, header included, multiple of 8 */
    uint16_t type;     /* EventType, or a protocol type (src/ipc/protocol.h) */
    uint16_t reserved; /* zero */
} RecordHeader;

/* Record types. 0x0001-0x00ff are events (this file), 0x0100-0x01ff other
 * helper-to-GUI records and 0x0200-0x02ff GUI-to-helper commands
 * (src/ipc/protocol.h). Values are part of the protocol; never renumber. */
typedef enum {
    /* capture events */
    EVENT_SAMPLE           = 0x0001,
    EVENT_CONTEXT_SWITCH   = 0x0002,
    EVENT_WAKEUP           = 0x0003,
    EVENT_PROCESS_CREATED  = 0x0004,
    EVENT_PROCESS_EXEC     = 0x0005,
    EVENT_PROCESS_EXITED   = 0x0006,
    EVENT_THREAD_CREATED   = 0x0007,
    EVENT_THREAD_NAMED     = 0x0008,
    EVENT_THREAD_EXITED    = 0x0009,
    EVENT_MODULE_LOADED    = 0x000a,
    EVENT_MODULE_UNLOADED  = 0x000b,
    EVENT_LOST             = 0x000c,
    /* capture control, also produced by the backend */
    EVENT_CAPTURE_STARTED  = 0x0040,
    EVENT_CAPTURE_STATE    = 0x0041,
    EVENT_CAPTURE_STOPPED  = 0x0042,
    EVENT_MESSAGE          = 0x0043
} EventType;

/* ------------------------------------------------------------- sample */

typedef enum {
    SAMPLE_ON_CPU = 1, /* timer sample of a running thread */
    SAMPLE_WAIT   = 2  /* taken as the thread came back on CPU after a wait:
                          time_ns is that moment, the wait began at
                          time_ns - wait_ns */
} SampleKind;

/* SampleFlags */
#define SAMPLE_TRUNCATED    0x0001u /* the stack was deeper than the frames given */
#define SAMPLE_WAIT_UNKNOWN 0x0002u /* SAMPLE_WAIT whose duration is meaningless
                                       (a new thread's first wait: its duration is about the uptime);
                                       wait_ns is 0 */

/* frames[0] is the sampled PC (the leaf), then return addresses outward.
 * Addresses are plain user addresses: the backend strips pointer-auth bits and
 * drops the null that ends a frame-pointer walk. lr is the link register at the
 * sample (0 when the platform does not supply it); it is never in frames[],
 * because it is a real caller only when the leaf has not set up its frame yet
 * The unwinder decides whether to splice it in. */
typedef struct {
    RecordHeader h;
    uint64_t time_ns;
    uint64_t tid;
    uint64_t wait_ns;     /* SAMPLE_WAIT: how long the wait lasted; else 0 */
    uint64_t lr;
    uint32_t pid;
    uint32_t cpu;
    uint16_t kind;        /* SampleKind */
    uint16_t flags;       /* SampleFlags */
    uint32_t frame_count; /* 0..STACK_FRAMES_MAX */
    uint64_t frames[];
} EventSample;

/* ----------------------------------------------------- context switch */

typedef enum {
    SWITCH_UNKNOWN   = 0,
    SWITCH_PREEMPTED = 1, /* still runnable: quantum expired or a higher priority thread */
    SWITCH_VOLUNTARY = 2  /* blocked, waited or yielded */
} SwitchReason;

/* Forwarded when either thread belongs to the target. */
typedef struct {
    RecordHeader h;
    uint64_t time_ns;
    uint64_t out_tid;   /* thread leaving the CPU; 0 for idle */
    uint64_t in_tid;    /* thread coming on; 0 for idle */
    uint32_t cpu;
    uint16_t reason;    /* SwitchReason, about out_tid */
    uint16_t reserved;
} EventContextSwitch;

/* ------------------------------------------------------------ wake-up */

/* WakeupFlags */
#define WAKEUP_IN_INTERRUPT 0x0001u /* made by an interrupt handler: waker_tid is
                                       only the thread that was interrupted and
                                       must not be blamed */

/* Forwarded when the woken thread belongs to the target. The waker may be in
 * any process: its tid and pid are sent whenever the backend knows
 * them, 0 only when unknown. A waker outside the target gets no lifecycle or
 * name events; the GUI shows its pid and tid and looks up the process name
 * itself. */
typedef struct {
    RecordHeader h;
    uint64_t time_ns;
    uint64_t woken_tid;
    uint64_t waker_tid;
    uint32_t woken_pid;
    uint32_t waker_pid; /* any process; 0 when unknown */
    uint32_t cpu;
    uint16_t flags;     /* WakeupFlags */
    uint16_t reserved;
} EventWakeup;

/* ---------------------------------------------- process and thread lifecycle */

typedef struct {
    RecordHeader h;
    uint64_t time_ns;
    uint32_t pid;
    uint32_t parent_pid;
} EventProcessCreated;

/* The process replaced its image; the path is also the process's name (there
 * is no separate process-named event). For execve and POSIX_SPAWN_SETEXEC the
 * kernel ends every thread and gives the caller a new tid: before this event
 * the backend sends EVENT_THREAD_EXITED for every thread of the process it
 * knows, the calling thread included, and right after it EVENT_THREAD_CREATED
 * for the new tid. A plain posix_spawn (a new process) sends only this event;
 * the spawned thread keeps its tid. Either way the exec clears the process's
 * module map: the GUI ends every module of the pid at time_ns, and no
 * EVENT_MODULE_UNLOADED is sent for them. A forked child's inherited images
 * are sent by the backend as EVENT_MODULE_LOADED right after
 * EVENT_PROCESS_CREATED. Also sent once for the target at capture start,
 * launched or attached, with its executable path. */
typedef struct {
    RecordHeader h;
    uint64_t time_ns;
    uint32_t pid;
    uint32_t path_len;  /* 0..PATH_LEN_MAX */
    char     path[];
} EventProcessExec;

/* ExitFlags */
#define EXIT_STATUS_KNOWN 0x0001u
#define EXIT_SIGNALED     0x0002u /* status is the signal number */

typedef struct {
    RecordHeader h;
    uint64_t time_ns;
    uint32_t pid;
    int32_t  status;    /* exit code, or signal number with EXIT_SIGNALED */
    uint32_t flags;     /* ExitFlags */
    uint32_t reserved;
} EventProcessExited;

/* Threads that already exist at attach are sent with the capture start time. */
typedef struct {
    RecordHeader h;
    uint64_t time_ns;
    uint64_t tid;
    uint32_t pid;
    uint32_t reserved;
} EventThreadCreated;

typedef EventThreadCreated EventThreadExited;

/* A thread got or changed its name. */
typedef struct {
    RecordHeader h;
    uint64_t time_ns;
    uint64_t tid;
    uint32_t pid;
    uint32_t name_len;  /* 0..THREAD_NAME_MAX */
    char     name[];
} EventThreadNamed;

/* ------------------------------------------------------------- modules */

/* ModuleFlags. 0x0001 was MODULE_UUID_KNOWN in protocol version 1; it is
 * never set now (an id is known when id_kind is not MODULE_ID_NONE) and a
 * reader ignores it. */
#define MODULE_AT_START   0x0002u /* already mapped when the capture began;
                                     time_ns is the capture start */
#define MODULE_SHARED_CACHE 0x0004u /* this event is the whole dyld shared-cache
                                       region, sent once per process; id is
                                       the cache's UUID (MODULE_ID_MACHO_UUID),
                                       base its first mapping */

/* Used for EVENT_MODULE_LOADED and EVENT_MODULE_UNLOADED. The time matters:
 * module maps are time-aware, because an address range can be reused by a
 * later module. path may be empty when only the id is known; an
 * unload may also leave out the id and path and give only base.
 *
 * Identity. id, id_len and id_kind follow base/module_id.h: the macOS backend
 * sends MODULE_ID_MACHO_UUID (LC_UUID), the Windows backend MODULE_ID_PE
 * (TimeDateStamp and SizeOfImage from the image event). The GUI treats an
 * unknown kind or a length that does not fit the kind as no id.
 *
 * Order. The loads of one process are sent in dyld's state.loaded order, with
 * dyld's own image(s) outside it; the main executable is not guaranteed first
 * (inserted libraries come before it). A MODULE_SHARED_CACHE region is sent at the position of its first
 * image. At-attach modules share one time but are still sent in load order. */
typedef struct {
    RecordHeader h;
    uint64_t time_ns;
    uint64_t base;      /* load address of the image header */
    uint64_t size;      /* bytes mapped from base; 0 when unknown */
    uint8_t  id[MODULE_ID_MAX]; /* id_len bytes used, the rest zero */
    uint32_t id_kind;   /* MODULE_ID_* (base/module_id.h); MODULE_ID_NONE when unknown */
    uint32_t id_len;    /* 0..MODULE_ID_MAX; 0 with MODULE_ID_NONE */
    uint32_t pid;
    uint32_t flags;     /* ModuleFlags */
    uint32_t path_len;  /* 0..PATH_LEN_MAX */
    char     path[];
} EventModule;

/* --------------------------------------------------------- lost events */

/* LostFlags */
#define LOST_COUNT_KNOWN 0x0001u
#define LOST_IN_KERNEL   0x0002u /* the kernel's trace buffer overflowed */
#define LOST_IN_HELPER   0x0004u /* the GUI read too slowly and the helper dropped */
#define LOST_STACK       0x0008u /* samples dropped because their stack never
                                    arrived whole (the Windows user-stack hold,
                                    the ETW decoder); count is samples, cpu is
                                    UINT32_MAX. Only samples are missing: the
                                    stream around it is complete, so this is
                                    not a gap in the thread states */

typedef struct {
    RecordHeader h;
    uint64_t time_ns;   /* when the loss was noticed; events before it may be missing */
    uint64_t count;     /* events lost, when LOST_COUNT_KNOWN */
    uint32_t cpu;       /* UINT32_MAX when not per CPU */
    uint32_t flags;     /* LostFlags: LOST_COUNT_KNOWN plus one of LOST_IN_* or LOST_STACK */
} EventLost;

/* ------------------------------------------------------ capture control */

/* CaptureFlags: what the GUI asks for (CaptureConfig in backend.h, CmdLaunch
 * and CmdAttach in ipc/protocol.h). Any other bit is refused with
 * BACKEND_ERR_INVALID. */
#define CAPTURE_WAIT_STACKS     0x0001u /* take wait stacks */
#define CAPTURE_FOLLOW_CHILDREN 0x0002u /* follow processes the target spawns */
#define CAPTURE_FLAGS_ALL       (CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN)

/* How the capture began; set by the backend, never by the GUI. */
typedef enum {
    CAPTURE_LAUNCHED = 1,
    CAPTURE_ATTACHED = 2
} CaptureMode;

/* First event of every capture. time_ns and wall_ns are the same instant. */
typedef struct {
    RecordHeader h;
    uint64_t time_ns;
    uint64_t wall_ns;   /* nanoseconds since 1970-01-01 UTC */
    uint32_t pid;       /* the target */
    uint32_t rate_hz;   /* on-CPU sample rate actually in effect */
    uint32_t mode;      /* CaptureMode */
    uint32_t flags;     /* CaptureFlags in effect */
} EventCaptureStarted;

typedef enum {
    CAPTURE_RUNNING = 1,
    CAPTURE_PAUSED  = 2
} CaptureState;

/* Sent after every pause, resume or rate change. While paused no samples,
 * switches or wake-ups arrive; lifecycle and module events still do, so the
 * thread and module tables stay right. */
typedef struct {
    RecordHeader h;
    uint64_t time_ns;
    uint32_t state;     /* CaptureState */
    uint32_t rate_hz;
} EventCaptureState;

typedef enum {
    STOP_REQUESTED     = 1, /* stop command, or the GUI went away */
    STOP_TARGET_EXITED = 2, /* the target and all followed children exited */
    STOP_TAKEN         = 3, /* another tool took the system trace session */
    STOP_NO_SPACE      = 4, /* address space ran out */
    STOP_ERROR         = 5, /* see the EVENT_MESSAGE sent before */
    STOP_SETID         = 6  /* the target became set-id (MESSAGE_SETID_EXCLUDED) */
} StopReason;

/* Last event of every capture. */
typedef struct {
    RecordHeader h;
    uint64_t time_ns;
    uint32_t reason;    /* StopReason */
    uint32_t reserved;
} EventCaptureStopped;

typedef enum {
    SEVERITY_INFO    = 1,
    SEVERITY_WARNING = 2,
    SEVERITY_ERROR   = 3
} Severity;

/* Codes the GUI may act on. The text is for people and may change. */
typedef enum {
    MESSAGE_GENERIC        = 0,
    MESSAGE_SESSION_IN_USE = 1, /* another tool held the trace session when starting */
    MESSAGE_SESSION_TAKEN  = 2, /* another tool took the session during the capture */
    MESSAGE_NO_INSPECTION  = 3, /* the target refuses inspection: no thread or module list
                                   at start, both come only from the stream */
    MESSAGE_RESTORE_FAILED = 4, /* the previous trace settings could not be restored */
    MESSAGE_SETID_EXCLUDED = 5  /* a process became set-id (its real, effective and saved
                                   uid are not all the user's, or it is set-id tainted);
                                   nothing more of it is forwarded */
} MessageCode;

typedef struct {
    RecordHeader h;
    uint64_t time_ns;
    uint16_t severity;  /* Severity */
    uint16_t code;      /* MessageCode */
    uint32_t text_len;  /* 0..MESSAGE_LEN_MAX, UTF-8 */
    uint32_t pid;       /* the process the message is about, 0 when none
                           (MESSAGE_SETID_EXCLUDED always names it) */
    uint32_t reserved;
    char     text[];
} EventMessage;

/* ------------------------------------------------------- layout checks */

#define EVENTS_STATIC_ASSERT(name, cond) typedef char events_assert_##name[(cond) ? 1 : -1]

EVENTS_STATIC_ASSERT(header,          sizeof(RecordHeader) == 8);
EVENTS_STATIC_ASSERT(sample,          sizeof(EventSample) == 56);
EVENTS_STATIC_ASSERT(sample_frames,   offsetof(EventSample, frames) == 56);
EVENTS_STATIC_ASSERT(context_switch,  sizeof(EventContextSwitch) == 40);
EVENTS_STATIC_ASSERT(wakeup,          sizeof(EventWakeup) == 48);
EVENTS_STATIC_ASSERT(process_created, sizeof(EventProcessCreated) == 24);
EVENTS_STATIC_ASSERT(process_exec,    offsetof(EventProcessExec, path) == 24);
EVENTS_STATIC_ASSERT(process_exited,  sizeof(EventProcessExited) == 32);
EVENTS_STATIC_ASSERT(thread_created,  sizeof(EventThreadCreated) == 32);
EVENTS_STATIC_ASSERT(thread_named,    offsetof(EventThreadNamed, name) == 32);
EVENTS_STATIC_ASSERT(module_id,       offsetof(EventModule, id) == 32 && offsetof(EventModule, id_kind) == 52);
EVENTS_STATIC_ASSERT(module,          offsetof(EventModule, path) == 72 && sizeof(EventModule) == 72);
EVENTS_STATIC_ASSERT(lost,            sizeof(EventLost) == 32);
EVENTS_STATIC_ASSERT(capture_started, sizeof(EventCaptureStarted) == 40);
EVENTS_STATIC_ASSERT(capture_state,   sizeof(EventCaptureState) == 24);
EVENTS_STATIC_ASSERT(capture_stopped, sizeof(EventCaptureStopped) == 24);
EVENTS_STATIC_ASSERT(message,         offsetof(EventMessage, text) == 32);

#endif
