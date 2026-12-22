/* ETW records to stream events (events.h). Part 1: order, samples, switches,
 * wake-ups, pause. Part 2: the pending start and the attach seed,
 * process and thread lifecycle, thread names, images, followed children,
 * WoW64 children, EVENT_LOST from the session counters. See decode.h for the
 * contract and the rules.
 *
 * Layouts (etw_types.h, from the MOF classes and the W1 spike,
 * tools/spike/etw_report.c, which this follows):
 * - PerfInfo/SampledProfile v2: ThreadId @8. The record's CPU is the sampled one.
 * - StackWalk/Stack v2: EventTimeStamp @0, StackThread @12, frames leaf first
 *   from @16. Pairs with its event by (EventTimeStamp, thread); a kernel-mode
 *   event gets a kernel-only part first and the user part later.
 * - Thread/CSwitch v5 (24 bytes read): NewThreadId @0, OldThreadId @4,
 *   OldThreadState @14; logged on the CPU that switched. Its StackWalk is the
 *   incoming thread's.
 * - Thread/ReadyThread v2: TThreadId @0, Flag @6. Header thread id is
 *   0xFFFFFFFF: the waker is the CPU's running thread (from CSwitch).
 * - Thread/Start, DCStart, End v3: ProcessId @0, TThreadId @4, UTF-16 name @72.
 * - Thread/SetName v2: ProcessId @0, ThreadId @4, UTF-16 name @8.
 * - Process/Start, End, DCStart v4: ProcessId @8, ParentId @12, ExitStatus
 *   @20, Flags @32 (0x2 WoW64).
 * - Image/Load, UnLoad, DCStart v3: ImageBase @0, ImageSize @8, ProcessId
 *   @16, TimeDateStamp @24, UTF-16 NT path @56.
 * - EventTrace/RDComplete (opcode 8): the start rundown is over.
 *
 * Pending start. Until the target pid is known and the first RDComplete came
 * (or a bound hit), every record is copied raw into a list in its own arena
 * (d->keep) and nothing is decoded. resolve() then marks the DCStarts a live
 * record came before (dedup), takes in the rest (tables, and the attach seed
 * for the target), and decodes the kept records in order, DCStarts skipped,
 * each at its own time, as if it had just been fed.
 *
 * Output path. Every record the decoder makes goes through a byte ring (the
 * hold buffer, cfg.hold_bytes) while a sample at its head waits for its
 * stack; with nothing held a record goes straight out. Inserted records
 * (etw_decode_insert) wait in a second ring until the records decoded before
 * their time are out. The last step (emit_out) applies pause, merges
 * adjacent LOST_STACK records and keeps time_ns nondecreasing. */
#include "capture/windows/decode.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "base/arena.h"

#define ARENA_RESERVE  ((size_t)64 << 20)
#define BUCKETS        (1u << 14)           /* thread hash chains, power of two */
#define PROC_BUCKETS   1024u
#define CPUS_MAX       65536u               /* EtwRecord.cpu is a u16 */
#define SAMPLE_MAX     (sizeof(EventSample) + STACK_FRAMES_MAX * sizeof(uint64_t))
#define EXEC_MAX       RECORD_PAD(sizeof(EventProcessExec) + PATH_LEN_MAX)
#define MODULE_MAX     RECORD_PAD(sizeof(EventModule) + PATH_LEN_MAX)
#define INSERT_CAP     ((uint32_t)1 << 20)  /* held inserts */
#define NONE           UINT32_MAX
#define TID_UNKNOWN    UINT32_MAX           /* cpu_tid: no CSwitch on that CPU yet */
#define MARK_BUCKETS   4096u                /* pending start: live records seen */

/* -------------------------------------------------------------- tables */

typedef struct DThread DThread;
struct DThread {
    DThread *next;     /* hash chain */
    uint32_t tid;
    uint32_t pid;      /* 0 unknown */
    uint64_t out_ns;   /* last switch-out, when has_out */
    uint32_t pend;     /* first held sample (ring offset), NONE */
    bool     has_out;
    bool     ended;    /* Thread/End seen */
};

typedef struct DProc DProc;
struct DProc {
    DProc   *next;
    uint32_t pid;
    uint32_t start;    /* hold-ring offset of its SLOT_PROC, NONE */
    uint8_t  traced;   /* the target or a followed child */
    uint8_t  child;    /* a followed child (counted in live_children) */
    uint8_t  exited;   /* Process/End decoded (traced processes) */
    uint8_t  live;     /* a Process/Start decoded and no Process/End since
                          (any process): set_target's fallback */
};

/* A record kept while the start is pending, its payload after it. */
typedef struct Kept Kept;
struct Kept {
    Kept     *next;
    EtwRecord rec;     /* rec.user points after this struct */
    uint64_t  ts;      /* after the step-back guard */
    uint32_t  dup;     /* a DCStart a live record came before: left out */
    uint32_t  reserved;
};

/* A live Start, End, Load or UnLoad seen among the kept records, or a live
 * Load or UnLoad of the attach target's image (d->img_seen). */
typedef struct Mark Mark;
struct Mark {
    Mark    *next;
    uint64_t a, b;     /* (provider << 32 | pid, tid or base) */
};

/* The mark (a, b) in a MARK_BUCKETS table; *found says whether it was there.
 * Without arena NULL when absent; with arena made when absent (NULL only
 * when out of memory). */
static Mark *mark_find(Mark **marks, uint64_t a, uint64_t b, bool *found, Arena *arena)
{
    uint32_t h = (uint32_t)((a * 0x9e3779b97f4a7c15ull ^ b * 0xc2b2ae3d27d4eb4full) >> 52) & (MARK_BUCKETS - 1);
    Mark *m = marks[h];
    while (m && (m->a != a || m->b != b)) m = m->next;
    *found = m != NULL;
    if (m || !arena) return m;
    if ((m = arena_push(arena, sizeof *m)) == NULL) return NULL;
    m->a = a;
    m->b = b;
    m->next = marks[h];
    marks[h] = m;
    return m;
}

/* ---------------------------------------------------------------- rings */

/* A FIFO of variable-size slots in one buffer. Occupied: [head, tail) or,
 * wrapped, [head, wrap_at) then [0, tail). */
typedef struct {
    uint8_t *buf;
    uint32_t cap, head, tail, wrap_at, n;
    bool     wrapped;
} Ring;

static uint32_t ring_alloc(Ring *r, uint32_t len)
{
    if (r->n == 0) {
        r->head = r->tail = 0;
        r->wrapped = false;
    }
    if (!r->wrapped) {
        if (r->cap - r->tail >= len) {
            uint32_t off = r->tail;
            r->tail += len;
            r->n++;
            return off;
        }
        if (r->head >= len) {
            r->wrap_at = r->tail;
            r->wrapped = true;
            r->tail = len;
            r->n++;
            return 0;
        }
        return NONE;
    }
    if (r->head - r->tail >= len) {
        uint32_t off = r->tail;
        r->tail += len;
        r->n++;
        return off;
    }
    return NONE;
}

static uint32_t ring_next(const Ring *r, uint32_t off, uint32_t len)
{
    uint32_t n = off + len;
    return r->wrapped && n == r->wrap_at ? 0 : n;
}

static void ring_pop(Ring *r, uint32_t len)
{
    r->head = ring_next(r, r->head, len);
    if (r->wrapped && r->head == 0) r->wrapped = false;
    if (--r->n == 0) r->head = r->tail = 0;
}

/* Hold ring slots. A pending slot is a sample waiting for its stack, sized
 * for STACK_FRAMES_MAX frames; a given-up one becomes a ready EVENT_LOST.
 *
 * A process slot (SLOT_PROC) is taken at the Process/Start of the launched
 * target or of a followed child and waits for its first two Image/Loads, the
 * exe and ntdll. The kernel maps both when it creates the process but logs
 * their Image/Load only as the first thread starts, after that thread's first
 * switch-in (seen: 1050.966 ms switch-in with an ntdll user frame, loads at
 * 1051.009 and 1051.067 in build/etw_1k.raw; the same in etw_10k.raw and
 * etw_ctrlc.raw), so sent live the first wait sample would precede the
 * modules its frames are in. The slot sends both loads at the Process/Start
 * time instead, preceded for a child by its EVENT_PROCESS_EXEC with the
 * first load's path. Given up (cfg.hold_ns, its Process/End, ...), it sends
 * what it has: a child's exec with an empty path if no load came. Its
 * records are packed one after another after the header. */
enum { SLOT_READY, SLOT_PENDING, SLOT_DEAD, SLOT_PROC };

#define PROC_LOADS 2u /* exe and ntdll */

typedef struct {
    uint32_t len;       /* whole slot, this header included, multiple of 8 */
    uint32_t state;
    uint64_t time_ns;   /* the record's time */
    uint64_t ts;        /* SLOT_PENDING: the event's raw timestamp, for pairing;
                           SLOT_PROC: 1 when an exec goes first (a child) */
    uint32_t tid;       /* SLOT_PENDING: its thread; SLOT_PROC: the pid */
    uint32_t pend_next; /* SLOT_PENDING: the thread's next held sample, NONE;
                           SLOT_PROC: image loads taken */
    uint32_t kernel;    /* SLOT_PENDING: a kernel-only part came */
    uint32_t packed;    /* bytes of records packed after the header (SLOT_PROC);
                           0: one record */
} Slot;

#define PROC_SLOT_MAX  (EXEC_MAX + PROC_LOADS * MODULE_MAX)

