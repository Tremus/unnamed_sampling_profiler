#ifndef CAPTURE_MACOS_DECODE_H
#define CAPTURE_MACOS_DECODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "capture/events.h"
#include "capture/macos/decode_dyld.h"
#include "capture/macos/kd_sys.h"
#include "capture/macos/kd_types.h"

/* kd_buf batches to plan 4.6 events. No syscalls: it runs on a recorded trace
 * as well as on the live stream. T1e decodes samples, context switches,
 * wake-ups and lost-event records; T1f adds the target filter and lifecycle,
 * T1h the module events.
 *
 * What T1e emits (plan 5.2 "Decoding"):
 * - EVENT_SAMPLE from a kperf stack: PERF_GENERIC start (arg2 = action id)
 *   then CS_UHDR and CS_UDATA on the same thread. The action tells on-CPU from
 *   wait samples. A wait sample takes its duration and time from the thread's
 *   PERF_LZ_WAITSAMPLE just before it; a new thread's first wait (or one that
 *   would have begun before the thread existed) gets SAMPLE_WAIT_UNKNOWN.
 * - EVENT_CONTEXT_SWITCH when either thread is a target thread, EVENT_WAKEUP
 *   when the woken thread is, with WAKEUP_IN_INTERRUPT from the per-CPU
 *   interrupt bracket (R2).
 * - EVENT_LOST (LOST_IN_KERNEL) for every lost-events record; it drops every
 *   unfinished stack and clears the interrupt brackets.
 * - A target thread is, until T1f, one whose pid (from NEWTHREAD, EXEC or a
 *   kperf stack, which kperf filters to the target's pid) is the config's pid.
 *
 * Order: records keep KERN_KDREADTR order. A sample is placed where its first
 * event was (its wait record, or its PERF_GENERIC start), and every later
 * record is held until it completes or is dropped. A stack still unfinished
 * DECODE_HOLD_NS of trace time after it began is dropped, so is the oldest one
 * when the hold buffer is full. A time below the last emitted one is raised.
 *
 * Contract with the backend (macos_backend.c):
 * - decode_batch gets every kd_buf the kernel hands over, in KERN_KDREADTR
 *   order, unfiltered.
 * - Output goes to sink->emit, one whole record at a time, header size set and
 *   padded, in nondecreasing time_ns, times in ns (kd_ticks_to_ns with the
 *   config's timebase). The record is copied during the call.
 * - decode_insert places a record the backend made up (EVENT_CAPTURE_STARTED,
 *   _STATE, EVENT_MESSAGE, _STOPPED) into that order: it is emitted after
 *   every decoded record with time_ns <= its own and before any later one. The
 *   backend calls it only after it has fed every kd_buf read up to that time,
 *   so a decoder that holds records back (an unfinished stack, plan 4.6
 *   "Order") emits them first. A time below the last emitted one is raised.
 * - decode_flush ends the stream: every held record is emitted (unfinished
 *   stacks are dropped). Called once, before the final EVENT_CAPTURE_STOPPED
 *   is inserted.
 * - Pause is the backend's business: it drops EVENT_SAMPLE, _CONTEXT_SWITCH
 *   and _WAKEUP that come after an inserted paused EVENT_CAPTURE_STATE.
 * - The decoder keeps its tables in arenas (src/base/arena.h). */

typedef struct {
    void (*emit)(void *ctx, const RecordHeader *rec);
    void *ctx;
} DecodeSink;

typedef struct {
    uint32_t tb_numer, tb_denom; /* ns = ticks * numer / denom */
    uint32_t pid;                /* the target */
    uint32_t flags;              /* CaptureFlags in effect */
    uint32_t action_timer;       /* KD_ACTION_TIMER */
    uint32_t action_wait;        /* KD_ACTION_WAIT */
    uint32_t hold_bytes;         /* records held back for unfinished stacks;
                                    0 = DECODE_HOLD_BYTES (tests use less) */
    uint8_t  cache_uuid[16];     /* the helper's own shared cache (T1h): its */
    uint64_t cache_size;         /* length, used when a process's cache has
                                    this UUID; 0 = unknown (decode_dyld.h) */
    /* T1f, see "Target filter and lifecycle" below. */
    uint32_t mode;               /* CaptureMode; 0 = not known (as attach) */
    uint32_t uid;                /* the user: an exec'd process must have
                                    real, effective and saved uid equal to it */
    bool     offline;            /* a recording: no live process, exec checks
                                    are skipped and exec paths are empty */
    /* reads a live process (KdSys proc_info); NULL = every check fails */
    int    (*proc_info)(void *ctx, int32_t pid, KdProcInfo *out);
    void    *proc_ctx;
} DecodeConfig;

#define DECODE_HOLD_BYTES (8u << 20)
#define DECODE_HOLD_NS    50000000ull /* 50 ms */

typedef struct Decoder Decoder;

/* NULL when out of memory. */
Decoder *decode_create(const DecodeConfig *cfg);
void     decode_batch(Decoder *d, const KdBuf *ev, size_t n, const DecodeSink *sink);
void     decode_insert(Decoder *d, const RecordHeader *rec, const DecodeSink *sink);
void     decode_flush(Decoder *d, const DecodeSink *sink);
void     decode_destroy(Decoder *d);

