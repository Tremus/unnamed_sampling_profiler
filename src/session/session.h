#ifndef SESSION_SESSION_H
#define SESSION_SESSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "base/arena.h"
#include "base/atomic.h"
#include "capture/events.h"
#include "symbols/symbols.h"

/* The session store, the query, and the aggregate results the views read
 * (plan 4.3, 4.4, 4.7).
 *
 * ---------------------------------------------------------------- threads
 *
 * Ingest thread (exactly one per Session). The only writer: every arena push,
 * table append, field update and clear. It appends a batch of records, then
 * calls session_publish, which release-stores the counts in dependency order
 * and published_ns last. It runs until asked to quit: it waits for input
 * with a timeout of at most SESSION_WAKE_MS and at every wake (with or
 * without data, also while paused and after EVENT_CAPTURE_STOPPED) calls
 * session_publish, which runs a pending clear, then returns when
 * session_quit_requested is true. Whoever owns the input may also wake it
 * sooner (a pipe of its own); the timeout alone bounds the delay.
 *
 * Shutdown (UI thread): stop or drop every reader of the Session (cancel and
 * join workers, drop results), session_request_quit, wake the ingest thread
 * if it can, join it, session_release. If the owner joins the ingest thread
 * earlier (it ended on its own, say on a read error), the joining thread
 * becomes the writer: it calls session_publish once, then session_clear itself
 * when asked to clear, and session_release at shutdown.
 *
 * Readers (the UI thread and rebuild workers) never lock. They take a
 * SessionSnapshot, which acquire-loads the counts in reverse dependency order,
 * and read only elements below those counts with time_ns < snap.time_ns
 * (elements at or after it may be incomplete). Published elements never
 * change except the fields marked "atomic". The writer release-stores such a
 * field only after writing what it refers to (a string, an exit status), so a
 * reader that acquire-loads it may read the element it names directly, even
 * when that index is at or above the snapshot's count: such an index is not
 * checked against the snapshot.
 *
 * Results (Agg*) each live in their own arena, the struct included. A worker
 * builds one for a query, then hands it over with agg_slot_offer (a release).
 * The UI thread takes it at the start of a frame with agg_slot_take (an
 * acquire); from then on only the UI thread reads, folds new samples into or
 * releases it, so the arena's single-thread rule holds. Until a new result
 * arrives the UI keeps drawing and folding the previous one. A result whose
 * serial is not the current query serial is released unused. Workers poll an
 * AggCancel and stop early when the query has moved on.
 *
 * Clear (UI thread):
 *   1. cancel and join this session's workers, drop every result of it;
 *   2. cancel every other open session's workers too (they rebuild in step
 *      4) and, with no drawing in progress, call Symbols trim with the
 *      SymModule ids of all open sessions (SessionModule.sym below each
 *      session's module count). Modules survive a clear, so the clearing
 *      session keeps every module it ever loaded; what a clear frees is the
 *      symbol tables of sessions already closed and tables superseded by a
 *      re-resolve. Ingest threads keep running (add_module is safe alongside
 *      trim), so a module registered just after the list was read may have
 *      its tables dropped: one re-read later, never a wrong answer;
 *   3. session_request_clear, then read nothing from this Session until
 *      session_epoch returns the value it gave. Ingest clears within
 *      SESSION_WAKE_MS and publishes the new epoch;
 *   4. rebuild this session's results and the other sessions' (trim advanced
 *      the symbol generation, so those would rebuild anyway).
 *
 * ----------------------------------------------------------------- layout
 *
 * Every table is a SegArray: chunks of doubling size, each one arena push, so
 * elements are contiguous inside a chunk and never move. An index is a
 * uint32_t; SESSION_NONE (UINT32_MAX) means "none". Records hold indices, never
 * pointers (strings are an index into the string table), so a later save can
 * write the tables out and rewrite only the chunk and string pointers.
 *
 * Two arenas per Session:
 *   tables  strings, processes, threads, modules, nodes, messages.
 *           Never reset during a session, so these indices stay valid
 *           across clear.
 *   data    wake-ups, samples, wait blocks, per-thread transitions, marks,
 *           lost records. Reset by clear.
 *
 * Symbol names are not stored here. Stacks keep raw addresses; every frame's
 * node knows its module instance, whose SymModule id and base give
 * (module, offset) for src/symbols/symbols.h. Aggregates group by AggFuncKey,
 * which an AggResolver (backed by symbols.h) supplies; views ask symbols.h for
 * names. */

#define SESSION_NONE      UINT32_MAX
#define SESSION_INDEX_MAX (UINT32_MAX - 1u)  /* elements a table can hold */
#define SESSION_TIME_OPEN UINT64_MAX         /* "not yet": still alive, still mapped, follow the present */
#define SESSION_WAKE_MS   50u                /* longest the ingest thread sleeps without checking clear */

#define SESSION_STATIC_ASSERT(name, cond) typedef char session_assert_##name[(cond) ? 1 : -1]

/* ---------------------------------------------------------- SegArray */

/* Chunk k holds (1 << (shift + k)) elements and starts at element
 * ((1 << k) - 1) << shift. 32 chunks cover SESSION_INDEX_MAX elements for any
 * shift. The directory is inline, so the struct never moves either. */
#define SEG_CHUNKS_MAX 32u

typedef struct {
    void    *chunk[SEG_CHUNKS_MAX]; /* NULL until first used; writer sets before publishing */
    uint32_t elem_size;             /* bytes, a multiple of 8 */
    uint32_t shift;                 /* log2 of chunk 0's element count */
    uint32_t count;                 /* atomic: published elements */
    uint32_t pending;               /* writer only: elements pushed, published or not */
} SegArray;

static inline uint32_t seg__msb(uint32_t x) /* x > 0 */
{
#if defined(_MSC_VER) && !defined(__clang__)
    unsigned long i; _BitScanReverse(&i, x); return (uint32_t)i;
#else
    return 31u - (uint32_t)__builtin_clz(x);
#endif
}

static inline void seg_init(SegArray *s, uint32_t elem_size, uint32_t shift)
{
    memset(s, 0, sizeof *s);
    s->elem_size = elem_size;
    s->shift = shift;
}

/* Any element below a count the caller has acquired (or, on the writer,
 * below pending), or one named by an acquired atomic field. */
static inline void *seg_at(const SegArray *s, uint32_t i)
{
    uint32_t k = seg__msb((i >> s->shift) + 1u);
    uint32_t first = (uint32_t)((((uint64_t)1 << k) - 1u) << s->shift);
    return (char *)s->chunk[k] + (size_t)(i - first) * s->elem_size;
}

/* Readers: the published count (acquire). */
static inline uint32_t seg_count(const SegArray *s)
{
    return atomic_load_acquire_u32(&s->count);
}