typedef struct {
    uint32_t len;       /* whole slot, multiple of 8 */
    uint32_t reserved;
    uint64_t time_ns;
} InsSlot;

/* Why a held sample was given up (EtwDecodeStats.lost_stacks_*). */
enum { GIVE_STREAM, GIVE_QUIET, GIVE_EXIT, GIVE_FULL, GIVE_FLUSH, GIVE_SKIPPED };

#define PAUSE_IV 64u /* pause intervals kept (inserted EVENT_CAPTURE_STATE pairs) */

struct EtwDecoder {
    EtwDecodeConfig cfg;
    EtwDeviceMap    devices;    /* cfg.devices points here */
    Arena           arena;
    EtwDecodeStats  stats;
    const EtwDecodeSink *sink;  /* of the call in progress */
    uint64_t        stream_ts;  /* highest raw ts fed */
    uint64_t        stream_ns;  /* the same in ns; 0 before the first record */
    uint64_t        last_ns;    /* time of the last emitted record */
    DThread       **buckets;
    DProc         **procs;
    uint32_t       *cpu_tid;    /* running thread per CPU, TID_UNKNOWN */
    Ring            hold;
    Ring            ins;
    bool            paused;     /* in output order, after a paused EVENT_CAPTURE_STATE */
    bool            flushed;
    bool            fed;        /* a record came since the last tick */
    bool            ticked;
    uint64_t        quiet_since;/* tick clock of the last tick that saw records */
    uint64_t        lost_count; /* LOST_STACK being merged, not yet sent */
    uint64_t        lost_ns;
    uint32_t        ended;      /* etw_decode_ended */
    bool            target_exited;
    bool            await_start; /* launch: set_target named cfg.pid, its
                                    Process/Start not decoded yet; until it
                                    is, records of that pid are a previous
                                    holder's */
    uint32_t        live_children; /* followed children not yet exited */
    Mark          **img_seen;   /* attach: live Load/UnLoad of the target's
                                   images, against late image DCStarts */
    /* pending start */
    bool            pending;    /* records are kept, not decoded */
    bool            rd_done;    /* the first RDComplete came */
    bool            keep_on;    /* keep arena initialised */
    Arena           keep;       /* kept records and marks; released at resolve */
    Kept           *kept_first, *kept_last;
    uint64_t        kept_bytes;
    uint64_t        pending_from_ns; /* stream time of the first kept record */
    /* session counters already reported (etw_decode_counters) */
    uint64_t        events_lost, rt_buffers_lost, log_buffers_lost;
    /* pause by timestamp: (from, to] in ns of the inserted paused and
     * running EVENT_CAPTURE_STATE records; a sample whose own time falls in
     * one is not held at all (ETW keeps sampling while paused, and with stack
     * walks off its stack never comes) */
    uint64_t        pause_from[PAUSE_IV], pause_to[PAUSE_IV];
    uint32_t        npause;
    bool            pause_open;
    /* step-back guard hits reach the stream: one EVENT_LOST per tick */
    bool            step_loss_due;  /* a record came out of time order */
    bool            step_loss_sent; /* this tick's record went out */
};

static bool slot_waits(uint32_t state)
{
    return state == SLOT_PENDING || state == SLOT_PROC;
}

static uint64_t to_ns(const EtwDecoder *d, uint64_t ticks)
{
    return etw_qpc_to_ns(ticks, d->cfg.qpc_freq);
}

static DThread *thread_find(EtwDecoder *d, uint32_t tid, bool create)
{
    if (tid == 0 || tid == ETW_ID_NONE) return NULL;
    DThread **b = &d->buckets[(tid * 0x9e3779b1u) >> 18 & (BUCKETS - 1)];
    for (DThread *t = *b; t; t = t->next)
        if (t->tid == tid) return t;
    if (!create) return NULL;
    DThread *t = arena_push(&d->arena, sizeof *t);
    if (!t) return NULL; /* out of address space: the thread stays unknown */
    memset(t, 0, sizeof *t);
    t->tid = tid;
    t->pend = NONE;
    t->next = *b;
    *b = t;
    return t;
}

static DProc *proc_get(const EtwDecoder *d, uint32_t pid)
{
    for (DProc *p = d->procs[(pid * 0x9e3779b1u) >> 22 & (PROC_BUCKETS - 1)]; p; p = p->next)
        if (p->pid == pid) return p;
    return NULL;
}

static DProc *proc_make(EtwDecoder *d, uint32_t pid)
{
    DProc *p = proc_get(d, pid);
    if (p || pid == 0 || pid == ETW_ID_NONE) return p;
    p = arena_push(&d->arena, sizeof *p);
    if (!p) return NULL;
    memset(p, 0, sizeof *p);
    p->pid = pid;
    p->start = NONE;
    DProc **b = &d->procs[(pid * 0x9e3779b1u) >> 22 & (PROC_BUCKETS - 1)];
    p->next = *b;
    *b = p;
    return p;
}

/* A thread whose samples, switches and wake-ups are forwarded. */
static bool is_traced(const EtwDecoder *d, const DThread *t)
{
    if (!t || !t->pid) return false;
    const DProc *p = proc_get(d, t->pid);
    return p && p->traced;
}

/* --------------------------------------------------------------- output */

static uint64_t rec_time(const RecordHeader *rec)
{
    uint64_t t;
    memcpy(&t, (const uint8_t *)rec + sizeof(RecordHeader), 8);
    return t;
}

static void sink_out(EtwDecoder *d, RecordHeader *rec)
{
    uint64_t t = rec_time(rec);
    if (t < d->last_ns) {
        /* only an insert released early (backstop, flush, full) gets here */
        d->stats.emit_steps_back++;
        if (d->last_ns - t > d->stats.max_emit_step_back_ns) d->stats.max_emit_step_back_ns = d->last_ns - t;
        t = d->last_ns;
        memcpy((uint8_t *)rec + sizeof(RecordHeader), &t, 8);
    }
    d->last_ns = t;
    d->stats.emitted++;
    d->sink->emit(d->sink->ctx, rec);
}

/* Sends the merged LOST_STACK record, if any. */
static void lost_flush(EtwDecoder *d)
{
    if (!d->lost_count) return;
    EventLost l;
    memset(&l, 0, sizeof l);
    l.h.size = sizeof l;
    l.h.type = EVENT_LOST;
    l.time_ns = d->lost_ns;
    l.count = d->lost_count;
    l.cpu = UINT32_MAX;
    l.flags = LOST_STACK | LOST_COUNT_KNOWN;
    d->lost_count = 0;
    sink_out(d, &l.h);
}

static bool is_lost_stack(const RecordHeader *rec)
{
    if (rec->type != EVENT_LOST || rec->size < sizeof(EventLost)) return false;
    const EventLost *l = (const EventLost *)(const void *)rec;
    return (l->flags & LOST_STACK) != 0;
}

/* The last step of every record: pause, LOST_STACK merging, order. */
static void emit_out(EtwDecoder *d, RecordHeader *rec)
{
    uint16_t type = rec->type;
    bool lost_stack = is_lost_stack(rec);
    if (d->paused && (type == EVENT_SAMPLE || type == EVENT_CONTEXT_SWITCH || type == EVENT_WAKEUP || lost_stack)) {
        /* By output order: decoded before its pause was known (ETW delivers up
         * to FlushTimer late), or its time raised by the step-back guard.
         * Counted, so a drop of a record timed before the pause shows. */
        if (!lost_stack) d->stats.paused_by_order++;
        else d->stats.lost_stacks_paused += ((const EventLost *)(const void *)rec)->count;
        return;
    }
    if (lost_stack) {
        const EventLost *l = (const EventLost *)(const void *)rec;
        if (!d->lost_count) d->lost_ns = l->time_ns;
        d->lost_count += l->count;
        return;
    }
    lost_flush(d);
    if (type == EVENT_CAPTURE_STATE && rec->size >= sizeof(EventCaptureState)) {
        const EventCaptureState *s = (const EventCaptureState *)(const void *)rec;
        d->paused = s->state == CAPTURE_PAUSED;
    } else if (type == EVENT_CAPTURE_STARTED) {
        d->paused = false;
    }
    sink_out(d, rec);
}

static InsSlot *ins_at(EtwDecoder *d, uint32_t off)
{
    return (InsSlot *)(void *)(d->ins.buf + off);
}

/* Sends held inserts in arrival order while their time is below limit, or
 * all of them with force. */
static void inserts_out(EtwDecoder *d, uint64_t limit, bool force)
{
    if (d->pending && !force) return; /* the kept records come before them */
    while (d->ins.n) {
        InsSlot *s = ins_at(d, d->ins.head);
        if (!force && s->time_ns >= limit) return;
        if (s->time_ns >= d->stream_ns && !d->flushed) d->stats.inserts_forced++;
        uint32_t len = s->len;
        emit_out(d, (RecordHeader *)(void *)(s + 1));
        ring_pop(&d->ins, len);
    }
}

static Slot *slot_at(EtwDecoder *d, uint32_t off)
{
    return (Slot *)(void *)(d->hold.buf + off);
}

static RecordHeader *slot_rec(Slot *s)
{
    return (RecordHeader *)(void *)(s + 1);
}

/* Sends what the hold ring can send: ready records from its head up to the
 * first held sample, with each insert placed by time. With nothing held,
 * inserts whose time stream time has passed go too. */