/* Counters for the selfcheck and tests. */
typedef struct {
    uint64_t kd_events;   /* kd_bufs seen */
    uint64_t lz_spurious; /* duplicate wait records dropped (R5) */
    uint64_t lost_records;/* KD_EV_LOST_EVENTS seen */
    uint64_t emitted;     /* records emitted */
    uint64_t samples_on_cpu, samples_wait;
    uint64_t waits_unknown;     /* wait samples sent with SAMPLE_WAIT_UNKNOWN */
    uint64_t switches, wakeups, wakeups_in_interrupt;
    uint64_t stacks_truncated;  /* sent with SAMPLE_TRUNCATED */
    uint64_t stacks_incomplete; /* a header without all its data */
    uint64_t stacks_errors;     /* CS_ERROR records */
    uint64_t stacks_empty;      /* no frames: no sample sent (as the spike) */
    uint64_t stacks_dropped;    /* unfinished at the hold limit, a full ring, a lost
                                   record or flush; also a wait sample given up
                                   before its stack began (rebuilt if it comes) */
    uint64_t inserts_dropped;   /* decode_insert records refused: malformed, or
                                   larger than the hold ring */
    /* T1f */
    uint64_t samples_filtered;  /* stacks of threads not traced: not sent */
    uint64_t processes_created, execs, process_exits;
    uint64_t threads_created, threads_exited, threads_named;
    uint64_t setid_excluded;    /* processes excluded at an exec */
    uint64_t exec_failed;       /* exec-copy threads that ended without an exec */
} DecodeStats;

void decode_stats(const Decoder *d, DecodeStats *out);

/* ------------------------------------------ target filter and lifecycle (T1f)
 *
 * Traced processes are the target and, with CAPTURE_FOLLOW_CHILDREN, its
 * descendants. A thread's pid comes only from DBG_TRACE records (NEWTHREAD,
 * EXEC; user space cannot log that class) and the seed; a kperf stack gives
 * a thread of unknown pid the target's pid only while mode is not
 * CAPTURE_LAUNCHED and no seed was given (forged records, plan 5.2).
 * Forwarded: samples of traced threads, switches where either side is one,
 * wake-ups of one; everything else is dropped. A CPU's idle thread (it logs
 * MACH_IDLE and has no user pid) is sent as tid 0, and so is a thread of an
 * excluded process.
 * Lifecycle (R1, docs/research/kdebug-lifecycle.md 6):
 * - EVENT_THREAD_CREATED at NEWTHREAD for a traced pid; an exec-copy thread
 *   (arg3 = 1) is held until its EXEC and dropped silently if it ends first.
 * - A child: NEWTHREAD arg3 = 0 logged by a traced thread for a pid that is
 *   not traced, has no live thread and an unseen unique id: EVENT_PROCESS_
 *   CREATED, then its EVENT_THREAD_CREATED.
 * - EXEC of a traced pid: the set-id check (below), then for execve and
 *   SETEXEC THREAD_EXITED for every thread of the pid, EVENT_PROCESS_EXEC with
 *   the path, THREAD_CREATED for the new thread; for a plain posix_spawn
 *   PROCESS_EXEC only. The old image's later records change nothing.
 * - EVENT_THREAD_EXITED at THREAD_TERMINATE (logged after the thread's last
 *   switch-out, so that switch is sent first).
 * - EVENT_THREAD_NAMED when a traced thread names itself.
 * - EVENT_PROCESS_EXITED at BSD_PROC_EXIT END, only when logged by a current
 *   thread of that pid whose pid came from DBG_TRACE records or the seed
 *   (the exec shadow process, and forged records, are ignored).
 * Set-id (plan 4.6): at every EXEC of a traced pid, unless offline, the
 * process is read with proc_info, but only once the new image runs: at the
 * first record logged by the EXEC's thread (EXEC is logged before the kernel
 * switches the pid to the new proc). Until then nothing of the process is
 * sent and a place for its PROCESS_EXEC is kept at the exec; if the image is
 * not seen running within DECODE_HOLD_NS, or by flush, it is excluded.
 * Unless the read succeeds and real, effective and saved uid all equal
 * cfg.uid (nonzero), it is not set-id tainted and its unique id is known and
 * matches the one in the stream, the process is excluded: nothing more of it
 * is sent but EVENT_MESSAGE MESSAGE_SETID_EXCLUDED with its pid. Fails
 * closed: no proc_info, an error, uid 0 or an unknown unique id all exclude.
 * A pid whose process exited, or that shows another unique id, starts a new,
 * untraced entry (pid reuse). */

/* A thread that existed before the capture (KERN_KDTHRMAP, or a task's
 * thread list; pid 0 for the kernel's). With a sink, sends
 * EVENT_THREAD_CREATED at time_ns when pid is traced and the thread was not
 * announced yet; NULL when the caller announces threads itself. */
void decode_seed_thread(Decoder *d, uint64_t tid, uint32_t pid, uint64_t time_ns, const DecodeSink *sink);
/* Every existing thread was seeded: kperf stacks no longer name a pid. */
void decode_seed_done(Decoder *d);
/* The user, when it is known only after decode_create (cfg.uid). */
void decode_set_uid(Decoder *d, uint32_t uid);
/* The target's unique id (KdProcInfo.uniqueid at start). Without it, and
 * without a NEWTHREAD of the target in the stream, an exec of the target
 * fails the set-id check. */
void decode_set_target_uniq(Decoder *d, uint64_t uniq);

/* 0 while the capture should go on; STOP_TARGET_EXITED when the target and
 * every followed child have exited, STOP_SETID when the target was excluded.
 * The backend checks it after each batch and ends the capture. */
uint32_t decode_ended(const Decoder *d);

/* Module event counters (T1h). */
void decode_dyld_stats(const Decoder *d, DyldStats *out);

#endif