/* Writer: a zeroed slot at index pending, not yet visible to readers. NULL
 * when the arena cannot grow or the table is full; the caller stops the
 * capture (plan 4.3). */
static inline void *seg_push(SegArray *s, Arena *a)
{
    uint32_t i = s->pending;
    if (i >= SESSION_INDEX_MAX)
        return NULL;
    uint32_t k = seg__msb((i >> s->shift) + 1u);
    uint32_t first = (uint32_t)((((uint64_t)1 << k) - 1u) << s->shift);
    if (!s->chunk[k]) {
        void *c = arena_push(a, (size_t)s->elem_size << (s->shift + k));
        if (!c)
            return NULL;
        s->chunk[k] = c;
    }
    char *p = (char *)s->chunk[k] + (size_t)(i - first) * s->elem_size;
    memset(p, 0, s->elem_size);
    s->pending = i + 1u;
    return p;
}

/* Writer: make every pushed element visible (release). */
static inline void seg_publish(SegArray *s)
{
    atomic_store_release_u32(&s->count, s->pending);
}

/* ------------------------------------------------------------ strings */

/* Index 0 is the empty string, so a string field of 0 means "none". */
typedef struct {
    const char *ptr;   /* in the tables arena, NUL-terminated */
    uint32_t    len;   /* bytes, NUL not counted */
    uint32_t    reserved;
} SessionString;

/* ---------------------------------------------------------- processes */

/* SessionProcessFlags */
#define SESSION_PROC_TARGET   0x0001u /* the launched or attached process */
#define SESSION_PROC_CHILD    0x0002u /* a followed child (EVENT_PROCESS_CREATED) */
#define SESSION_PROC_EXTERNAL 0x0004u /* only seen as a waker: no lifecycle, no samples */
#define SESSION_PROC_EXCLUDED 0x0008u /* became set-id; nothing of it after that (MESSAGE_SETID_EXCLUDED) */

/* One per process instance: a reused pid gets a new entry. Its stack root
 * node is ingest-private; readers find a process's nodes by SessionNode.process. */
typedef struct {
    uint64_t created_ns;  /* capture start for the target and at-attach processes */
    uint64_t exited_ns;   /* atomic; SESSION_TIME_OPEN while alive */
    uint32_t pid;
    uint32_t parent_pid;  /* 0 when unknown */
    uint32_t parent;      /* process index, SESSION_NONE when not in the table */
    uint32_t flags;       /* atomic; SessionProcessFlags */
    uint32_t name;        /* atomic; string: the exec path, latest exec. External
                             processes: from SessionEnv.process_name, 0 if none */
    int32_t  exit_status; /* written before exited_ns is published */
    uint32_t exit_flags;  /* ExitFlags (capture/events.h), same rule */
    uint32_t reserved;
    SegArray map_changes; /* SessionMapChange, tables arena, time order; its own count */
} SessionProcess;

/* One change of a process's module map (a load, an unload, or the end of all
 * its modules at exec or exit). Ingest appends it after the change is in
 * s->modules, and session_publish publishes it after s->modules. The map
 * version in effect at time t is the number of changes with time_ns <= t
 * (session_map_version); every sample time with one version sees the same
 * set of modules, which is what stub-folding caches key on. */
typedef struct {
    uint64_t time_ns;
} SessionMapChange;

/* ------------------------------------------------------------ threads */

typedef enum {
    SESSION_STATE_UNKNOWN   = 0, /* no data: before the first switch, paused, after a loss */
    SESSION_STATE_RUNNING   = 1,
    SESSION_STATE_WAITING   = 2, /* left the CPU voluntarily */
    SESSION_STATE_PREEMPTED = 3  /* left the CPU still runnable (SWITCH_PREEMPTED) */
} SessionThreadState;

/* A thread's state from time_ns until the next transition's time_ns. The last
 * visible one (time_ns < snap.time_ns) lasts until the thread's exited_ns if
 * that is below snap.time_ns, else until snap.time_ns; either way it never
 * ends before it starts. Transitions are in time order. */
typedef struct {
    uint64_t time_ns;
    uint32_t cpu;       /* RUNNING: the CPU; otherwise UINT32_MAX */
    uint16_t state;     /* SessionThreadState */
    uint16_t reserved;
} SessionTransition;

/* SessionThreadFlags */
#define SESSION_THREAD_AT_START 0x0001u /* existed when the capture began */
#define SESSION_THREAD_EXTERNAL 0x0002u /* only seen as a waker: no transitions, no samples */

typedef struct {
    uint64_t  tid;
    uint64_t  created_ns;
    uint64_t  exited_ns;   /* atomic; SESSION_TIME_OPEN while alive */
    uint32_t  process;     /* process index */
    uint32_t  flags;       /* SessionThreadFlags, set once */
    uint32_t  name;        /* atomic; string, 0 until named; external threads stay 0 */
    uint32_t  reserved;
    SegArray  transitions; /* SessionTransition, in the data arena; its own count */
} SessionThread;

/* ------------------------------------------------------------ modules */

/* SessionModuleFlags */
#define SESSION_MODULE_AT_START     0x0001u /* MODULE_AT_START: mapped before the capture */
#define SESSION_MODULE_CACHE_REGION 0x0002u /* the whole dyld shared cache, registered with
                                               SYM_DESC_SHARED_CACHE: offsets are from the
                                               cache base, and a lookup answers for the image
                                               inside it (SymLookup.module) */

/* One mapping into one process over [load_ns, unload_ns). The same range may
 * hold another module later (plan 5.4.5), so a lookup needs a time. An exec
 * or exit ends every module of the process at that time. The image itself
 * (path, UUID, system flag, names) is the Symbols instance's: sym is the id
 * add_module returned, shared by every mapping of one image. */
typedef struct {
    uint64_t  base;
    uint64_t  size;      /* 0 when unknown: covers base up to the next module */
    uint64_t  load_ns;
    uint64_t  unload_ns; /* atomic; SESSION_TIME_OPEN while mapped */
    uint32_t  process;
    SymModule sym;       /* never 0 (add_module failing ends the capture as no space) */
    uint32_t  flags;     /* SessionModuleFlags */
    uint32_t  reserved;
} SessionModule;

/* ------------------------------------------------------- stack nodes */

/* SessionNodeFlags */
#define SESSION_NODE_ROOT      0x0001u /* a process's root: no address */
#define SESSION_NODE_RETURN    0x0002u /* addr is a return address: look up with
                                          SYM_LOOKUP_RETURN_ADDRESS */
#define SESSION_NODE_TRUNCATED 0x0004u /* pseudo frame under the root: the stack was deeper
                                          than captured (SAMPLE_TRUNCATED) */

