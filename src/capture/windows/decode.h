#ifndef CAPTURE_WINDOWS_DECODE_H
#define CAPTURE_WINDOWS_DECODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "capture/events.h"
#include "capture/windows/etw_sys.h"
#include "capture/windows/etw_types.h"

/* ETW records to stream events (events.h). No system calls: it runs
 * on a replayed recording (tests/capture/windows/etw_raw.h) as well as on the live stream. It
 * decodes order, samples, switches and wake-ups, lifecycle, images, the
 * attach seed and children. Names are etw_decode_* so the macOS decoder's
 * decode_* never clash with them in a test binary.
 *
 * Inputs (all on one thread; the decoder is not thread-safe):
 * - etw_decode_record: every record the consumer received, unfiltered, in
 *   delivery order. The backend's consumer thread copies records into a ring;
 *   poll drains the ring into the decoder.
 * - etw_decode_tick: after each drain, with a monotonic clock (os_mono_ns),
 *   for the quiet-stream backstop below.
 * - etw_decode_set_target: the target pid of a launch, once CreateProcess
 *   returned; at attach it is cfg.pid. In a launch it only names the pid:
 *   the target is traced from its Process/Start on, and records of that pid
 *   before it (a DCStart, a Thread/End, a Process/End) are a previous
 *   holder's (pid reuse after StartTrace) and are not forwarded. If the
 *   pending start was forced and that Process/Start was already decoded
 *   (untraced), set_target traces the process at once. A cfg.pid given at
 *   create (an attach, or a recording) is traced at once.
 * - etw_decode_insert: records the backend makes (EVENT_CAPTURE_STARTED,
 *   _STATE, _STOPPED, EVENT_MESSAGE, EVENT_LOST from the session counters,
 *   the target's EVENT_PROCESS_EXEC).
 * - etw_decode_flush: the end.
 *
 * Output goes to sink->emit, one whole record at a time, header size set and
 * padded, time_ns nondecreasing, ns from QPC (etw_qpc_to_ns with
 * cfg.qpc_freq). The record is copied during the call. The decoder keeps its
 * tables and its hold buffers in arenas (src/base/arena.h).
 *
 * ---- Order
 * No reorder stage: real-time delivery was in timestamp order in every W1
 * run. Step-back guard: a record whose ts is below the highest ts fed so far
 * is decoded with that highest ts as its time (pairing still uses its own ts)
 * and counted (stats.steps_back, max_step_back_ns; the backend logs them at
 * stop). Not silently: the first one in each tick (the first ever before any
 * tick) sends one EVENT_LOST {LOST_IN_HELPER, count unknown, cpu UINT32_MAX}
 * at its decode time (stats.step_losses), since a sample decoded before its
 * thread's Start is filtered and cannot be told from another process's.
 *
 * ---- Pending start (launch order and attach seed)
 * Until both (a) the target pid is known (cfg.pid, or etw_decode_set_target)
 * and (b) the start rundown is over (EventTrace RDComplete fed), the decoder
 * keeps every record it is fed, raw, and decodes nothing. Then it takes in
 * every kept DCStart record first (tables of every process, thread and
 * image: waker pids are known from the first record), sends the attach seed
 * (attach only, below), and decodes the kept records in order, DCStarts
 * skipped. (a) and (b) are also ended by ETW_DECODE_PENDING_NS of stream time
 * after the first record, a keep buffer of ETW_DECODE_PENDING_BYTES full, or
 * flush; each counts in stats.pending_forced. Only the first RDComplete
 * counts: every recording has a second one after the DCEnd rundown at stop.
 * A scan of build/etw_1k.raw: the rundown runs 2.7 to 127 ms after
 * StartTrace, one block per process (Process, its Threads, its Images),
 * interleaved with live events.
 * Live records win over the rundown: a DCStart of a process, thread or image
 * (pid, tid, or pid and base) that already had a live Start, End, Load or
 * UnLoad earlier among the kept records is left out (stats.dcstart_dup), and
 * the live record stands. A thread created during the rundown window gets
 * both (build/etw_sys10k.raw: tid 3476 of pid 12600, Thread/Start at 60.9 ms,
 * its DCStart at 75.3 ms).
 * Attach seed: for the target, EVENT_THREAD_CREATED (and EVENT_THREAD_NAMED
 * when the DCStart has a name) per thread and EVENT_MODULE_LOADED with
 * MODULE_AT_START per image, all at cfg.start_qpc, in rundown order. The
 * target's EVENT_PROCESS_EXEC is not the decoder's: the backend inserts it,
 * with the path from QueryFullProcessImageNameW, right after
 * EVENT_CAPTURE_STARTED, in both modes; the decoder sends no PROCESS_CREATED
 * or PROCESS_EXEC for the target pid. In a launch the target's own
 * Process/Start, Thread/Start and the exe and ntdll loads are live records
 * after the session start and are decoded in order.
 *
 * ---- Stack hold
 * A target thread's SampledProfile, and with CAPTURE_WAIT_STACKS the wait
 * sample of a CSwitch that brings a target thread in, wait for their
 * StackWalk (same EventTimeStamp and thread). A StackWalk with a user frame
 * (top bit clear) completes it; one with kernel frames only is the kernel
 * part and the user part follows. Not every kernel part gets a user part
 * When the user part of a two-part event arrives, the thread's
 * earlier held samples that have only their kernel part take its user frames
 * (the thread had not been in user mode since them: stats.stacks_shared).
 * When a one-part user stack (an event taken in user mode) completes an
 * event, those earlier kernel-only samples are given up at once (the thread
 * was in user mode meanwhile, their user part will not come:
 * stats.lost_stacks_skipped). Measured on the ETW recordings (build/etw_*.raw), kernel-only
 * events followed by two-part / one-part: etw_1k 103 / 76, etw_10k
 * 817 / 1480, etw_10k_nocs 4 / 684. A wait sample with no
 * switch-out of its thread seen yet (new, or older than the capture) is
 * SAMPLE_WAIT_UNKNOWN. Kernel frames are dropped, user frames
 * kept leaf first (at most STACK_FRAMES_MAX, then SAMPLE_TRUNCATED), lr 0.
 * While one waits, every record the decoder would emit after it waits too,
 * so output stays in time order (the CSwitch's own EVENT_CONTEXT_SWITCH is
 * not held back by its wait sample: it goes before it). A held sample is
 * given up:
 * - when a record with ts >= its ts + cfg.hold_ns (100 ms) is fed (stream time);
 * - at a tick when no record was fed for cfg.quiet_ns (1.2 s) of
 *   the tick clock (the quiet-stream backstop; every held sample goes);
 * - at its thread's Thread/End (no return to user mode follows);
 * - when the hold buffer (cfg.hold_bytes) is full: the oldest;
 * - at flush.
 * A given-up sample is not sent (it has no user frames to show; person's
 * decision). In its place goes one EVENT_LOST {LOST_STACK |
 * LOST_COUNT_KNOWN, count, cpu UINT32_MAX} at its time; given-up samples
 * released together with nothing sent between them share one record. While
 * paused none is sent. A StackWalk that pairs with nothing (its sample was
 * given up, or not a target thread) is dropped (stats.stacks_orphaned).
 * Idle-thread (tid 0) events have no stack and are never held; a SampledProfile
 * of a thread not traced is dropped at once.
 *
 * ---- Inserted records and pause
 * etw_decode_insert places a record by its time_ns: after every decoded record
 * with time_ns <= its own and before any later one. The backend stamps
 * inserts with the current QPC (pause, resume, set_rate, EVENT_LOST from the
 * counters, a message), but up to FlushTimer (1 s) of earlier records may
 * still sit in ETW's buffers. So the decoder holds an inserted record until
 * stream time (the highest ts fed) reaches its time, and everything decoded
 * later with an earlier time goes out before it. A held insert is also
 * released by the quiet-stream backstop (a tick with no record fed for
 * cfg.quiet_ns) and by flush; only then can a later record have an earlier
 * time, and that record's time is raised to the last emitted one (counted in
 * emit_steps_back). After flush an insert goes out at once (EVENT_CAPTURE_STOPPED).

 * Records kept while the start is pending count as decoded for this rule.
 * EVENT_CAPTURE_STARTED (time cfg.start_qpc) and the target's
 * EVENT_PROCESS_EXEC (same time) are inserted before set_target: at attach
 * before the first record is fed; in a launch once CreateProcess returned
 * (STARTED carries the pid), then set_target. Their time is below every
 * record's, so both come first.
 * Pause takes effect by timestamp: EVENT_SAMPLE, _CONTEXT_SWITCH, _WAKEUP and
 * LOST_STACK records whose time falls between an inserted paused
 * EVENT_CAPTURE_STATE and the next running one are dropped (in output order
 * this is "after the paused record"); the tables (threads, per-CPU running
 * thread, last switch-out per thread) keep being updated. A rate change
 * likewise applies from its EVENT_CAPTURE_STATE's time. Before that, at
 * decode time: a sample (SampledProfile, or a CSwitch's wait sample) whose
 * own timestamp falls in a pause interval (after the paused STATE's time, up
 * to and including the next running one's, as output order places records
 * against the marks; both taken when the insert is made) is not held at

 * all and is counted in stats.samples_paused (on-CPU) or waits_paused (a
 * CSwitch's wait sample), not as a lost stack: clearing
 * PROFILE does not stop SampledProfile on a system logger (an elevated
 * selfcheck saw 4110 after the pause), and with stack walks off those samples
 * would wait for a stack that never comes. Switches and wake-ups timed in a
 * pause are likewise not sent (stats.events_paused; the tables still learn
 * from them). The output-order drop above remains for what was decoded
 * before its pause was inserted, or raised by the step-back guard: counted
 * in stats.paused_by_order (some of those may be timed just before the
 * pause; the stream rule "nothing between the marks" wins).
 *
 * ---- What the decoder fills in
 * Target filter (the target, and with CAPTURE_FOLLOW_CHILDREN processes whose
 * parent is traced and for which cfg.belongs passes), on-CPU and wait
 * samples, switches, wake-ups (waker = the CPU's running thread from CSwitch;
 * ReadyThread Flag bit 0 = WAKEUP_IN_INTERRUPT and no waker; idle or unknown
 * running thread = waker 0), lifecycle, names, images (MODULE_ID_PE, DOS path
 * through cfg.devices), a child's PROCESS_EXEC right after its
 * PROCESS_CREATED with its first image's path (held like a stack, up to
 * cfg.hold_ns, then sent with an empty path), WoW64 processes skipped.
 * etw_decode_ended reports the target's end.
 *
 * ---- Lifecycle as the decoder sends it
 * For a traced process (the target, a followed child, not yet exited):
 * Thread/Start gives EVENT_THREAD_CREATED, then EVENT_THREAD_NAMED when its
 * name (@72) is not empty; Thread/End EVENT_THREAD_EXITED (after its held
 * samples are given up); every Thread/SetName EVENT_THREAD_NAMED (also an
 * empty name); Image/Load and /UnLoad EVENT_MODULE_LOADED and _UNLOADED with
 * MODULE_ID_PE (TimeDateStamp, then ImageSize as u32; MODULE_ID_NONE when
 * both are 0), size, and the path in DOS form; Process/End
 * EVENT_PROCESS_EXITED with EXIT_STATUS_KNOWN and ExitStatus (an NTSTATUS
 * or exit code, never EXIT_SIGNALED). Names are UTF-16 converted to UTF-8,
 * cut at THREAD_NAME_MAX or PATH_LEN_MAX bytes on a code point.
 * A child: its Process/Start is decoded with CAPTURE_FOLLOW_CHILDREN and a
 * traced parent. Process Flags bit 0x2 (WoW64): one EVENT_MESSAGE
 * (SEVERITY_WARNING, MESSAGE_GENERIC, its pid), stats.wow64_skipped, never
 * followed. Else belongs (above); excluded (0, or no callback): EVENT_MESSAGE
 * MESSAGE_SETID_EXCLUDED, stats.children_excluded; gone before the check
 * (-1: it lived less than the delivery delay, about FlushTimer): one
 * EVENT_MESSAGE (SEVERITY_INFO, MESSAGE_GENERIC, its pid), stats.children_gone,
 * not followed and not marked set-id. Followed:
 * EVENT_PROCESS_CREATED, then its EVENT_PROCESS_EXEC held for its first
 * Image/Load (the exe). A child's children are followed the same way.
 * The first two Image/Loads of a launched target or a followed child (exe,
 * ntdll) go out at its Process/Start time, right after its created and exec
 * events: the kernel logs them only after the first thread's first
 * switch-in (decode.c, SLOT_PROC). Records behind them wait, up to
 * cfg.hold_ns; then what came is sent and the rest go live, counted in
 * stats.proc_loads_short by cause (the helper logs it).
 * etw_decode_ended is STOP_TARGET_EXITED once the target's Process/End and
 * every followed child's are decoded. A pid reused after its Process/End is
 * a new, untraced process.
 * A DCStart decoded after the pending start ended (it was forced) updates
 * the tables, and in an attach seeds the target's thread or image at its own
 * time (images with MODULE_AT_START), unless a live Thread/Start of the
 * thread, or a live Image/Load or UnLoad of the image (pid and base), came
 * first (stats.dcstart_dup).
 * When a pending start ends, the quiet-stream clock starts again: the next
 * tick does not count the wait before it as quiet. */