static void drain(EtwDecoder *d)
{
    while (d->hold.n) {
        Slot *s = slot_at(d, d->hold.head);
        if (slot_waits(s->state)) {
            inserts_out(d, s->time_ns, false);
            return;
        }
        uint32_t len = s->len;
        if (s->state == SLOT_READY) {
            inserts_out(d, s->time_ns, false);
            if (!s->packed) {
                emit_out(d, slot_rec(s));
            } else {
                for (uint32_t at = 0; at < s->packed;) {
                    RecordHeader *r = (RecordHeader *)(void *)((uint8_t *)slot_rec(s) + at);
                    at += r->size;
                    emit_out(d, r);
                }
            }
        }
        ring_pop(&d->hold, len);
    }
    inserts_out(d, d->stream_ns, false);
}

static void pend_unlink(EtwDecoder *d, Slot *s, uint32_t off)
{
    DThread *t = thread_find(d, s->tid, false);
    if (!t) return;
    for (uint32_t *p = &t->pend; *p != NONE; p = &slot_at(d, *p)->pend_next) {
        if (*p == off) {
            *p = s->pend_next;
            return;
        }
    }
}

/* A held sample is not sent: an EVENT_LOST LOST_STACK takes its place
 * (merged with its neighbours in emit_out). */
static void give_up(EtwDecoder *d, uint32_t off, int why)
{
    Slot *s = slot_at(d, off);
    if (s->state == SLOT_PROC) {
        /* the loads did not all come in time: what is there goes; a child's
         * exec without any load goes with an empty path */
        DProc *p = proc_get(d, s->tid);
        if (p && p->start == off) p->start = NONE;
        /* fewer than PROC_LOADS came: the rest go live, after the first
         * thread's first wait sample */
        d->stats.proc_loads_short++;
        switch (why) {
        case GIVE_STREAM: d->stats.proc_loads_short_stream++; break;
        case GIVE_QUIET:  d->stats.proc_loads_short_quiet++; break;
        case GIVE_EXIT:   d->stats.proc_loads_short_exit++; break;
        case GIVE_FULL:   d->stats.proc_loads_short_full++; break;
        default:          d->stats.proc_loads_short_flush++; break;
        }
        if (s->ts && !s->pend_next) {
            EventProcessExec *x = (EventProcessExec *)(void *)slot_rec(s);
            memset(x, 0, sizeof *x);
            x->h.size = sizeof *x;
            x->h.type = EVENT_PROCESS_EXEC;
            x->time_ns = s->time_ns;
            x->pid = s->tid;
            s->packed = sizeof *x;
            d->stats.execs_no_path++;
        }
        s->state = s->packed ? SLOT_READY : SLOT_DEAD;
        return;
    }
    if (s->state != SLOT_PENDING) return;
    pend_unlink(d, s, off);
    /* the kind before the record becomes the loss (the selftest's rate
     * claim counts on-CPU samples only) */
    const EventSample *given = (const EventSample *)(const void *)slot_rec(s);
    if (given->h.type == EVENT_SAMPLE && given->kind == SAMPLE_ON_CPU) d->stats.lost_stacks_on_cpu++;
    EventLost *l = (EventLost *)(void *)slot_rec(s);
    memset(l, 0, sizeof *l);
    l->h.size = sizeof *l;
    l->h.type = EVENT_LOST;
    l->time_ns = s->time_ns;
    l->count = 1;
    l->cpu = UINT32_MAX;
    l->flags = LOST_STACK | LOST_COUNT_KNOWN;
    s->state = SLOT_READY;
    d->stats.lost_stacks++;
    switch (why) {
    case GIVE_STREAM: d->stats.lost_stacks_stream++; break;
    case GIVE_QUIET:  d->stats.lost_stacks_quiet++; break;
    case GIVE_EXIT:   d->stats.lost_stacks_exit++; break;
    case GIVE_FULL:   d->stats.lost_stacks_full++; break;
    case GIVE_SKIPPED: d->stats.lost_stacks_skipped++; break;
    default:          d->stats.lost_stacks_flush++; break;
    }
}

static void give_up_all(EtwDecoder *d, int why)
{
    uint32_t off = d->hold.head;
    for (uint32_t i = 0; i < d->hold.n; i++) {
        Slot *s = slot_at(d, off);
        give_up(d, off, why);
        off = ring_next(&d->hold, off, s->len);
    }
    drain(d);
}

/* A slot of len bytes (header included) at the hold ring's tail; when the
 * ring is full the oldest held sample is given up. NONE when it cannot fit
 * an empty ring (create sizes the ring so that never happens). */
static uint32_t hold_alloc(EtwDecoder *d, uint32_t len)
{
    for (;;) {
        uint32_t off = ring_alloc(&d->hold, len);
        if (off != NONE) return off;
        if (!d->hold.n) return NONE;
        give_up(d, d->hold.head, GIVE_FULL);
        drain(d);
    }
}

/* A whole record the decoder made: straight out when nothing is held. */
static void out_record(EtwDecoder *d, const RecordHeader *rec)
{
    uint64_t t = rec_time(rec);
    if (!d->hold.n) {
        inserts_out(d, t, false);
        emit_out(d, (RecordHeader *)rec);
        return;
    }
    uint32_t len = (uint32_t)sizeof(Slot) + rec->size;
    uint32_t off = hold_alloc(d, len);
    if (off == NONE) return;
    Slot *s = slot_at(d, off);
    memset(s, 0, sizeof *s);
    s->len = len;
    s->state = SLOT_READY;
    s->time_ns = t;
    memcpy(slot_rec(s), rec, rec->size);
    if (d->hold.n == 1) drain(d); /* the full ring emptied while making room */
}

static bool in_pause(const EtwDecoder *d, uint64_t t)
{
    for (uint32_t i = d->npause; i-- > 0;)
        if (t > d->pause_from[i] && t <= d->pause_to[i]) return true; /* as output order places marks */

    return false;
}

/* A sample that waits for its stack, at the hold ring's tail. One timed in a
 * pause (its own timestamp) is dropped here and counted (samples_paused,
 * waits_paused). */
static void hold_sample(EtwDecoder *d, DThread *t, uint64_t time_ns, uint64_t ts, uint16_t kind,
                        uint16_t flags, uint64_t wait_ns, uint32_t cpu)
{
    if (d->npause && in_pause(d, to_ns(d, ts))) {
        if (kind == SAMPLE_WAIT) d->stats.waits_paused++;
        else d->stats.samples_paused++;
        return;
    }
    uint32_t len = (uint32_t)(sizeof(Slot) + SAMPLE_MAX);
    uint32_t off = hold_alloc(d, len);
    if (off == NONE) return;
    Slot *s = slot_at(d, off);
    memset(s, 0, sizeof *s);
    s->len = len;
    s->state = SLOT_PENDING;
    s->time_ns = time_ns;
    s->ts = ts;
    s->tid = t->tid;
    s->pend_next = NONE;
    EventSample *e = (EventSample *)(void *)slot_rec(s);
    memset(e, 0, sizeof *e);
    e->h.type = EVENT_SAMPLE;
    e->h.size = sizeof *e;
    e->time_ns = time_ns;
    e->tid = t->tid;
    e->wait_ns = wait_ns;
    e->pid = t->pid;
    e->cpu = cpu;
    e->kind = kind;
    e->flags = flags;
    /* append: the thread's held samples stay in time order */
    uint32_t *p = &t->pend;
    while (*p != NONE) p = &slot_at(d, *p)->pend_next;
    *p = off;
}

/* Held samples whose time is cfg.hold_ns behind stream time are given up. */
static void expire(EtwDecoder *d)
{
    while (d->hold.n) {
        Slot *s = slot_at(d, d->hold.head);
        if (!slot_waits(s->state) || s->time_ns + d->cfg.hold_ns > d->stream_ns) return;
        give_up(d, d->hold.head, GIVE_STREAM);
        drain(d);
    }
}

/* --------------------------------------------------------- record kinds */

static bool layout_ok(EtwDecoder *d, const EtwRecord *rec, bool ver_ok, uint32_t min)
{
    if (ver_ok && rec->user_len >= min && rec->user) return true;
    d->stats.bad_layout++;
    return false;
}

static void on_sample(EtwDecoder *d, const EtwRecord *rec, uint64_t now)
{
    if (!layout_ok(d, rec, rec->version == ETW_SP_VER, ETW_SP_MIN)) return;
    uint32_t tid = etw_rd32(rec->user + ETW_SP_TID);
    DThread *t = thread_find(d, tid, false);
    if (!is_traced(d, t)) {
        d->stats.samples_filtered++; /* idle (tid 0) included: never held */
        return;
    }
    hold_sample(d, t, now, rec->ts, SAMPLE_ON_CPU, 0, 0, rec->cpu);
}

/* A held sample has its stack: it goes out in its place. */
static void complete(EtwDecoder *d, Slot *s, uint32_t off)
{
    const EventSample *e = (const EventSample *)(const void *)slot_rec(s);
    if (e->flags & SAMPLE_TRUNCATED) d->stats.stacks_truncated++;
    if (e->kind == SAMPLE_WAIT) d->stats.samples_wait++;
    else d->stats.samples_on_cpu++;
    pend_unlink(d, s, off);
    s->state = SLOT_READY;
}