/* The deduplicated call tree (plan 4.3). A stack is stored as its leaf node;
 * parents lead outward to the process's root. Two frames share a node when
 * they have the same parent, address, SESSION_NODE_RETURN bit and module
 * instance. frames[0] of a sample (the pc) gets no RETURN bit; every outer
 * frame does. The link register is not part of the stack (see
 * SessionCpuSample.lr). */
typedef struct {
    uint64_t addr;      /* raw address; 0 for ROOT and TRUNCATED */
    uint32_t parent;    /* node index; SESSION_NONE for a root */
    uint32_t module;    /* module instance covering addr at the sample's time
                           (part of the sharing key), SESSION_NONE if none */
    uint32_t process;
    uint16_t depth;     /* root 0 */
    uint16_t flags;     /* SessionNodeFlags */
} SessionNode;

/* ----------------------------------------------- samples and wake-ups */

/* Weight: 1e9 / rate_hz ns of the rate in effect at time_ns (SessionMark). In
 * a query when time_ns is in [start_ns, end_ns). */
typedef struct {
    uint64_t time_ns;
    uint64_t lr;        /* link register at the sample, 0 if none. Kept so the
                           frameless-leaf splice (plan 5.4.1) is done at
                           aggregation: see agg_splice */
    uint32_t node;      /* leaf */
    uint32_t thread;
} SessionCpuSample;

/* time_ns is when the thread came back on CPU; the wait covers
 * [time_ns - wait_ns, time_ns). A wait still in progress has no sample yet.
 * In a query when that interval overlaps [start_ns, end_ns), weighted by the
 * overlap, counted once. SAMPLE_WAIT_UNKNOWN: the interval is unknown; it is
 * in the query when time_ns is in the range, counted, weight 0. */
typedef struct {
    uint64_t time_ns;
    uint64_t wait_ns;
    uint64_t lr;
    uint32_t node;
    uint32_t thread;
    uint32_t wakeup;    /* the wake-up that ended this wait: the woken thread's
                           latest wake-up in [time_ns - wait_ns, time_ns];
                           SESSION_NONE if there was none */
    uint16_t flags;     /* SampleFlags (SAMPLE_WAIT_UNKNOWN; SAMPLE_TRUNCATED) */
    uint16_t reserved;
} SessionWaitSample;

/* Wait samples are in end-time order, so a wait that began inside a range may
 * end long after it. One block per SESSION_WAIT_BLOCK wait samples, appended
 * when the block is full, holds the earliest begin time in it: a reader
 * scanning past end_ns skips blocks with min_begin_ns >= end_ns and scans the
 * unfinished last block sample by sample. */
#define SESSION_WAIT_BLOCK 1024u

typedef struct {
    uint64_t min_begin_ns; /* min(time_ns - wait_ns) over the block; UNKNOWN waits use time_ns */
} SessionWaitBlock;

typedef struct {
    uint64_t time_ns;
    uint32_t woken;         /* thread index */
    uint32_t waker;         /* thread index (possibly an external thread); SESSION_NONE
                               if unknown. With WAKEUP_IN_INTERRUPT only the interrupted
                               thread: never blame it */
    uint32_t waker_process; /* process index (possibly external); SESSION_NONE if unknown */
    uint32_t cpu;
    uint16_t flags;         /* WakeupFlags */
    uint16_t reserved;
    uint32_t reserved2;
} SessionWakeup;

/* --------------------------------------------- marks, losses, messages */

typedef enum {
    SESSION_MARK_STARTED = 1, /* value: rate_hz */
    SESSION_MARK_PAUSED  = 2, /* value: rate_hz */
    SESSION_MARK_RESUMED = 3, /* value: rate_hz */
    SESSION_MARK_RATE    = 4, /* value: new rate_hz */
    SESSION_MARK_STOPPED = 5, /* value: StopReason */
    SESSION_MARK_CLEARED = 6  /* first mark after a clear; value: rate_hz, state is in effect */
} SessionMarkKind;

typedef struct {
    uint64_t time_ns;
    uint32_t kind;      /* SessionMarkKind */
    uint32_t value;
} SessionMark;

typedef struct {
    uint64_t time_ns;
    uint64_t count;     /* with LOST_COUNT_KNOWN */
    uint32_t cpu;
    uint32_t flags;     /* LostFlags */
} SessionLost;

typedef struct {
    uint64_t time_ns;
    uint16_t severity;  /* Severity */
    uint16_t code;      /* MessageCode */
    uint32_t text;      /* string */
} SessionMessage;

/* ------------------------------------------------------------ session */

typedef struct {
    uint64_t start_ns;  /* EVENT_CAPTURE_STARTED */
    uint64_t wall_ns;
    uint32_t target_pid;
    uint32_t target;    /* process index */
    uint32_t mode;      /* CaptureMode */
    uint32_t flags;     /* CaptureFlags */
} SessionCapture;

/* Name of a process outside the target, by pid (an OS call; the stream sends
 * none, plan 4.6). Called on the ingest thread, once per external process.
 * Writes up to cap bytes, no NUL needed; returns the length, 0 if unknown. */
typedef uint32_t (*SessionProcessNameFn)(void *user, uint32_t pid, char *buf, uint32_t cap);

/* What a Session gets from the GUI. */
typedef struct {
    Symbols             *symbols;      /* the GUI-wide instance; ingest calls add_module */
    uint32_t             capture_id;   /* SymModuleDesc.epoch for every module of this
                                          session. A GUI-wide counter the UI thread keeps:
                                          starts at 1, +1 for every new Session, never
                                          reused while the GUI runs. Not Session.epoch */
    uint32_t             reserved;
    SessionProcessNameFn process_name; /* NULL: external processes stay unnamed */
    void                *user;
} SessionEnv;

typedef struct SessionIngest SessionIngest;           /* ingest-private (T2a) */
typedef struct SessionModuleIndex SessionModuleIndex; /* ingest-private (T2b) */

/* One capture. A new launch or attach gets a new Session; clear keeps it. */
typedef struct {
    Arena tables;
    Arena data;

    /* tables arena */
    SegArray strings;      /* SessionString */
    SegArray processes;    /* SessionProcess */
    SegArray threads;      /* SessionThread */
    SegArray modules;      /* SessionModule */
    SegArray nodes;        /* SessionNode */
    SegArray messages;     /* SessionMessage */
    /* data arena */
    SegArray wakeups;      /* SessionWakeup, time order */
    SegArray wait_samples; /* SessionWaitSample, end-time order */
    SegArray wait_blocks;  /* SessionWaitBlock, one per full SESSION_WAIT_BLOCK */
    SegArray cpu_samples;  /* SessionCpuSample, time order */
    SegArray marks;        /* SessionMark, time order */
    SegArray lost;         /* SessionLost, time order */

    SessionEnv     env;
    SessionCapture capture;   /* written at EVENT_CAPTURE_STARTED, before the first publish
                                 with published_ns != 0 */
    uint64_t published_ns;    /* atomic: every event with time_ns < published_ns is
                                 published; 0 before the capture started. After
                                 EVENT_CAPTURE_STOPPED it is the stop time + 1 */
    uint32_t epoch;           /* atomic: incremented by each clear; a new session in the app starts at the previous session's epoch + 1 (app.c open_session), so epochs rise across sessions */
    uint32_t clear_request;   /* atomic: written by the UI only */
    uint32_t quit_request;    /* atomic: written by the UI only; nonzero: ingest returns */
    uint32_t reserved2;
    uint32_t state;           /* atomic: CaptureState */
    uint32_t rate_hz;         /* atomic: rate in effect */
    uint32_t stop_reason;     /* atomic: 0 while capturing, else StopReason */
    uint32_t reserved;

    SessionIngest      *ingest;   /* writer only: dedup and lookup indexes, current thread states */
    SessionModuleIndex *modindex; /* writer only */
} Session;