typedef struct {
    void (*emit)(void *ctx, const RecordHeader *rec);
    void *ctx;
} EtwDecodeSink;

typedef struct {
    uint64_t qpc_freq;           /* ticks per second; ns = etw_qpc_to_ns */
    uint64_t start_qpc;          /* the capture start, EVENT_CAPTURE_STARTED's
                                    time: QPC just before StartTrace */
    uint32_t pid;                /* the target; 0 until etw_decode_set_target (launch) */
    uint32_t mode;               /* CaptureMode */
    uint32_t flags;              /* CaptureFlags in effect */
    uint32_t hold_bytes;         /* 0 = ETW_DECODE_HOLD_BYTES (tests use less) */
    uint64_t hold_ns;            /* 0 = ETW_DECODE_HOLD_NS */
    uint64_t quiet_ns;           /* 0 = ETW_DECODE_QUIET_NS */
    uint64_t pending_ns;         /* 0 = ETW_DECODE_PENDING_NS */
    uint32_t pending_bytes;      /* 0 = ETW_DECODE_PENDING_BYTES */
    bool     offline;            /* a recording: no live process; belongs is
                                    not called and every child belongs */
    const EtwDeviceMap *devices; /* NT to DOS prefixes; NULL keeps NT paths.
                                    Copied at create. */
    /* Does a followed child belong to the user (backend_native_belongs with
     * the connection's OsUser: token SID and integrity)?
     * Called once per child when its Process/Start is decoded, which can be
     * up to ETW_DECODE_PENDING_NS (5 s) after the event: the pid may have
     * been reused. So it gets the Process/Start's ts (raw QPC) and parent
     * pid; the implementation opens the pid, converts its GetProcessTimes
     * creation time to QPC with a fresh QPC/precise-wall pair read at each
     * call and fails closed when it is not the same process (creation time
     * off by more than 50 ms, another parent pid, or either unreadable;
     * win_proc_belongs_at in win_proc.h).
     * Fails closed: NULL when not offline, an error, or 0 excludes the
     * child. An excluded child is never forwarded: one EVENT_MESSAGE
     * MESSAGE_SETID_EXCLUDED with its pid (an elevated child of the same
     * account, e.g. through UAC, lands here). -1 (gone) is not followed
     * either, with a MESSAGE_GENERIC instead. */
    int    (*belongs)(void *ctx, uint32_t pid, uint32_t parent_pid, uint64_t start_ts);
    void    *belongs_ctx;
    /* Optional: the TimeDateStamp of the image at base in process pid,
     * read from the process; 0 when unknown. Asked for the target's images
     * seeded at an attach (MODULE_AT_START) whose record has TimeDateStamp 0:
     * on Windows 11 26300 every user-mode Image/DCStart has 0 there (kernel
     * images and live Image/Load have it; build/etw_1k.raw, etw_10k.raw,
     * etw_ctrlc.raw). An image whose TimeDateStamp stays 0 is sent with no
     * id (MODULE_ID_NONE), never with a (0, size) id the file cannot match. */
    uint32_t (*image_tds)(void *ctx, uint32_t pid, uint64_t base);
    void    *image_tds_ctx;
} EtwDecodeConfig;