static void on_stack(EtwDecoder *d, const EtwRecord *rec)
{
    if (!layout_ok(d, rec, rec->version == ETW_SW_VER, ETW_SW_MIN)) return;
    uint64_t ets = etw_rd64(rec->user + ETW_SW_EVENT_TS);
    DThread *t = thread_find(d, etw_rd32(rec->user + ETW_SW_TID), false);
    uint32_t off = t ? t->pend : NONE;
    while (off != NONE && slot_at(d, off)->ts != ets) off = slot_at(d, off)->pend_next;
    if (off == NONE) {
        d->stats.stacks_orphaned++;
        return;
    }
    Slot *s = slot_at(d, off);
    uint32_t nf = (rec->user_len - ETW_SW_FRAMES) / 8u, user = 0;
    const uint8_t *fr = rec->user + ETW_SW_FRAMES;
    for (uint32_t i = 0; i < nf; i++)
        if (!(etw_rd64(fr + 8u * i) & ETW_KERNEL_ADDR)) user++;
    if (!user) {
        s->kernel = 1; /* the kernel part: the user part follows */
        return;
    }
    EventSample *e = (EventSample *)(void *)slot_rec(s);
    uint32_t n = 0;
    for (uint32_t i = 0; i < nf; i++) {
        uint64_t a = etw_rd64(fr + 8u * i);
        if (a & ETW_KERNEL_ADDR) continue;
        if (n == STACK_FRAMES_MAX) {
            e->flags |= SAMPLE_TRUNCATED;
            break;
        }
        e->frames[n++] = a;
    }
    e->frame_count = n;
    e->h.size = (uint32_t)RECORD_PAD(sizeof *e + n * sizeof(uint64_t));
    if (s->kernel) d->stats.stacks_two_part++;
    uint64_t lag = rec->ts > ets ? to_ns(d, rec->ts - ets) : 0;
    if (lag > d->stats.max_user_lag_ns) d->stats.max_user_lag_ns = lag;
    bool two_part = s->kernel != 0;
    complete(d, s, off);
    /* Earlier held samples of this thread that got their kernel part but no
     * user part. After the user
     * part of a two-part event the thread is just returning to user mode
     * for the first time since them, so its user stack is theirs: shared.
     * After a one-part user stack (an event taken in user mode) the thread
     * was in user mode meanwhile without their user part being logged: it
     * will not come, they are given up. build/etw_1k.raw: 103 shared, 76
     * given up. */
    uint32_t p = t->pend;
    while (p != NONE) {
        Slot *q = slot_at(d, p);
        uint32_t next = q->pend_next;
        if (q->kernel && q->ts < ets && !two_part) {
            give_up(d, p, GIVE_SKIPPED);
        } else if (q->kernel && q->ts < ets) {
            EventSample *f = (EventSample *)(void *)slot_rec(q);
            f->flags |= e->flags & SAMPLE_TRUNCATED;
            f->frame_count = e->frame_count;
            memcpy(f->frames, e->frames, e->frame_count * sizeof(uint64_t));
            f->h.size = e->h.size;
            d->stats.stacks_shared++;
            complete(d, q, p);
        }
        p = next;
    }
    if (d->hold.n && !slot_waits(slot_at(d, d->hold.head)->state)) drain(d);
}

static void on_cswitch(EtwDecoder *d, const EtwRecord *rec, uint64_t now)
{
    if (!layout_ok(d, rec, rec->version >= ETW_CS_VER_MIN, ETW_CS_MIN)) return;
    uint32_t nt = etw_rd32(rec->user + ETW_CS_NEW_TID), ot = etw_rd32(rec->user + ETW_CS_OLD_TID);
    uint8_t state = rec->user[ETW_CS_OLD_STATE];
    d->cpu_tid[rec->cpu] = nt;
    DThread *tn = thread_find(d, nt, false), *to = thread_find(d, ot, false);
    bool in_tr = is_traced(d, tn), out_tr = is_traced(d, to);
    bool paused = (in_tr || out_tr) && d->npause && in_pause(d, to_ns(d, rec->ts));
    if (paused) d->stats.events_paused++; /* the tables below still learn from it */
    if ((in_tr || out_tr) && !paused) {
        EventContextSwitch cs;
        memset(&cs, 0, sizeof cs);
        cs.h.size = sizeof cs;
        cs.h.type = EVENT_CONTEXT_SWITCH;
        cs.time_ns = now;
        cs.out_tid = ot;
        cs.in_tid = nt;
        cs.cpu = rec->cpu;
        cs.reason = state == ETW_THREAD_STATE_READY ? SWITCH_PREEMPTED
                  : state == ETW_THREAD_STATE_WAITING ? SWITCH_VOLUNTARY : SWITCH_UNKNOWN;
        d->stats.switches++;
        out_record(d, &cs.h);
    }
    if (in_tr && (d->cfg.flags & CAPTURE_WAIT_STACKS)) {
        /* where it resumes is where it blocked; no switch-out seen (a new
         * thread, or one older than the capture): the duration is unknown */
        bool known = tn->has_out && now >= tn->out_ns;
        if (!known) d->stats.waits_unknown++;
        hold_sample(d, tn, now, rec->ts, SAMPLE_WAIT, known ? 0 : SAMPLE_WAIT_UNKNOWN,
                    known ? now - tn->out_ns : 0, rec->cpu);
    }
    if (to) {
        to->out_ns = now;
        to->has_out = true;
    }
}

static void on_ready(EtwDecoder *d, const EtwRecord *rec, uint64_t now)
{
    if (!layout_ok(d, rec, rec->version == ETW_RT_VER, ETW_RT_MIN)) return;
    DThread *tw = thread_find(d, etw_rd32(rec->user + ETW_RT_TID), false);
    if (!is_traced(d, tw)) return;
    EventWakeup w;
    memset(&w, 0, sizeof w);
    w.h.size = sizeof w;
    w.h.type = EVENT_WAKEUP;
    w.time_ns = now;
    w.woken_tid = tw->tid;
    w.woken_pid = tw->pid;
    w.cpu = rec->cpu;
    if (rec->user[ETW_RT_FLAG] & ETW_RT_FLAG_INTERRUPT) {
        w.flags = WAKEUP_IN_INTERRUPT; /* nobody is blamed */
        d->stats.wakeups_in_interrupt++;
    } else {
        uint32_t cur = d->cpu_tid[rec->cpu];
        if (cur == TID_UNKNOWN || cur == 0) {
            d->stats.wakers_unknown++;
        } else {
            DThread *k = thread_find(d, cur, false);
            w.waker_tid = cur;
            w.waker_pid = k ? k->pid : 0;
        }
    }
    if (d->npause && in_pause(d, to_ns(d, rec->ts))) {
        d->stats.events_paused++; /* timed inside a pause, by its own timestamp */
        return;
    }
    d->stats.wakeups++;
    out_record(d, &w.h);
}


/* ------------------------------------------------- lifecycle and images */

static bool proc_traced(const EtwDecoder *d, uint32_t pid)
{
    const DProc *p = proc_get(d, pid);
    return p && p->traced && !p->exited;
}

/* UTF-16LE (unaligned, NUL-terminated or ending at src_bytes) to UTF-8, at
 * most cap bytes, cut at a code point. An unpaired surrogate becomes U+FFFD. */
static uint32_t utf16_to_utf8(const uint8_t *src, uint32_t src_bytes, char *out, uint32_t cap)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i + 2 <= src_bytes; i += 2) {
        uint32_t c = etw_rd16(src + i);
        if (c == 0) break;
        if (c >= 0xd800 && c < 0xdc00 && i + 4 <= src_bytes) {
            uint32_t lo = etw_rd16(src + i + 2);
            if (lo >= 0xdc00 && lo < 0xe000) {
                c = 0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00);
                i += 2;
            } else {
                c = 0xfffd;
            }
        } else if (c >= 0xd800 && c < 0xe000) {
            c = 0xfffd;
        }
        uint8_t b[4];
        uint32_t k;
        if (c < 0x80) {
            b[0] = (uint8_t)c;
            k = 1;
        } else if (c < 0x800) {
            b[0] = (uint8_t)(0xc0 | c >> 6);
            b[1] = (uint8_t)(0x80 | (c & 0x3f));
            k = 2;
        } else if (c < 0x10000) {
            b[0] = (uint8_t)(0xe0 | c >> 12);
            b[1] = (uint8_t)(0x80 | (c >> 6 & 0x3f));
            b[2] = (uint8_t)(0x80 | (c & 0x3f));
            k = 3;
        } else {
            b[0] = (uint8_t)(0xf0 | c >> 18);
            b[1] = (uint8_t)(0x80 | (c >> 12 & 0x3f));
            b[2] = (uint8_t)(0x80 | (c >> 6 & 0x3f));
            b[3] = (uint8_t)(0x80 | (c & 0x3f));
            k = 4;
        }
        if (n + k > cap) break;
        memcpy(out + n, b, k);
        n += k;
    }
    return n;
}