/* Readers' view: indices below these counts, with time_ns < time_ns, are
 * safe and complete. */
typedef struct {
    uint64_t time_ns;   /* published_ns at the snapshot */
    uint32_t epoch;
    uint32_t strings, processes, threads, modules, nodes, messages;
    uint32_t wakeups, wait_samples, wait_blocks, cpu_samples, marks, lost;
} SessionSnapshot;

/* Reverse of session_publish's order: whatever an element refers to is
 * published before it, so reading the referring count first is enough. */
static inline void session_snapshot(const Session *s, SessionSnapshot *out)
{
    out->time_ns      = atomic_load_acquire_u64(&s->published_ns);
    out->epoch        = atomic_load_acquire_u32(&s->epoch);
    out->lost         = seg_count(&s->lost);
    out->marks        = seg_count(&s->marks);
    out->cpu_samples  = seg_count(&s->cpu_samples);
    out->wait_blocks  = seg_count(&s->wait_blocks);
    out->wait_samples = seg_count(&s->wait_samples);
    out->wakeups      = seg_count(&s->wakeups);
    out->messages     = seg_count(&s->messages);
    out->nodes        = seg_count(&s->nodes);
    out->modules      = seg_count(&s->modules);
    out->threads      = seg_count(&s->threads);
    out->processes    = seg_count(&s->processes);
    out->strings      = seg_count(&s->strings);
}

static inline const SessionString *session_string(const Session *s, uint32_t i)
{ return (const SessionString *)seg_at(&s->strings, i); }
static inline const SessionProcess *session_process(const Session *s, uint32_t i)
{ return (const SessionProcess *)seg_at(&s->processes, i); }
static inline const SessionThread *session_thread(const Session *s, uint32_t i)
{ return (const SessionThread *)seg_at(&s->threads, i); }
static inline const SessionModule *session_module(const Session *s, uint32_t i)
{ return (const SessionModule *)seg_at(&s->modules, i); }
static inline const SessionNode *session_node(const Session *s, uint32_t i)
{ return (const SessionNode *)seg_at(&s->nodes, i); }
static inline const SessionCpuSample *session_cpu_sample(const Session *s, uint32_t i)
{ return (const SessionCpuSample *)seg_at(&s->cpu_samples, i); }
static inline const SessionWaitSample *session_wait_sample(const Session *s, uint32_t i)
{ return (const SessionWaitSample *)seg_at(&s->wait_samples, i); }
static inline const SessionWakeup *session_wakeup(const Session *s, uint32_t i)
{ return (const SessionWakeup *)seg_at(&s->wakeups, i); }

static inline uint32_t session_epoch(const Session *s)
{ return atomic_load_acquire_u32(&s->epoch); }

/* UI thread, step 3 of a clear (see the top of this file). Returns the epoch
 * to wait for; read nothing from the Session until session_epoch returns it. */
static inline uint32_t session_request_clear(Session *s)
{
    uint32_t want = session_epoch(s) + 1u;
    atomic_store_release_u32(&s->clear_request, want);
    return want;
}

/* Readers: the version of process's module map in effect at time_ns (see
 * SessionMapChange), for a time_ns below the snapshot's time_ns. Acquires the
 * change count, so a module list built from s->modules after this call
 * includes every change up to that version. */
static inline uint32_t session_map_version(const Session *s, uint32_t process, uint64_t time_ns)
{
    const SegArray *c = &session_process(s, process)->map_changes;
    uint32_t lo = 0, hi = seg_count(c);
    while (lo < hi) { /* first change with time_ns > t */
        uint32_t mid = lo + (hi - lo) / 2u;
        if (((const SessionMapChange *)seg_at(c, mid))->time_ns <= time_ns) lo = mid + 1u;
        else hi = mid;
    }
    return lo;
}

/* Readers: the modules of process mapped at time_ns (load_ns <= t < acquire of
 * unload_ns), as instance indices in load (index) order, only from modules
 * below snap->modules. Writes up to max into out and returns how many are
 * mapped (more than max means out was too small). Pair with
 * session_map_version, read first, for cache keys. process must be below
 * snap->processes; time_ns below snap->time_ns. */
static inline uint32_t session_modules_at(const Session *s, const SessionSnapshot *snap,
                                          uint32_t process, uint64_t time_ns,
                                          uint32_t *out, uint32_t max)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < snap->modules; i++) {
        const SessionModule *m = session_module(s, i);
        if (m->process != process || m->load_ns > time_ns ||
            time_ns >= atomic_load_acquire_u64(&m->unload_ns))
            continue;
        if (n < max)
            out[n] = i;
        n++;
    }
    return n;
}

/* UI thread, at shutdown (see the top of this file). */
static inline void session_request_quit(Session *s)
{ atomic_store_release_u32(&s->quit_request, 1u); }
/* Ingest thread, at every wake. */
static inline bool session_quit_requested(const Session *s)
{ return atomic_load_acquire_u32(&s->quit_request) != 0; }

/* Ingest thread only (T2a unless noted). */

/* Reserve both arenas (reserve bytes each) and set up the tables. env is copied. */
bool session_init(Session *s, size_t reserve, const SessionEnv *env);
/* After the ingest thread has been joined and no reader is left. */
void session_release(Session *s);
/* Append one record of the event stream. Unpublished until session_publish.
 * False when an arena cannot grow: the caller stops the capture with
 * STOP_NO_SPACE and keeps the data (T2c). */
bool session_ingest(Session *s, const RecordHeader *rec);
/* Publish all appended records: tables first (strings, processes, threads,
 * modules, each process's map_changes, nodes, messages), then wakeups,
 * wait_samples, wait_blocks, cpu_samples, marks, lost, each thread's
 * transitions, then published_ns.
 * Then, if clear_request differs from epoch, session_clear. The ingest thread
 * calls this after each batch and at every wake without data. */