#define ETW_DECODE_HOLD_BYTES    (8u << 20)
#define ETW_DECODE_HOLD_NS       100000000ull  /* 100 ms of stream time */
/* The quiet backstop was 100 ms at first: live delivery comes in
 * bursts FlushTimer (1 s) apart when buffers do not fill (first elevated
 * selfcheck: 472 samples given up by a 100 ms backstop between bursts, inserts
 * forced out ahead of their records); it must outlast FlushTimer. */
#define ETW_DECODE_QUIET_NS      1200000000ull /* 1.2 s without records: FlushTimer + 200 ms */
#define ETW_DECODE_PENDING_NS    5000000000ull /* 5 s of stream time */
#define ETW_DECODE_PENDING_BYTES (64u << 20)

typedef struct EtwDecoder EtwDecoder;

/* NULL when out of memory or cfg.qpc_freq is 0. */
EtwDecoder *etw_decode_create(const EtwDecodeConfig *cfg);
void        etw_decode_record(EtwDecoder *d, const EtwRecord *rec, const EtwDecodeSink *sink);
void        etw_decode_tick(EtwDecoder *d, uint64_t now_ns, const EtwDecodeSink *sink);
void        etw_decode_set_target(EtwDecoder *d, uint32_t pid, const EtwDecodeSink *sink);
void        etw_decode_insert(EtwDecoder *d, const RecordHeader *rec, const EtwDecodeSink *sink);
/* The session counters (ControlTrace QUERY), every poll, with the QPC of the
 * query: an increase of events_lost or rt_buffers_lost since the last call
 * (from 0 at the session start) is inserted as one EVENT_LOST
 * {LOST_IN_KERNEL, cpu UINT32_MAX, count = the events_lost increase}, with
 * LOST_COUNT_KNOWN only when no real-time buffer was lost (a lost buffer held
 * an unknown number of events). RT_LostEvent records in the stream are only
 * counted (stats.rt_lost_records), so a loss is reported once. */