static bool ascii_ieq(const char *a, const char *b, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

/* An image's NT path (\Device\HarddiskVolume3\x) as a DOS path (C:\x)
 * through the device table, into out (PATH_LEN_MAX bytes); a path under no
 * known device is sent as it came. "\??\" is dropped. */
static uint32_t image_path(const EtwDecoder *d, const uint8_t *u16, uint32_t bytes, char *out)
{
    uint32_t n = utf16_to_utf8(u16, bytes, out, PATH_LEN_MAX);
    if (n >= 4 && memcmp(out, "\\??\\", 4) == 0) {
        memmove(out, out + 4, n - 4);
        return n - 4;
    }
    const EtwDeviceMap *m = d->cfg.devices;
    for (uint32_t i = 0; m && i < m->n && i < ETW_DEVICE_MAX; i++) {
        uint32_t nl = m->dev[i].nt_len, dl = m->dev[i].dos_len;
        if (nl == 0 || nl > ETW_DEVICE_NT_MAX || dl > sizeof m->dev[i].dos || nl >= n) continue;
        if (out[nl] != '\\' || !ascii_ieq(out, m->dev[i].nt, nl)) continue;
        if (n - nl + dl > PATH_LEN_MAX) continue;
        memmove(out + dl, out + nl, n - nl);
        memcpy(out, m->dev[i].dos, dl);
        return n - nl + dl;
    }
    return n;
}

static void emit_thread(EtwDecoder *d, uint16_t type, uint64_t time_ns, uint32_t pid, uint32_t tid)
{
    EventThreadCreated e;
    memset(&e, 0, sizeof e);
    e.h.size = sizeof e;
    e.h.type = type;
    e.time_ns = time_ns;
    e.tid = tid;
    e.pid = pid;
    if (type == EVENT_THREAD_CREATED) d->stats.threads_created++;
    else d->stats.threads_exited++;
    out_record(d, &e.h);
}

/* A thread name from UTF-16 at u16 (bytes long). An empty name is sent only
 * with always (SetName: a rename to nothing). */
static void emit_name(EtwDecoder *d, uint64_t time_ns, uint32_t pid, uint32_t tid, const uint8_t *u16,
                      uint32_t bytes, bool always)
{
    union {
        EventThreadNamed e;
        uint8_t          b[RECORD_PAD(sizeof(EventThreadNamed) + THREAD_NAME_MAX)];
    } u;
    memset(&u, 0, sizeof u);
    uint32_t n = utf16_to_utf8(u16, bytes, u.e.name, THREAD_NAME_MAX);
    if (!n && !always) return;
    u.e.h.size = (uint32_t)RECORD_PAD(sizeof u.e + n);
    u.e.h.type = EVENT_THREAD_NAMED;
    u.e.time_ns = time_ns;
    u.e.tid = tid;
    u.e.pid = pid;
    u.e.name_len = n;
    d->stats.threads_named++;
    out_record(d, &u.e.h);
}

static void emit_message(EtwDecoder *d, uint64_t time_ns, uint16_t severity, uint16_t code, uint32_t pid,
                         const char *text)
{
    union {
        EventMessage e;
        uint8_t      b[RECORD_PAD(sizeof(EventMessage) + 160)];
    } u;
    memset(&u, 0, sizeof u);
    uint32_t n = (uint32_t)strlen(text);
    if (n > 160) n = 160;
    memcpy(u.e.text, text, n);
    u.e.h.size = (uint32_t)RECORD_PAD(sizeof u.e + n);
    u.e.h.type = EVENT_MESSAGE;
    u.e.time_ns = time_ns;
    u.e.severity = severity;
    u.e.code = code;
    u.e.text_len = n;
    u.e.pid = pid;
    out_record(d, &u.e.h);
}

/* EVENT_MODULE_LOADED or _UNLOADED from an Image record (layout checked),
 * into e (MODULE_MAX bytes). */
static void build_module(const EtwDecoder *d, EventModule *e, uint16_t type, uint64_t time_ns, const EtwRecord *rec,
                         uint32_t flags)
{
    memset(e, 0, sizeof *e);
    const uint8_t *p = rec->user;
    uint32_t tds = etw_rd32(p + ETW_IM_TIMESTAMP);
    uint64_t size = etw_rd64(p + ETW_IM_SIZE);
    if (!tds && (flags & MODULE_AT_START) && d->cfg.image_tds)
        tds = d->cfg.image_tds(d->cfg.image_tds_ctx, etw_rd32(p + ETW_IM_PID), etw_rd64(p + ETW_IM_BASE));
    uint32_t n = image_path(d, p + ETW_IM_NAME, rec->user_len - ETW_IM_NAME, e->path);
    e->h.size = (uint32_t)RECORD_PAD(sizeof *e + n);
    e->h.type = type;
    e->time_ns = time_ns;
    e->base = etw_rd64(p + ETW_IM_BASE);
    e->size = size;
    if (tds) {
        /* MODULE_ID_PE: TimeDateStamp then SizeOfImage, each a LE u32. Not
         * with TimeDateStamp 0: no file has that id (user-mode
         * Image/DCStart records carry 0) */
        uint32_t sz = (uint32_t)size;
        for (int i = 0; i < 4; i++) {
            e->id[i] = (uint8_t)(tds >> (8 * i));
            e->id[4 + i] = (uint8_t)(sz >> (8 * i));
        }
        e->id_kind = MODULE_ID_PE;
        e->id_len = 8;
    }
    e->pid = etw_rd32(p + ETW_IM_PID);
    e->flags = flags;
    e->path_len = n;
    if (n < PATH_LEN_MAX) memset(e->path + n, 0, RECORD_PAD(sizeof *e + n) - sizeof *e - n);
}

static void emit_module(EtwDecoder *d, uint16_t type, uint64_t time_ns, const EtwRecord *rec, uint32_t flags)
{
    union {
        EventModule e;
        uint8_t     b[MODULE_MAX];
    } u;
    build_module(d, &u.e, type, time_ns, rec, flags);
    if (type == EVENT_MODULE_LOADED) d->stats.modules_loaded++;
    else d->stats.modules_unloaded++;
    out_record(d, &u.e.h);
}

/* An Image/Load of a process whose SLOT_PROC waits: packed into it at the
 * Process/Start time (a child's exec first, with this path). */
static void take_initial(EtwDecoder *d, DProc *p, const EtwRecord *rec)
{
    Slot *s = slot_at(d, p->start);
    uint8_t *base = (uint8_t *)slot_rec(s);
    EventModule *m = (EventModule *)(void *)(base + s->packed + (s->ts && !s->pend_next ? EXEC_MAX : 0));
    build_module(d, m, EVENT_MODULE_LOADED, s->time_ns, rec, 0);
    if (s->ts && !s->pend_next) {
        /* the exec goes first, with the exe's path */
        EventProcessExec *x = (EventProcessExec *)(void *)base;
        memset(x, 0, sizeof *x);
        x->h.size = (uint32_t)RECORD_PAD(sizeof *x + m->path_len);
        x->h.type = EVENT_PROCESS_EXEC;
        x->time_ns = s->time_ns;
        x->pid = p->pid;
        x->path_len = m->path_len;
        memcpy(x->path, m->path, m->path_len);
        memset(x->path + m->path_len, 0, x->h.size - sizeof *x - m->path_len);
        memmove(base + x->h.size, m, m->h.size);
        s->packed = x->h.size;
        m = (EventModule *)(void *)(base + s->packed);
    }
    s->packed += m->h.size;
    s->pend_next++;
    d->stats.modules_loaded++;
    if (s->pend_next < PROC_LOADS) return;
    s->state = SLOT_READY;
    p->start = NONE;
    drain(d);
}

/* A SLOT_PROC at the hold ring's tail for p, at its Process/Start. */
static void hold_start(EtwDecoder *d, DProc *p, uint64_t now, bool exec)
{
    uint32_t len = (uint32_t)(sizeof(Slot) + PROC_SLOT_MAX);
    uint32_t off = hold_alloc(d, len);
    if (off == NONE) return;
    Slot *s = slot_at(d, off);
    memset(s, 0, sizeof *s);
    s->len = len;
    s->state = SLOT_PROC;
    s->time_ns = now;
    s->ts = exec ? 1 : 0;
    s->tid = p->pid;
    p->start = off;
}

/* A DCStart: tables, and for the target of an attach the seed (threads,
 * names, images with MODULE_AT_START). At resolve() time_ns is the capture
 * start; a DCStart decoded later (the pending start was forced) uses its own
 * time and seeds only a thread not known yet. */
static void on_dcstart(EtwDecoder *d, const EtwRecord *rec, uint64_t time_ns, bool late)
{
    bool seed = d->cfg.mode == CAPTURE_ATTACHED;
    if (rec->provider == ETW_PROV_PROCESS) {
        if (!layout_ok(d, rec, rec->version >= ETW_PR_VER_MIN, ETW_PR_MIN)) return;
        proc_make(d, etw_rd32(rec->user + ETW_PR_PID));
    } else if (rec->provider == ETW_PROV_THREAD) {
        if (!layout_ok(d, rec, rec->version >= ETW_TH_VER_MIN, ETW_TH_MIN)) return;
        uint32_t pid = etw_rd32(rec->user + ETW_TH_PID), tid = etw_rd32(rec->user + ETW_TH_TID);
        DThread *t = thread_find(d, tid, true);
        if (!t) return;
        bool known = t->pid != 0;
        t->pid = pid;
        if (!seed || pid != d->cfg.pid) return;
        if (late && known) {
            d->stats.dcstart_dup++; /* a live Thread/Start came first */
            return;
        }
        emit_thread(d, EVENT_THREAD_CREATED, time_ns, pid, tid);
        if (rec->user_len >= ETW_TH_MIN_NAME)
            emit_name(d, time_ns, pid, tid, rec->user + ETW_TH_NAME, rec->user_len - ETW_TH_NAME, false);
    } else if (rec->provider == ETW_PROV_IMAGE) {
        if (!layout_ok(d, rec, rec->version == ETW_IM_VER, ETW_IM_MIN)) return;
        uint32_t pid = etw_rd32(rec->user + ETW_IM_PID);
        if (!seed || pid != d->cfg.pid) return;
        if (late && d->img_seen) {
            bool found;
            mark_find(d->img_seen, (uint64_t)ETW_PROV_IMAGE << 32 | pid, etw_rd64(rec->user + ETW_IM_BASE), &found,
                      NULL);
            if (found) {
                d->stats.dcstart_dup++; /* a live Load or UnLoad of it came first */
                return;
            }
        }
        emit_module(d, EVENT_MODULE_LOADED, time_ns, rec, MODULE_AT_START);
    }
}

static void on_thread(EtwDecoder *d, const EtwRecord *rec, uint64_t now)
{
    if (!layout_ok(d, rec, rec->version >= ETW_TH_VER_MIN, ETW_TH_MIN)) return;
    uint32_t pid = etw_rd32(rec->user + ETW_TH_PID), tid = etw_rd32(rec->user + ETW_TH_TID);
    bool traced = proc_traced(d, pid);
    DThread *t = thread_find(d, tid, rec->opcode != ETW_OP_END);
    if (rec->opcode == ETW_OP_END) {
        if (t) {
            while (t->pend != NONE) give_up(d, t->pend, GIVE_EXIT); /* never returns to user mode */
            t->ended = true;
            drain(d);
        }
        if (traced) emit_thread(d, EVENT_THREAD_EXITED, now, pid, tid);
        return;
    }
    if (!t) return;
    /* Start: a new thread (or a reused tid): its first wait has no known start */
    while (t->pend != NONE) give_up(d, t->pend, GIVE_EXIT);
    t->has_out = false;
    t->ended = false;
    drain(d);
    t->pid = pid;
    if (!traced) return;
    emit_thread(d, EVENT_THREAD_CREATED, now, pid, tid);
    if (rec->user_len >= ETW_TH_MIN_NAME)
        emit_name(d, now, pid, tid, rec->user + ETW_TH_NAME, rec->user_len - ETW_TH_NAME, false);
}

static void on_setname(EtwDecoder *d, const EtwRecord *rec, uint64_t now)
{
    if (!layout_ok(d, rec, rec->version == ETW_SN_VER, ETW_SN_MIN)) return;
    uint32_t pid = etw_rd32(rec->user + ETW_SN_PID), tid = etw_rd32(rec->user + ETW_SN_TID);
    if (!proc_traced(d, pid)) return;
    emit_name(d, now, pid, tid, rec->user + ETW_SN_NAME, rec->user_len - ETW_SN_NAME, true);
}

/* Process/Start of a process whose parent is traced, with
 * CAPTURE_FOLLOW_CHILDREN: WoW64 is reported and skipped, belongs decides,
 * then EVENT_PROCESS_CREATED and its exec, held for the first image's path. */
static void follow_child(EtwDecoder *d, const EtwRecord *rec, DProc *p, uint32_t ppid, uint64_t now)
{
    char text[160];
    uint32_t flags = rec->user_len >= ETW_PR_MIN_FLAGS ? etw_rd32(rec->user + ETW_PR_FLAGS) : 0;
    if (flags & ETW_PR_FLAG_WOW64) {
        d->stats.wow64_skipped++;
        snprintf(text, sizeof text, "Process %u started by the target is 32-bit (WoW64) and is not followed.",
                 (unsigned)p->pid);
        emit_message(d, now, SEVERITY_WARNING, MESSAGE_GENERIC, p->pid, text);
        return;
    }
    int b = d->cfg.offline ? 1 : d->cfg.belongs ? d->cfg.belongs(d->cfg.belongs_ctx, p->pid, ppid, rec->ts) : 0;
    if (b == -1) {
        /* gone before it could be checked (it lived less than the delivery
         * delay, about FlushTimer): not followed, but not set-id either */
        d->stats.children_gone++;
        snprintf(text, sizeof text,
                 "Process %u started by the target exited before it could be checked; it is not followed.",
                 (unsigned)p->pid);
        emit_message(d, now, SEVERITY_INFO, MESSAGE_GENERIC, p->pid, text);
        return;
    }
    if (b != 1) {
        d->stats.children_excluded++;
        snprintf(text, sizeof text,
                 "Process %u started by the target is not followed: it does not run as the user "
                 "(elevated, or another account), or it is gone.", (unsigned)p->pid);
        emit_message(d, now, SEVERITY_WARNING, MESSAGE_SETID_EXCLUDED, p->pid, text);
        return;
    }
    p->traced = 1;
    p->child = 1;
    d->live_children++;
    d->stats.processes_created++;
    EventProcessCreated c;
    memset(&c, 0, sizeof c);
    c.h.size = sizeof c;
    c.h.type = EVENT_PROCESS_CREATED;
    c.time_ns = now;
    c.pid = p->pid;
    c.parent_pid = ppid;
    out_record(d, &c.h);
    hold_start(d, p, now, true);
}

static void on_process(EtwDecoder *d, const EtwRecord *rec, uint64_t now)
{
    if (!layout_ok(d, rec, rec->version >= ETW_PR_VER_MIN, ETW_PR_MIN)) return;
    uint32_t pid = etw_rd32(rec->user + ETW_PR_PID);
    if (rec->opcode == ETW_OP_START) {
        uint32_t ppid = etw_rd32(rec->user + ETW_PR_PARENT);
        DProc *p = proc_get(d, pid);
        if (p && pid == d->cfg.pid && p->traced && !p->exited && !p->child) {
            /* the target's own start, its pid known at create (a
             * recording): its exec is the backend's; its exe and ntdll are
             * sent at this time */
            p->live = 1;
            if (p->start == NONE) hold_start(d, p, now, false);
            return;
        }
        if (p) {
            /* a reused pid: a new process */
            if (p->start != NONE) give_up(d, p->start, GIVE_EXIT);
            if (p->child && !p->exited && d->live_children) d->live_children--;
            p->traced = p->child = p->exited = 0;
        } else {
            p = proc_make(d, pid);
            if (!p) return;
        }
        p->live = 1;
        if (d->await_start && pid == d->cfg.pid) {
            /* the launched target's Process/Start: from here on the pid is
             * the target's */
            d->await_start = false;
            p->traced = 1;
            hold_start(d, p, now, false);
            return;
        }
        if ((d->cfg.flags & CAPTURE_FOLLOW_CHILDREN) && proc_traced(d, ppid)) follow_child(d, rec, p, ppid, now);
        return;
    }
    /* End */
    DProc *p = proc_get(d, pid);
    if (p) p->live = 0;
    if (!p || !p->traced || p->exited) return;
    if (p->start != NONE) {
        give_up(d, p->start, GIVE_EXIT);
        drain(d);
    }
    p->exited = 1;
    EventProcessExited x;
    memset(&x, 0, sizeof x);
    x.h.size = sizeof x;
    x.h.type = EVENT_PROCESS_EXITED;
    x.time_ns = now;
    x.pid = pid;
    x.status = (int32_t)etw_rd32(rec->user + ETW_PR_EXIT_STATUS);
    x.flags = EXIT_STATUS_KNOWN;
    d->stats.process_exits++;
    out_record(d, &x.h);
    if (p->child) {
        if (d->live_children) d->live_children--;
    } else if (pid == d->cfg.pid) {
        d->target_exited = true;
    }
    if (d->target_exited && !d->live_children) d->ended = STOP_TARGET_EXITED;
}

static void on_image(EtwDecoder *d, const EtwRecord *rec, uint64_t now)
{
    if (!layout_ok(d, rec, rec->version == ETW_IM_VER, ETW_IM_MIN)) return;
    uint32_t pid = etw_rd32(rec->user + ETW_IM_PID);
    DProc *p = proc_get(d, pid);
    if (!p || !p->traced || p->exited) return;
    if (d->img_seen && pid == d->cfg.pid) {
        /* a late DCStart of this image must not load it again */
        bool found;
        mark_find(d->img_seen, (uint64_t)ETW_PROV_IMAGE << 32 | pid, etw_rd64(rec->user + ETW_IM_BASE), &found,
                  &d->arena);
    }
    if (rec->opcode == ETW_OP_IMAGE_LOAD && p->start != NONE) take_initial(d, p, rec);
    else emit_module(d, rec->opcode == ETW_OP_IMAGE_LOAD ? EVENT_MODULE_LOADED : EVENT_MODULE_UNLOADED, now, rec, 0);
}

static void decode_one(EtwDecoder *d, const EtwRecord *rec, uint64_t now)
{
    switch (rec->provider) {
    case ETW_PROV_PERFINFO:
        if (rec->opcode == ETW_OP_SAMPLED_PROFILE) on_sample(d, rec, now);
        break;
    case ETW_PROV_STACKWALK:
        if (rec->opcode == ETW_OP_STACKWALK) on_stack(d, rec);
        break;
    case ETW_PROV_THREAD:
        switch (rec->opcode) {
        case ETW_OP_THREAD_CSWITCH: on_cswitch(d, rec, now); break;
        case ETW_OP_THREAD_READY:   on_ready(d, rec, now); break;
        case ETW_OP_THREAD_SETNAME: on_setname(d, rec, now); break;
        case ETW_OP_DC_START:       on_dcstart(d, rec, now, true); break;
        case ETW_OP_START:
        case ETW_OP_END:            on_thread(d, rec, now); break;
        default: break;             /* DCEnd: the rundown at stop */
        }
        break;
    case ETW_PROV_PROCESS:
        if (rec->opcode == ETW_OP_START || rec->opcode == ETW_OP_END) on_process(d, rec, now);
        else if (rec->opcode == ETW_OP_DC_START) on_dcstart(d, rec, now, true);
        break; /* DCEnd, Defunct ignored */
    case ETW_PROV_IMAGE:
        if (rec->opcode == ETW_OP_IMAGE_LOAD || rec->opcode == ETW_OP_IMAGE_UNLOAD) on_image(d, rec, now);
        else if (rec->opcode == ETW_OP_DC_START) on_dcstart(d, rec, now, true);
        break;
    case ETW_PROV_RT_LOST:
        d->stats.rt_lost_records++;
        break;
    default:
        break; /* EventTrace: RDComplete matters only while pending */
    }
}

/* ------------------------------------------------------- pending start */

static bool is_dcstart(const EtwRecord *r)
{
    return r->opcode == ETW_OP_DC_START &&
           (r->provider == ETW_PROV_PROCESS || r->provider == ETW_PROV_THREAD || r->provider == ETW_PROV_IMAGE);
}

/* The dedup key of a Start/End/Load/UnLoad/DCStart; false for other records. */
static bool live_key(const EtwRecord *r, uint64_t *a, uint64_t *b, bool *dc)
{
    uint8_t op = r->opcode;
    *dc = op == ETW_OP_DC_START;
    if (!r->user) return false;
    if (r->provider == ETW_PROV_PROCESS && (op == ETW_OP_START || op == ETW_OP_END || *dc) &&
        r->user_len >= ETW_PR_MIN) {
        *a = (uint64_t)ETW_PROV_PROCESS << 32 | etw_rd32(r->user + ETW_PR_PID);
        *b = 0;
        return true;
    }
    if (r->provider == ETW_PROV_THREAD && (op == ETW_OP_START || op == ETW_OP_END || *dc) &&
        r->user_len >= ETW_TH_MIN) {
        *a = (uint64_t)ETW_PROV_THREAD << 32;
        *b = etw_rd32(r->user + ETW_TH_TID);
        return true;
    }
    if (r->provider == ETW_PROV_IMAGE && (op == ETW_OP_IMAGE_LOAD || op == ETW_OP_IMAGE_UNLOAD || *dc) &&
        r->user_len >= ETW_IM_MIN) {
        *a = (uint64_t)ETW_PROV_IMAGE << 32 | etw_rd32(r->user + ETW_IM_PID);
        *b = etw_rd64(r->user + ETW_IM_BASE);
        return true;
    }
    return false;
}

static void process(EtwDecoder *d, const EtwRecord *rec, uint64_t ts);

/* Attach: a target thread that existed at StartTrace but ended during the
 * rundown, before its process's DCStart block, has no DCStart, only a live
 * Thread/End; likewise an image unloaded then. Without a table entry its kept
 * samples would be filtered and its exit sent for a thread never created. So
 * each kept live Thread/End and Image/UnLoad of the target with no DCStart
 * and no earlier live Start or Load is seeded like a DCStart: thread created,
 * module MODULE_AT_START, at the start time (stats.seeded_from_end). */
static void seed_ended(EtwDecoder *d, uint64_t start_ns)
{
    if (d->cfg.mode != CAPTURE_ATTACHED || !d->keep_on || !d->cfg.pid) return;
    Mark **seen = arena_push(&d->keep, MARK_BUCKETS * sizeof *seen);
    if (!seen) return;
    memset(seen, 0, MARK_BUCKETS * sizeof *seen);
    uint64_t a, b;
    bool dc, found;
    for (Kept *k = d->kept_first; k; k = k->next)
        if (is_dcstart(&k->rec) && !k->dup && live_key(&k->rec, &a, &b, &dc)) mark_find(seen, a, b, &found, &d->keep);
    for (Kept *k = d->kept_first; k; k = k->next) {
        const EtwRecord *r = &k->rec;
        if (is_dcstart(r) || !live_key(r, &a, &b, &dc)) continue;
        bool thread = r->provider == ETW_PROV_THREAD, image = r->provider == ETW_PROV_IMAGE;
        if (!thread && !image) continue;
        uint32_t pid = etw_rd32(r->user + (thread ? ETW_TH_PID : ETW_IM_PID));
        if (pid != d->cfg.pid) continue;
        mark_find(seen, a, b, &found, &d->keep); /* a Start or Load marks it for what follows */
        if (found) continue;
        if (thread && r->opcode == ETW_OP_END && r->version >= ETW_TH_VER_MIN) {
            uint32_t tid = etw_rd32(r->user + ETW_TH_TID);
            DThread *t = thread_find(d, tid, true);
            if (!t) continue;
            t->pid = pid;
            emit_thread(d, EVENT_THREAD_CREATED, start_ns, pid, tid);
            d->stats.seeded_from_end++;
        } else if (image && r->opcode == ETW_OP_IMAGE_UNLOAD && r->version == ETW_IM_VER) {
            emit_module(d, EVENT_MODULE_LOADED, start_ns, r, MODULE_AT_START);
            d->stats.seeded_from_end++;
        }
    }
}

/* Ends the pending start: dedup, DCStarts (and the seed), then the kept
 * records in order. */
static void resolve(EtwDecoder *d, bool forced)
{
    d->pending = false;
    if (forced) d->stats.pending_forced++;
    if (d->keep_on) {
        Mark **marks = arena_push(&d->keep, MARK_BUCKETS * sizeof *marks);
        if (marks) memset(marks, 0, MARK_BUCKETS * sizeof *marks);
        for (Kept *k = d->kept_first; marks && k; k = k->next) {
            uint64_t a, b;
            bool dc;
            if (!live_key(&k->rec, &a, &b, &dc)) continue;
            bool found;
            mark_find(marks, a, b, &found, dc ? NULL : &d->keep);
            if (dc && found) {
                k->dup = 1;
                d->stats.dcstart_dup++;
            }
        }
    }
    /* the next tick starts a new quiet spell: a long wait for set_target
     * does not give up what the kept records are about to hold */
    d->fed = true;
    /* STARTED and the target's exec (inserted at the start time) go before the seed */
    uint64_t start_ns = to_ns(d, d->cfg.start_qpc);
    inserts_out(d, start_ns + 1, false);
    for (Kept *k = d->kept_first; k; k = k->next)
        if (is_dcstart(&k->rec) && !k->dup) on_dcstart(d, &k->rec, start_ns, false);
    seed_ended(d, start_ns);
    for (Kept *k = d->kept_first; k; k = k->next)
        if (!is_dcstart(&k->rec)) process(d, &k->rec, k->ts);
    d->stream_ns = to_ns(d, d->stream_ts);
    d->kept_first = d->kept_last = NULL;
    d->kept_bytes = 0;
    if (d->keep_on) {
        arena_release(&d->keep);
        d->keep_on = false;
    }
    drain(d);
}

/* Copies a record into the keep list; false when it does not fit. */
static bool keep(EtwDecoder *d, const EtwRecord *rec, uint64_t ts)
{
    size_t need = sizeof(Kept) + ((rec->user_len + 7u) & ~(size_t)7u);
    if (d->kept_bytes + need > d->cfg.pending_bytes) return false;
    if (!d->keep_on) {
        if (!arena_init(&d->keep, (size_t)d->cfg.pending_bytes + ((size_t)1 << 20))) return false;
        d->keep_on = true;
    }
    Kept *k = arena_push(&d->keep, need);
    if (!k) return false;
    memset(k, 0, sizeof *k);
    k->rec = *rec;
    k->ts = ts;
    if (rec->user_len && rec->user) memcpy(k + 1, rec->user, rec->user_len);
    k->rec.user = (const uint8_t *)(k + 1);
    if (!rec->user) k->rec.user_len = 0;
    if (d->kept_last) d->kept_last->next = k;
    else d->kept_first = k;
    d->kept_last = k;
    d->kept_bytes += need;
    d->stats.pending_kept++;
    return true;
}

/* ------------------------------------------------------------ interface */

EtwDecoder *etw_decode_create(const EtwDecodeConfig *cfg)
{
    if (!cfg || cfg->qpc_freq == 0) return NULL;
    Arena a;
    if (!arena_init(&a, ARENA_RESERVE)) return NULL;
    EtwDecoder *d = arena_push(&a, sizeof *d);
    if (!d) {
        arena_release(&a);
        return NULL;
    }
    memset(d, 0, sizeof *d);
    d->arena = a;
    d->cfg = *cfg;
    if (cfg->devices) {
        d->devices = *cfg->devices;
        d->cfg.devices = &d->devices;
    }
    if (!d->cfg.hold_ns) d->cfg.hold_ns = ETW_DECODE_HOLD_NS;
    if (!d->cfg.quiet_ns) d->cfg.quiet_ns = ETW_DECODE_QUIET_NS;
    if (!d->cfg.pending_ns) d->cfg.pending_ns = ETW_DECODE_PENDING_NS;
    if (!d->cfg.pending_bytes) d->cfg.pending_bytes = ETW_DECODE_PENDING_BYTES;
    uint32_t hold = d->cfg.hold_bytes ? d->cfg.hold_bytes : ETW_DECODE_HOLD_BYTES;
    uint32_t hold_min = (uint32_t)(4 * (sizeof(Slot) + (PROC_SLOT_MAX > SAMPLE_MAX ? PROC_SLOT_MAX : SAMPLE_MAX)));
    if (hold < hold_min) hold = hold_min; /* a held sample and what follows it always fit */
    hold = (hold + 7u) & ~7u;
    d->cfg.hold_bytes = hold;
    d->hold.cap = hold;
    d->ins.cap = INSERT_CAP;
    d->hold.buf = arena_push(&d->arena, hold);
    d->ins.buf = arena_push(&d->arena, INSERT_CAP);
    d->buckets = arena_push(&d->arena, BUCKETS * sizeof *d->buckets);
    d->procs = arena_push(&d->arena, PROC_BUCKETS * sizeof *d->procs);
    d->cpu_tid = arena_push(&d->arena, CPUS_MAX * sizeof *d->cpu_tid);
    if (!d->hold.buf || !d->ins.buf || !d->buckets || !d->procs || !d->cpu_tid) {
        Arena tmp = d->arena;
        arena_release(&tmp);
        return NULL;
    }
    memset(d->buckets, 0, BUCKETS * sizeof *d->buckets);
    memset(d->procs, 0, PROC_BUCKETS * sizeof *d->procs);
    memset(d->cpu_tid, 0xff, CPUS_MAX * sizeof *d->cpu_tid);
    if (cfg->mode == CAPTURE_ATTACHED) {
        d->img_seen = arena_push(&d->arena, MARK_BUCKETS * sizeof *d->img_seen);
        if (d->img_seen) memset(d->img_seen, 0, MARK_BUCKETS * sizeof *d->img_seen);
    }
    /* cfg.pid at create (an attach, or a recording): traced at once */
    if (cfg->pid) {
        DProc *p = proc_make(d, cfg->pid);
        if (p) p->traced = 1;
    }
    d->pending = true;
    return d;
}

void etw_decode_destroy(EtwDecoder *d)
{
    if (!d) return;
    if (d->keep_on) arena_release(&d->keep);
    Arena a = d->arena;
    arena_release(&a);
}

/* One record decoded at ts (after the step-back guard), live or kept. */
static void process(EtwDecoder *d, const EtwRecord *rec, uint64_t ts)
{
    d->stream_ns = to_ns(d, ts);
    expire(d);
    decode_one(d, rec, d->stream_ns);
    if (d->step_loss_due) {
        /* A record delivered out of time order was decoded at a raised time:
         * one of a thread or process whose Start had not come yet may have
         * been filtered, and its output order differs from its time. Not
         * silent: one EVENT_LOST {LOST_IN_HELPER, count unknown} per tick. */
        d->step_loss_due = false;
        if (!d->step_loss_sent) {
            d->step_loss_sent = true;
            d->stats.step_losses++;
            EventLost l;
            memset(&l, 0, sizeof l);
            l.h.size = sizeof l;
            l.h.type = EVENT_LOST;
            l.time_ns = d->stream_ns;
            l.cpu = UINT32_MAX;
            l.flags = LOST_IN_HELPER;
            out_record(d, &l.h);
        }
    }
    drain(d);
}

void etw_decode_record(EtwDecoder *d, const EtwRecord *rec, const EtwDecodeSink *sink)
{
    d->sink = sink;
    d->stats.records++;
    d->fed = true;
    /* Step-back guard: decoded at the highest ts so far; pairing keeps its own. */
    uint64_t ts = rec->ts;
    if (ts < d->stream_ts) {
        uint64_t back = to_ns(d, d->stream_ts - ts);
        d->stats.steps_back++;
        if (back > d->stats.max_step_back_ns) d->stats.max_step_back_ns = back;
        ts = d->stream_ts;
        d->step_loss_due = true;
    } else {
        d->stream_ts = ts;
        d->stream_ns = to_ns(d, ts);
    }
    if (d->pending) {
        /* launch order and the attach seed: keep until the target pid and
         * the end of the start rundown are known */
        if (!d->kept_first) d->pending_from_ns = d->stream_ns;
        if (rec->provider == ETW_PROV_EVENTTRACE && rec->opcode == ETW_OP_RD_COMPLETE) {
            d->rd_done = true; /* only the first: later ones come after the stop rundown */
        } else if (!keep(d, rec, ts)) {
            resolve(d, true); /* the keep buffer is full */
            process(d, rec, ts);
            lost_flush(d);
            return;
        }
        if (d->cfg.pid && d->rd_done) resolve(d, false);
        else if (d->stream_ns - d->pending_from_ns >= d->cfg.pending_ns) resolve(d, true);
        lost_flush(d);
        return;
    }
    process(d, rec, ts);
    lost_flush(d);
}

void etw_decode_tick(EtwDecoder *d, uint64_t now_ns, const EtwDecodeSink *sink)
{
    d->sink = sink;
    d->step_loss_sent = false;
    if (d->fed || !d->ticked) {
        d->fed = false;
        d->ticked = true;
        d->quiet_since = now_ns;
    } else if (!d->pending && now_ns - d->quiet_since >= d->cfg.quiet_ns) {
        /* quiet stream: nothing more is coming for what is held */
        give_up_all(d, GIVE_QUIET);
        inserts_out(d, 0, true);
    }
    lost_flush(d);
}

void etw_decode_set_target(EtwDecoder *d, uint32_t pid, const EtwDecodeSink *sink)
{
    d->sink = sink;
    d->cfg.pid = pid;
    DProc *p = proc_make(d, pid);
    if (d->cfg.mode != CAPTURE_LAUNCHED) {
        if (p) p->traced = 1;
    } else if (!d->pending && p && p->live && !p->traced) {
        /* the pending start was forced and the target's Process/Start is
         * already decoded: it is traced from now on (its exe and ntdll
         * went by untraced) */
        p->traced = 1;
    } else {
        /* the pid is the target's from its Process/Start on; records of the
         * pid before it belong to a previous holder (pid reuse) */
        d->await_start = true;
    }
    if (d->pending && d->rd_done) resolve(d, false);
    drain(d);
    lost_flush(d);
}

void etw_decode_counters(EtwDecoder *d, uint64_t qpc, const EtwCounters *c, const EtwDecodeSink *sink)
{
    d->sink = sink;
    /* the counters only grow; a smaller value is a new baseline, not a loss */
    uint64_t ev = c->events_lost >= d->events_lost ? c->events_lost - d->events_lost : 0;
    uint64_t rb = c->rt_buffers_lost >= d->rt_buffers_lost ? c->rt_buffers_lost - d->rt_buffers_lost : 0;
    /* A lost log buffer is a lost buffer too (which counter a real-time
     * session's overflow raises is not settled live yet) */
    rb += c->log_buffers_lost >= d->log_buffers_lost ? c->log_buffers_lost - d->log_buffers_lost : 0;
    d->events_lost = c->events_lost;
    d->rt_buffers_lost = c->rt_buffers_lost;
    d->log_buffers_lost = c->log_buffers_lost;
    if (!ev && !rb) return;
    EventLost l;
    memset(&l, 0, sizeof l);
    l.h.size = sizeof l;
    l.h.type = EVENT_LOST;
    l.time_ns = to_ns(d, qpc);
    l.count = ev;
    l.cpu = UINT32_MAX;
    /* a lost buffer held an unknown number of events */
    l.flags = LOST_IN_KERNEL | (rb ? 0 : LOST_COUNT_KNOWN);
    d->stats.counter_losses++;
    etw_decode_insert(d, &l.h, sink);
}

void etw_decode_insert(EtwDecoder *d, const RecordHeader *rec, const EtwDecodeSink *sink)
{
    d->sink = sink;
    if (!rec || rec->size < sizeof(RecordHeader) + 8 || (rec->size & (RECORD_ALIGN - 1)) ||
        rec->size > RECORD_SIZE_MAX || rec->size + sizeof(InsSlot) > d->ins.cap) {
        d->stats.inserts_dropped++;
        return;
    }
    uint32_t len = (uint32_t)sizeof(InsSlot) + rec->size, off;
    while ((off = ring_alloc(&d->ins, len)) == NONE) {
        /* full: the oldest goes now */
        InsSlot *s = ins_at(d, d->ins.head);
        uint32_t slen = s->len;
        d->stats.inserts_forced++;
        emit_out(d, (RecordHeader *)(void *)(s + 1));
        ring_pop(&d->ins, slen);
    }
    if (rec->type == EVENT_CAPTURE_STATE && rec->size >= sizeof(EventCaptureState)) {
        const EventCaptureState *cs = (const EventCaptureState *)(const void *)rec;
        uint64_t t = rec_time(rec);
        if (cs->state == CAPTURE_PAUSED && !d->pause_open) {
            if (d->npause == PAUSE_IV) {
                memmove(d->pause_from, d->pause_from + 1, (PAUSE_IV - 1) * sizeof d->pause_from[0]);
                memmove(d->pause_to, d->pause_to + 1, (PAUSE_IV - 1) * sizeof d->pause_to[0]);
                d->npause--;
            }
            d->pause_from[d->npause] = t;
            d->pause_to[d->npause] = UINT64_MAX;
            d->npause++;
            d->pause_open = true;
        } else if (cs->state == CAPTURE_RUNNING && d->pause_open) {
            d->pause_to[d->npause - 1] = t;
            d->pause_open = false;
        }
    }
    InsSlot *s = ins_at(d, off);
    s->len = len;
    s->reserved = 0;
    s->time_ns = rec_time(rec);

    memcpy(s + 1, rec, rec->size);
    if (d->flushed) inserts_out(d, 0, true); /* after flush: at once (EVENT_CAPTURE_STOPPED) */
    else drain(d);
    lost_flush(d);
}

void etw_decode_flush(EtwDecoder *d, const EtwDecodeSink *sink)
{
    d->sink = sink;
    if (d->pending) resolve(d, true);
    give_up_all(d, GIVE_FLUSH);
    inserts_out(d, 0, true);
    d->flushed = true;
    lost_flush(d);
}

uint32_t etw_decode_ended(const EtwDecoder *d)
{
    return d->ended;
}

void etw_decode_stats(const EtwDecoder *d, EtwDecodeStats *out)
{
    *out = d->stats;
}