void session_publish(Session *s);
/* The periodic growth check (T2c): for each arena past 75% of its current
 * block, reserve the next block now so the hot path never has to. False when a
 * reservation failed. session_publish runs it (when the capture is not
 * stopped) and ends the capture itself on failure; callers need not. */
bool session_grow(Session *s);
/* End the capture because address space ran out: stop_reason = STOP_NO_SPACE,
 * a SEVERITY_ERROR message, a STOPPED mark, and every later record dropped,
 * exactly as after EVENT_CAPTURE_STOPPED. Data stays readable. The caller (the
 * owner of the backend) should also tell the backend to stop; its own
 * EVENT_CAPTURE_STOPPED is then ignored. Call it when session_ingest returns
 * false. Ingest thread only; does nothing if already stopped. */
void session_stop_no_space(Session *s);
/* Reset the data arena, every thread's transitions, and every ingest-private
 * state that points into the data arena (each thread's last wake-up, the
 * partial wait block); tables, nodes, the node and module indexes and each
 * thread's kept state survive. Append a SESSION_MARK_CLEARED (and PAUSED or
 * STOPPED when in effect) and each live thread's kept state as its first
 * transition, stamped one ns below the last event time so readers see them at
 * once, then publish the new epoch (T2c). */
void session_clear(Session *s);

/* Time-aware module map (T2b, src/session/modules.c). Ingest thread only.
 * loaded registers the image with env.symbols->ops->add_module (path, UUID,
 * size, epoch = env.capture_id; SYM_DESC_SHARED_CACHE and
 * SESSION_MODULE_CACHE_REGION for an event with MODULE_SHARED_CACHE) and stores
 * the SymModule id. loaded, unloaded and modules_end each append a
 * SessionMapChange to the process after the change is written to s->modules;
 * an unload matching no open module with that base, and an end with nothing
 * mapped, add none.
 *
 * Shared-cache repeat: a MODULE_SHARED_CACHE load for a process whose cache
 * region is still mapped returns that instance's index, adds no module and no
 * change, and is not a fresh load (its time is ignored).
 * Callers (T2a): process must be below processes.pending; event times must not
 * be below published_ns (clamp or order them first), since readers ignore
 * changes and loads they have already passed.
 *
 * Readers do not call session_module_find. A frame's module at a sample time
 * is the SessionNode.module resolved at ingest. For the stub-folding image
 * list, session_modules_at (below) scans the modules below snap.modules of
 * that process with load_ns <= t < acquire(unload_ns), in load order. */
uint32_t session_module_loaded(Session *s, uint32_t process, const EventModule *ev);   /* new instance index, SESSION_NONE on no space */
void     session_module_unloaded(Session *s, uint32_t process, const EventModule *ev);
void     session_modules_end(Session *s, uint32_t process, uint64_t time_ns);           /* exec or exit */
/* The instance mapping addr in process at time_ns, SESSION_NONE if none: a
 * sized module covering addr (the latest loaded if several), else the unsized
 * module with the greatest base at or below addr if no other mapped module
 * starts between its base and addr.
 * INGEST THREAD ONLY: reads unpublished modules (modules.pending) and writes a
 * private cache (modindex), though s is const. */
uint32_t session_module_find(const Session *s, uint32_t process, uint64_t addr, uint64_t time_ns);

/* ------------------------------------------------------------- query */

typedef enum {
    QUERY_ON_CPU  = 1, /* cpu_samples, weight = sample period */
    QUERY_WAITING = 2  /* wait_samples, weight = overlap of the wait with the range */
} QueryMode;

/* QueryFlags (plan 3.4, 3.5) */
#define QUERY_HIDE_SYSTEM     0x0001u /* drop frames of system modules (AggResolver.is_system) */
#define QUERY_COLLAPSE_SYSTEM 0x0002u /* keep the outermost system frame of each run, drop the rest */
#define QUERY_FOLD_STUBS      0x0004u /* a leaf stub becomes its target function */
#define QUERY_INLINED         0x0008u /* expand inlined frames where debug info has them */

/* Which samples count: on-CPU samples whose time_ns is in [start_ns, end_ns);
 * wait samples whose wait overlaps it (see SessionWaitSample). Then the
 * thread must be in threads, its process in processes, and with a module
 * filter the stack must have a frame whose function key's module (after the
 * resolver, so an image inside the shared cache, not the cache) is in
 * modules. An empty list means all. Lists are sorted. The name search keeps
 * whole samples whose stack has a shown function whose name contains it
 * (frames hidden or collapsed away are not searched, plan 4.7). The caller owns the arrays;
 * builders copy them. */
typedef struct {
    uint64_t         start_ns;
    uint64_t         end_ns;        /* SESSION_TIME_OPEN: up to the present, keeps growing */
    uint32_t         mode;          /* QueryMode */
    uint32_t         flags;         /* QueryFlags */
    const uint32_t  *threads;       /* thread indices */
    const uint32_t  *processes;     /* process indices */
    const SymModule *modules;       /* SymModule ids (images, also inside the shared cache) */
    const char      *search;        /* not NUL-terminated; NULL for none */
    uint32_t         thread_count;
    uint32_t         process_count;
    uint32_t         module_count;
    uint32_t         search_len;
} SessionQuery;

/* -------------------------------------------------- aggregate results */

/* What a frame is grouped by (plan 4.8 "Function identity"). Comparable with
 * memcmp across results: pointers are interned by the Symbols instance and
 * live as long as it; unused fields are zero. */

/* AggFuncFlags */
#define AGG_FUNC_PROVISIONAL 0x0001u /* not resolved yet: module is the module asked
                                        (a cache region while the cache is pending),
                                        start the frame's own offset; regroup when the
                                        symbol generation changes */
#define AGG_FUNC_NO_MODULE   0x0002u /* no module: module 0, start is the raw address */
#define AGG_FUNC_INLINED     0x0004u /* inlined: (module, inl_name, inl_file, inl_line), start 0 */
#define AGG_FUNC_PROCESS     0x0008u /* a process level node: start is the process index */
#define AGG_FUNC_TRUNCATED   0x0010u /* the "[truncated]" pseudo frame */

typedef struct {
    uint64_t    start;    /* real function: SymFrame.func_start (a folded stub:
                             resolve_import's SymRange.start) */
    const char *inl_name; /* AGG_FUNC_INLINED: SymFrame.name, else NULL */
    const char *inl_file; /* AGG_FUNC_INLINED: SymFrame.decl_file, else NULL */
    SymModule   module;   /* SymLookup.module / SymRange.module (the image inside a
                             shared cache), a folded stub's SymRange.module */
    uint32_t    inl_line; /* AGG_FUNC_INLINED: SymFrame.decl_line */
    uint32_t    flags;    /* AggFuncFlags */
    uint32_t    reserved;
} AggFuncKey;