void        etw_decode_counters(EtwDecoder *d, uint64_t qpc, const EtwCounters *c, const EtwDecodeSink *sink);
/* Ends the stream: pending start resolved, every held sample given up (and
 * counted), every held record emitted. Called once, before the final
 * EVENT_CAPTURE_STOPPED is inserted. */
void        etw_decode_flush(EtwDecoder *d, const EtwDecodeSink *sink);
void        etw_decode_destroy(EtwDecoder *d);

/* 0 while the capture goes on; STOP_TARGET_EXITED once the target and every
 * followed child have exited (Process/End). Checked after each drain. */
uint32_t    etw_decode_ended(const EtwDecoder *d);

/* Counters for the selfcheck, the helper's log and tests. */
typedef struct {
    uint64_t records;            /* fed */
    uint64_t bad_layout;         /* a known event whose version or length the
                                    decoder does not read: skipped */
    uint64_t steps_back;         /* step-back guard hits: records delivered
                                    earlier than one fed before them */
    uint64_t max_step_back_ns;
    uint64_t emit_steps_back;    /* output records raised to the last emitted
                                    time: what follows an insert released early
                                    (quiet backstop, flush, full) */
    uint64_t max_emit_step_back_ns;
    uint64_t samples_paused;     /* on-CPU samples (SampledProfile) timed
                                    inside a pause by their own timestamp:
                                    dropped at decode, not held, not a loss.
                                    With the source stopped (UPDATE without
                                    PROFILE) only those of the moments the
                                    pause and resume calls take */
    uint64_t lost_stacks_paused; /* LOST_STACK counts not sent because they
                                    fell in a pause (output order) */
    uint64_t step_losses;        /* EVENT_LOST {LOST_IN_HELPER, count unknown}
                                    sent for step-back guard hits, at most one
                                    per tick */
    uint64_t seeded_from_end;    /* attach: target threads and images with no
                                    DCStart, seeded from their live End or
                                    UnLoad in the pending records */
    uint64_t children_gone;      /* followed-child check found it gone
                                    (belongs -1): MESSAGE_GENERIC, not set-id */
    uint64_t waits_paused;       /* wait samples likewise: CSwitch goes on
                                    while paused, so one per switch-in of a
                                    target thread (seen: 1069 in a 1 s pause of
                                    a busy burner, with 2136 switches) */
    uint64_t events_paused;      /* switches and wake-ups likewise */
    uint64_t paused_by_order;    /* samples, switches, wake-ups dropped at
                                    output because they came after a paused
                                    record (decoded before that pause was
                                    inserted, or raised by the step-back guard;
                                    the latter may be timed before the pause) */


    uint64_t pending_kept;       /* records kept while the start was pending */
    uint64_t pending_forced;     /* pending ended by its time or size bound */
    uint64_t dcstart_dup;        /* DCStart left out: a live record came first */
    uint64_t inserts_forced;     /* inserts released by the backstop or flush
                                    before stream time reached them */
    uint64_t rt_lost_records;    /* RT_LostEvent records seen (the counters
                                    from ControlTrace are what is reported) */
    uint64_t emitted;
    uint64_t samples_on_cpu, samples_wait;
    uint64_t waits_unknown;      /* SAMPLE_WAIT_UNKNOWN */
    uint64_t switches, wakeups, wakeups_in_interrupt, wakers_unknown;
    uint64_t stacks_two_part;    /* completed by a later user part */
    uint64_t stacks_shared;      /* kernel part only, completed with the user
                                    part of a later event of its thread */
    uint64_t stacks_truncated;
    uint64_t stacks_orphaned;    /* StackWalk that paired with nothing */
    uint64_t lost_stacks;        /* given up, total; the parts below add up to it */
    uint64_t lost_stacks_on_cpu; /* of them on-CPU (SampledProfile) samples; the
                                    rest are wait samples */
    uint64_t lost_stacks_stream; /* by cfg.hold_ns of stream time */
    uint64_t lost_stacks_quiet;  /* by the quiet-stream backstop */
    uint64_t lost_stacks_exit;   /* by Thread/End */
    uint64_t lost_stacks_full;   /* by a full hold buffer */
    uint64_t lost_stacks_flush;  /* at flush */
    uint64_t lost_stacks_skipped;/* kernel part only, then a user-mode event
                                    of its thread completed first */
    uint64_t max_user_lag_ns;    /* longest wait for a user part that came */
    uint64_t samples_filtered;   /* not a traced thread */
    uint64_t processes_created, process_exits, children_excluded, wow64_skipped;
    uint64_t threads_created, threads_exited, threads_named;
    uint64_t modules_loaded, modules_unloaded;
    uint64_t execs_no_path;      /* a child's exec sent with an empty path (no
                                    image load within the hold) */
    uint64_t counter_losses;     /* EVENT_LOST inserted by etw_decode_counters */
    uint64_t proc_loads_short;   /* a launched target's or followed child's
                                    wait for its exe and ntdll loads ended
                                    before both came (the rest go out live,
                                    after its first wait sample); by cause: */
    uint64_t proc_loads_short_stream; /* cfg.hold_ns of stream time */
    uint64_t proc_loads_short_quiet;  /* the quiet-stream backstop */
    uint64_t proc_loads_short_exit;   /* its Process/End, or its pid reused */
    uint64_t proc_loads_short_full;   /* a full hold buffer */
    uint64_t proc_loads_short_flush;  /* at flush */
    uint64_t inserts_dropped;    /* malformed, or larger than the hold buffer */
} EtwDecodeStats;

void etw_decode_stats(const EtwDecoder *d, EtwDecodeStats *out);

#endif