/* AggResolveFlags */
#define AGG_RESOLVE_RETURN  0x0001u /* a return address: SYM_LOOKUP_RETURN_ADDRESS */
#define AGG_RESOLVE_INLINED 0x0002u /* add inlined frames */
#define AGG_RESOLVE_STUBS   0x0004u /* fold a stub into its target when known */

/* One frame of one sample, as a builder hands it to the resolver. */
typedef struct {
    uint64_t  offset;   /* address - SessionModule.base (from the cache base for a region) */
    uint64_t  time_ns;  /* the sample's time */
    SymModule module;   /* SessionModule.sym */
    uint32_t  process;  /* process index of the sample */
} AggFrameRef;

/* How builders turn a frame into function keys, without blocking. Backed by
 * symbols.h in the product, by a table in tests. Any thread.
 *
 * Stub folding (AGG_RESOLVE_STUBS) needs SymbolsOps.resolve_import with the
 * images mapped in the sample's process at its time, in load order. Readers
 * get that list from Session.modules: the entries of that process with
 * load_ns <= time_ns < unload_ns, in index order, which is the order of the
 * module events, which backends send in dyld load order (plan 4.6). Flat and
 * weak lookups are best effort: a cache region stands at the position of its
 * first image, so how cache images interleave with the app's own frameworks
 * is not known. The resolver's ctx holds the Session for this. It caches
 * answers (and image lists) per (process, map version at the sample's time,
 * stub image, func_start), dropping the cache when the symbol generation
 * advances. The version is session_map_version(process, frame->time_ns), not
 * the process's latest one, so samples from before and after a dlclose or an
 * exec never share an entry. It is read (an acquire of the change count)
 * before Session.modules is scanned, so a list is never cached under a
 * version older than the map it was built from. */
typedef struct {
    void *ctx;
    /* Keys for one frame, outermost first: the real function, then inlined
     * ones inward. 1..max of them; when nothing is known yet, one
     * AGG_FUNC_PROVISIONAL key. */
    uint32_t (*frames)(void *ctx, const AggFrameRef *frame, uint32_t flags,
                       AggFuncKey *out, uint32_t max);
    /* True for a system library: SYM_MODULE_SYSTEM, or any key whose module is a
     * cache region (SYM_MODULE_CACHE_REGION: pending, so provisional). */
    bool (*is_system)(void *ctx, SymModule module);
    /* Whether the function's name contains text. NULL: all match. Never called
     * for process, truncated or no-module keys. A key with reserved != 0 has no
     * name (SYM_NO_FUNC): the fallback text is tested. A pending stub's own key
     * is AGG_FUNC_PROVISIONAL too. */
    bool (*name_matches)(void *ctx, const AggFuncKey *key, const char *text, uint32_t len);
    /* SymbolsOps.generation. */
    uint64_t (*generation)(void *ctx);
    /* Whether the caller of a leaf frame (a sampled pc, frame->offset not a
     * return address) is only in the link register (plan 5.4.1):
     * SymbolsOps.leaf_state says SYM_LEAF_LINK. False while the module is
     * pending; results rebuild when the generation advances. NULL: never
     * (no splice). Builders call it through agg_splice, never directly. */
    bool (*leaf_caller)(void *ctx, const AggFrameRef *leaf);
    /* The frame's offset from the header of the image its key names: for a
     * frame in a shared-cache region once the cache is read, the offset inside
     * the image (SymLookup.image_offset); otherwise frame->offset. flags:
     * AGG_RESOLVE_RETURN or 0, which image a return address belongs to; the
     * answer is as asked, not minus 1. Only AggSource calls it, and only for a
     * frame whose key module differs from frame->module. NULL: frame->offset. */
    uint64_t (*image_offset)(void *ctx, const AggFrameRef *frame, uint32_t flags);
} AggResolver;

/* The leaf-caller splice (plan 5.4.1, docs/research/leaf-unwind.md). Stacks
 * are stored as the frame-pointer walk gave them; every builder that walks a
 * sample's stack asks agg_splice whether to put the sample's link register
 * between the leaf and its parent, and if so descends [parent chain..., lr
 * (a return address: AGG_RESOLVE_RETURN), leaf]. The node tree is never
 * changed. The splice happens iff
 *   - lr != 0, and the leaf is a real frame with a module;
 *   - lr != the walk's frame 1 (the leaf's parent's address, when the parent is
 *     a frame and not the root or [truncated]). This is part of the rule: the
 *     sin/cos kernels of libsystem_m have no frame of their own and run in
 *     sin's, with lr == frame 1; splicing there would add the caller twice;
 *   - AggResolver.leaf_caller says the leaf's caller is only in lr (frameless
 *     function or stub, prologue before the frame is set, epilogue after it is
 *     torn down); a pending module answers no until it is read;
 *   - lr is not in the leaf's own function (the real function keys of the
 *     leaf and of lr, looked up as a return address, differ): after a call
 *     returns, lr points into the sampled function itself.
 * A one-frame stack (parent is the root) is spliced under the same rules.
 * lr's module is the one mapped at lr in the sample's process at its time
 * (the session_module_find rule over session_modules_at), cached per
 * (process, map version). A map of more than AGG_SPLICE_MODULES modules gives
 * no splice (remembered for that version, so it is not rescanned per sample). */
#define AGG_SPLICE_MODULES 8192u

typedef struct {
    uint32_t *mods;    /* AGG_SPLICE_MODULES module indices, from the builder's arena */
    uint32_t  n;
    uint32_t  process; /* the cached list's process, SESSION_NONE: none cached */
    uint32_t  version; /* and map version */
    uint32_t  overflow; /* the cached map has more than AGG_SPLICE_MODULES modules */
} AggSplice;

/* False when the arena cannot hold the scratch list. */
bool agg_splice_init(AggSplice *sp, Arena *a);

/* True when lr is to be put between the sample's leaf node and its parent;
 * *out is then lr as a frame: module = SessionModule.sym and offset = lr -
 * base, or module 0 and offset = lr itself when no module maps lr. process
 * and time_ns are the sample's (time_ns below snap->time_ns). One AggSplice
 * per builder (not thread-safe). */
bool agg_splice(AggSplice *sp, const Session *s, const SessionSnapshot *snap, const AggResolver *r,
                uint32_t leaf, uint64_t lr, uint64_t time_ns, AggFrameRef *out);

/* Cooperative cancel: the UI bumps *latest whenever the query changes. */
typedef struct {
    const uint64_t *latest;
    uint64_t        serial;
} AggCancel;

static inline bool agg_cancelled(const AggCancel *c)
{ return c && atomic_load_acquire_u64(c->latest) != c->serial; }

typedef enum {
    AGG_DONE      = 0,
    AGG_CANCELLED = 1,
    AGG_NO_SPACE  = 2
} AggStatus;

/* First member of every result. The result struct itself is the first push
 * of its own arena, so release copies the Arena out before releasing it. */
typedef struct {
    Arena           arena;        /* everything the result holds, itself included */
    SessionQuery    query;        /* lists and search copied into arena */
    uint64_t        serial;       /* query serial it was built for */
    uint64_t        symbols_generation; /* resolver generation at the start of the build */
    SessionSnapshot folded;       /* data folded in so far */
} AggHeader;

/* Arena reserve of one result. */
#define AGG_ARENA_RESERVE ((size_t)16 << 30)

/* Handover from a worker to the UI thread, one slot per result kind. */
typedef struct { void *pending; } AggSlot;

/* Worker: offer a finished result. Returns one the UI never took (stale), for
 * the worker to release, or NULL. */
static inline void *agg_slot_offer(AggSlot *slot, void *result)
{ return atomic_exchange_ptr(&slot->pending, result); }
/* UI thread, at the start of a frame: the newest offered result, or NULL. */
static inline void *agg_slot_take(AggSlot *slot)
{ return atomic_exchange_ptr(&slot->pending, NULL); }

/* -- profile: call tree, functions, caller/callee, flame graph (T2d) -- */

/* Node of a top-down or bottom-up tree. Siblings in creation order; views
 * sort. */
typedef struct {
    uint64_t total_ns;      /* weight of the samples through this node */
    uint64_t self_ns;       /* weight of the samples ending here */
    uint32_t total_samples;
    uint32_t self_samples;
    uint32_t func;          /* index into functions; SESSION_NONE at the root */
    uint32_t parent;        /* SESSION_NONE at the root */
    uint32_t first_child;   /* SESSION_NONE terminated */
    uint32_t next_sibling;
    uint32_t depth;         /* root 0 */
    uint32_t reserved;
} AggTreeNode;

typedef struct {
    AggFuncKey key;
    uint64_t self_ns;
    uint64_t total_ns;      /* a sample counts once even when the function recurses */
    uint32_t self_samples;
    uint32_t total_samples;
    uint32_t first_caller;  /* AggEdge with callee == this, via next_same_callee */
    uint32_t first_callee;  /* AggEdge with caller == this, via next_same_caller */
    uint32_t inverted_node; /* this function's node under the inverted root; SESSION_NONE
                               when it has no self time. The Functions view then
                               expands it through its caller edges, one level per step */
    uint32_t reserved;
} AggFunction;

/* One caller-to-callee pair, all contexts merged. A sample counts once per
 * pair even under recursion. */
typedef struct {
    uint64_t ns;
    uint32_t samples;
    uint32_t caller;        /* function index */
    uint32_t callee;
    uint32_t next_same_caller;
    uint32_t next_same_callee;
    uint32_t reserved;
} AggEdge;

/* tree[0] is the root; its children are one AGG_FUNC_PROCESS node per process,
 * under which the frames go outermost first. inverted[0] is the root of the
 * bottom-up tree: its children are leaf functions, their children callers. */
typedef struct {
    AggHeader h;
    SegArray  functions;    /* AggFunction */
    SegArray  edges;        /* AggEdge */
    SegArray  tree;         /* AggTreeNode, top-down */
    SegArray  inverted;     /* AggTreeNode, bottom-up */
    void     *index;        /* builder-private lookups, in h.arena */
} AggProfile;

/* -- waits table (T2e) -- */

/* Who ended the waits of one row. thread SESSION_NONE with process
 * SESSION_NONE: unknown waker. thread SESSION_NONE with a process: a wake-up
 * whose tid is unknown but whose pid is known. Interrupt wake-ups are counted
 * in the row, not here. */
typedef struct {
    uint64_t total_ns;
    uint32_t thread;
    uint32_t process;
    uint32_t count;
    uint32_t next;          /* next AggWaker of the same row, SESSION_NONE terminated */
} AggWaker;

/* One wait stack: a leaf of the result's own top-down tree. Times are the
 * overlap with the query range. */
typedef struct {
    uint64_t total_ns;
    uint64_t max_ns;
    uint32_t count;              /* waits, SAMPLE_WAIT_UNKNOWN included */
    uint32_t unknown_duration;   /* of which SAMPLE_WAIT_UNKNOWN */
    uint32_t node;               /* leaf in tree */
    uint32_t first_waker;        /* AggWaker list */
    uint32_t interrupt_wakeups;  /* WAKEUP_IN_INTERRUPT: no thread blamed */
    uint32_t no_wakeup;          /* no wake-up found for the wait */
} AggWaitRow;

/* rows are in order of first appearance, not ranked: the Waits view sorts by
 * total_ns. */
typedef struct {
    AggHeader h;               /* h.query.mode is QUERY_WAITING */
    SegArray  functions;       /* AggFunction; only key is meaningful */
    SegArray  tree;            /* AggTreeNode */
    SegArray  rows;            /* AggWaitRow */
    SegArray  wakers;          /* AggWaker */
    void     *index;
} AggWaits;

/* -- flame chart (T2e) -- */

/* One function call inferred from consecutive samples of one thread. On-CPU:
 * from its first sample to its last plus one period. Waiting: the wait
 * intervals, clipped to the query range. A span still open is extended by
 * later folds. Appended in order of opening; the view sorts by thread, depth,
 * start (cui_flame_sort). */
typedef struct {
    uint64_t   start_ns;
    uint64_t   end_ns;
    AggFuncKey key;
    uint32_t   thread;
    uint16_t   depth;          /* 0 outermost frame */
    uint16_t   reserved;
} AggChartSpan;

typedef struct {
    AggHeader h;
    SegArray  spans;           /* AggChartSpan */
    void     *index;
} AggChart;

/* -- timeline lanes and CPU usage (T2e) -- */

#define AGG_LANE_MIXED 4u      /* a span shorter than a pixel merged with others */

/* MIXED spans give the share of each state in 1/65535 units. */
typedef struct {
    uint64_t start_ns;
    uint64_t end_ns;
    uint16_t state;            /* SessionThreadState or AGG_LANE_MIXED */
    uint16_t running;
    uint16_t waiting;
    uint16_t preempted;
} AggLaneSpan;

/* One thread; lanes are sorted by process, then thread creation. */
typedef struct {
    uint64_t running_ns;       /* within the window */
    uint64_t waiting_ns;
    uint64_t preempted_ns;
    uint32_t thread;
    uint32_t process;
    uint32_t first_span;       /* index into spans */
    uint32_t span_count;       /* at most about 2 per pixel column */
} AggLane;

/* CPUs in use (sum of RUNNING time of the lanes' threads / bucket_ns). */
typedef struct {
    uint64_t start_ns;
    uint64_t bucket_ns;
    float   *cores;            /* count values, in the result's arena */
    uint32_t count;
    uint32_t reserved;
} AggCpuSeries;

/* For a window and pixel width. Uses the query's thread and process lists
 * only; the query's time range is the selection drawn on top. Rebuilt when
 * the window or width changes. */
typedef struct {
    AggHeader    h;
    uint64_t     start_ns;
    uint64_t     end_ns;
    uint32_t     width_px;
    uint32_t     reserved;
    SegArray     lanes;        /* AggLane */
    SegArray     spans;        /* AggLaneSpan */
    AggCpuSeries cpu;          /* width_px buckets */
} AggTimeline;

/* -- source lines of one function (T4l, src/session/aggregate_source.c) -- */

/* One address of the function. offset is from the header of func.module (the
 * image inside a shared cache) and is pc-like: a return address is stored
 * minus 1, so every hit is looked up without SYM_LOOKUP_RETURN_ADDRESS and
 * lands on the line of its call. total: samples with this address in a frame
 * that shows the function, once per sample; self: samples whose innermost
 * shown key is the function, at the frame holding it. */
typedef struct {
    uint64_t offset;
    uint64_t self_ns;
    uint64_t total_ns;
    uint32_t self_samples;
    uint32_t total_samples;
} AggAddrHit;

/* The function's own totals equal its AggFunction self and total in an
 * AggProfile of the same query (a sample counts once). The hits' self sums to
 * self_ns except for time in a folded stub (QUERY_FOLD_STUBS), which is not the
 * function's code and has no hit. Hits are in order of first credit. */
typedef struct {
    AggHeader  h;
    AggFuncKey func;
    SegArray   hits;           /* AggAddrHit */
    uint64_t   self_ns;
    uint64_t   total_ns;
    uint32_t   self_samples;
    uint32_t   total_samples;
    void      *index;
} AggSource;

/* Builders. create makes a result in a new arena of AGG_ARENA_RESERVE (NULL
 * when it cannot be reserved) and copies the query; fold adds every sample of
 * the query from h.folded up to upto (a full build is create then one fold;
 * incremental folding, T2g, calls fold again with a newer snapshot); release
 * copies h.arena out, then releases it. Each result is used by one thread at
 * a time, under the rules at the top of this file.
 *
 * Where a fold stops. Both sample tables are in time order. A fold stops at
 * the first cpu sample, and at the first wait sample, with time_ns >=
 * upto->time_ns (or at upto's count), and records those indices in
 * h.folded.cpu_samples and h.folded.wait_samples, not upto's counts, so the
 * next fold starts at the samples this one skipped. Wake-ups the same way.
 * h.folded.time_ns is upto->time_ns.
 *
 * Folding never ends for a capture that is running, even for a closed range:
 * a wait that ends later can still overlap a past range (the overlap rule),
 * so every fold scans the new wait samples whatever the range. On-CPU samples
 * past a closed range's end_ns add nothing. */
AggProfile *agg_profile_create(const SessionQuery *q, uint64_t serial);
AggStatus   agg_profile_fold(AggProfile *p, const Session *s, const SessionSnapshot *upto,
                             const AggResolver *r, const AggCancel *c);
void        agg_profile_release(AggProfile *p);

AggWaits   *agg_waits_create(const SessionQuery *q, uint64_t serial);
AggStatus   agg_waits_fold(AggWaits *w, const Session *s, const SessionSnapshot *upto,
                           const AggResolver *r, const AggCancel *c);
void        agg_waits_release(AggWaits *w);

AggChart   *agg_chart_create(const SessionQuery *q, uint64_t serial);
AggStatus   agg_chart_fold(AggChart *ch, const Session *s, const SessionSnapshot *upto,
                           const AggResolver *r, const AggCancel *c);
void        agg_chart_release(AggChart *ch);

AggSource  *agg_source_create(const SessionQuery *q, uint64_t serial, const AggFuncKey *func);
AggStatus   agg_source_fold(AggSource *src, const Session *s, const SessionSnapshot *upto,
                            const AggResolver *r, const AggCancel *c);
void        agg_source_release(AggSource *src);

/* NULL when the arena cannot be reserved; *status says whether it finished. */
AggTimeline *agg_timeline_build(const Session *s, const SessionSnapshot *at,
                                const SessionQuery *q, uint64_t serial, uint64_t start_ns,
                                uint64_t end_ns, uint32_t width_px, const AggCancel *c,
                                AggStatus *status);
void         agg_timeline_release(AggTimeline *t);

/* ------------------------------------------------------ layout checks */

SESSION_STATIC_ASSERT(string,      sizeof(SessionString) == 16);
SESSION_STATIC_ASSERT(process,     sizeof(SessionProcess) == 48 + sizeof(SegArray));
SESSION_STATIC_ASSERT(map_change,  sizeof(SessionMapChange) == 8);
SESSION_STATIC_ASSERT(transition,  sizeof(SessionTransition) == 16);
SESSION_STATIC_ASSERT(thread,      sizeof(SessionThread) % 8 == 0);
SESSION_STATIC_ASSERT(module,      sizeof(SessionModule) == 48);
SESSION_STATIC_ASSERT(node,        sizeof(SessionNode) == 24);
SESSION_STATIC_ASSERT(cpu_sample,  sizeof(SessionCpuSample) == 24);
SESSION_STATIC_ASSERT(wait_sample, sizeof(SessionWaitSample) == 40);
SESSION_STATIC_ASSERT(wait_block,  sizeof(SessionWaitBlock) == 8);
SESSION_STATIC_ASSERT(wakeup,      sizeof(SessionWakeup) == 32);
SESSION_STATIC_ASSERT(mark,        sizeof(SessionMark) == 16);
SESSION_STATIC_ASSERT(lost,        sizeof(SessionLost) == 24);
SESSION_STATIC_ASSERT(message,     sizeof(SessionMessage) == 16);
SESSION_STATIC_ASSERT(func_key,    sizeof(AggFuncKey) == 40);
SESSION_STATIC_ASSERT(tree_node,   sizeof(AggTreeNode) == 48);
SESSION_STATIC_ASSERT(function,    sizeof(AggFunction) == 80);
SESSION_STATIC_ASSERT(edge,        sizeof(AggEdge) == 32);
SESSION_STATIC_ASSERT(waker,       sizeof(AggWaker) == 24);
SESSION_STATIC_ASSERT(wait_row,    sizeof(AggWaitRow) == 40);
SESSION_STATIC_ASSERT(chart_span,  sizeof(AggChartSpan) == 64);
SESSION_STATIC_ASSERT(lane_span,   sizeof(AggLaneSpan) == 24);
SESSION_STATIC_ASSERT(lane,        sizeof(AggLane) == 40);
SESSION_STATIC_ASSERT(addr_hit,    sizeof(AggAddrHit) == 32);

#endif
