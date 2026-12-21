/* kd_buf batches to plan 4.6 events (T1e). See decode.h for what is emitted
 * and the contract with the backend.
 *
 * Event layouts, all from the spike (tools/spike/kperf_spike.c handle_event)
 * and the R1/R2 reports:
 * - PERF_GENERIC start: arg1 what was sampled, arg2 action id
 *   (osfmk/kperf/action.c kperf_sample_internal).
 * - CS_UHDR: arg1 flags, arg2 user frames including the fixup value (the link
 *   register on arm64), arg4 async frames; CS_UDATA: four frames per record
 *   (osfmk/kperf/callstack.c kperf_ucallstack_log).
 * - PERF_LZ_WAITSAMPLE: arg1 wait time in ticks, logged by the thread that
 *   waited as it comes back on CPU (osfmk/kperf/lazy.c).
 * - MACH_SCHED / MACH_STACK_HANDOFF: arg1 reason, arg2 incoming tid, logged
 *   by the outgoing thread (osfmk/kern/sched_prim.c thread_invoke).
 * - MACH_MAKE_RUNNABLE: arg1 woken tid, logged by the waker
 *   (osfmk/kern/sched_prim.c thread_go).
 * - DBG_MACH_EXCP_INTR START/END bracket interrupt handling on the record's
 *   CPU (osfmk/arm64/sleh.c), R2.
 * - TRACE_DATA_NEWTHREAD arg1 tid, arg2 pid; EXEC arg1 pid, arg5 new tid;
 *   THREAD_TERMINATE arg1 tid (osfmk/kern/thread.c, bsd/kern/kern_exec.c), R1.
 * - TRACE_LOST_EVENTS arg1 1 = one CPU's gap (the record's cpuid), 0 = wrap
 *   (bsd/kern/kdebug.c), R1. */
#include "capture/macos/decode.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "base/arena.h"

#define ARENA_RESERVE ((size_t)256 << 20)
#define BUCKETS       (1u << 14) /* thread hash chains, power of two */
#define CPUS_MAX      1024u      /* interrupt brackets kept for cpuid below this */
#define SAMPLE_MAX    (sizeof(EventSample) + STACK_FRAMES_MAX * sizeof(uint64_t))

/* -------------------------------------------------------------- threads */

enum { ST_NONE, ST_AWAIT_GEN, ST_AWAIT_HDR, ST_DATA };

typedef struct DThread DThread;
struct DThread {
    DThread *next;        /* hash chain, or free list */
    uint64_t tid;
    uint64_t created;     /* ticks of NEWTHREAD or EXEC; 0 when not seen */
    uint64_t lz_time;     /* ticks of the last PERF_LZ_WAITSAMPLE */
    uint64_t lz_wait;     /* its wait, ticks */
    uint32_t lz_epoch;    /* lost-record epoch it was seen in */
    uint32_t pid;         /* 0 unknown */
    bool     fresh;       /* created in the stream, no wait seen yet */
    bool     lz_valid;
    bool     lz_seen;     /* a wait record was accepted (R5) */
    bool     out_since_lz;/* it logged a switch-out since then (R5) */
    bool     lz_skip;     /* a duplicate wait record was dropped: its stack follows (R5) */
    bool     swallow;     /* the stack being assembled is that one */
    bool     lz_unknown;  /* that wait's duration is meaningless */
    /* the stack being assembled; it owns the ring slot at `slot` */
    uint8_t  st;
    uint32_t slot;
    uint32_t user, total, got;
    /* lifecycle (T1f) */
    uint8_t  tf;          /* TF_* */
    uint8_t  name_len;    /* bytes of name assembled so far */
    char     name[THREAD_NAME_MAX];
};

/* DThread.tf */
#define TF_ANNOUNCED 0x01u /* EVENT_THREAD_CREATED sent (or seeded) */
#define TF_PENDING   0x02u /* exec-copy thread (NEWTHREAD arg3 = 1) before its EXEC */
#define TF_GONE      0x04u /* its image was replaced by an exec: it no longer counts */
#define TF_IDLE      0x08u /* a CPU's idle thread (it logged MACH_IDLE): sent as tid 0 */
#define TF_GUESSED   0x10u /* pid taken from a kperf stack, not from the kernel */
#define TF_CHECK     0x20u /* runs an exec's new image whose set-id check waits for it */

/* A process, for every pid seen in a thread's records (R1: a child is a pid
 * with no live thread and an unseen unique id). Never freed; pids are reused
 * in place. */
typedef struct DProc DProc;
struct DProc {
    DProc   *next;     /* hash chain */
    uint64_t uniq;     /* unique id (NEWTHREAD arg4), 0 when not seen */
    uint32_t pid;
    uint32_t parent;   /* traced children: the parent's pid */
    uint32_t live;     /* threads of its current image in the table */
    uint8_t  traced;   /* the target, or a followed child */
    uint8_t  excluded; /* became set-id (or unreadable) at an exec: nothing more is sent */
    uint8_t  exited;
    /* an exec whose set-id check waits for the new image to run (on_exec) */
    uint8_t  checking; /* nothing of it is forwarded meanwhile */
    uint8_t  spawn;    /* plain posix_spawn: no new thread to announce */
    uint64_t check_tid;     /* the thread that runs the new image */
    uint64_t check_ns;      /* the exec's time */
    uint64_t check_slot;    /* its SLOT_CHECK place in the ring (id << 32 | offset), 0 = none */
};

#define PROC_BUCKETS 1024u

/* ----------------------------------------------------------------- ring */

/* Records held back while an earlier stack is unfinished. A byte ring of
 * slots; a slot is a header and one record. A pending slot is a sample being
 * assembled in place, reserved at full size. */
enum { SLOT_READY, SLOT_PENDING, SLOT_DEAD, SLOT_HELD /* an exec's place for the on-disk dyld (T1h) */,
       SLOT_CHECK /* an exec's place for its PROCESS_EXEC or exclusion, until the set-id check (T1f) */ };

typedef struct {
    uint32_t len;     /* whole slot, header included, multiple of 8 */
    uint32_t state;
    uint64_t tid;     /* SLOT_PENDING: the owning thread */
    uint64_t time_ns; /* SLOT_PENDING: the sample's time, for the hold limit */
} Slot;

struct Decoder {
    DecodeConfig cfg;
    Arena        arena;
    DecodeStats  stats;
    uint64_t     last_ns;   /* time of the last emitted record */
    uint64_t     newest_ns; /* latest kd_buf time seen */
    uint32_t     epoch;     /* bumped by every lost-events record */
    DThread    **buckets;
    DThread     *free_threads;
    uint8_t     *ring;
    uint32_t     cap, head, tail, used, wrap_at;
    uint8_t      in_intr[CPUS_MAX];
    DyldState   *dyld;      /* module events (T1h, decode_dyld.c) */
    uint32_t     hold_seq;  /* SLOT_HELD ids, in Slot.tid */
    DProc      **procs;     /* lifecycle (T1f): PROC_BUCKETS chains */
    bool         seeded;    /* decode_seed_done was called */
    uint32_t     ended;     /* decode_ended's answer */
    uint32_t     checking;  /* processes with an exec check pending */
    uint64_t     check_deadline; /* the earliest pending check's exec + DECODE_HOLD_NS */
};

static uint64_t to_ns(const Decoder *d, uint64_t ticks)
{
    return kd_ticks_to_ns(ticks, d->cfg.tb_numer, d->cfg.tb_denom);
}

static DThread **bucket(Decoder *d, uint64_t tid)
{
    return &d->buckets[(tid * 0x9e3779b97f4a7c15ull) >> 50 & (BUCKETS - 1)];
}

static DThread *thread_find(Decoder *d, uint64_t tid, bool create)
{
    DThread **b = bucket(d, tid);
    for (DThread *t = *b; t; t = t->next)
        if (t->tid == tid) return t;
    if (!create || tid == 0) return NULL;
    DThread *t = d->free_threads;
    if (t) d->free_threads = t->next;
    else t = arena_push(&d->arena, sizeof *t);
    if (!t) return NULL; /* out of address space: the thread stays unknown */
    memset(t, 0, sizeof *t);
    t->tid = tid;
    t->next = *b;
    *b = t;
    return t;
}

static DProc *proc_get(const Decoder *d, uint32_t pid)
{
    for (DProc *p = d->procs[(pid * 0x9e3779b1u) >> 22 & (PROC_BUCKETS - 1)]; p; p = p->next)
        if (p->pid == pid) return p;
    return NULL;
}

static DProc *proc_make(Decoder *d, uint32_t pid)
{
    DProc *p = proc_get(d, pid);
    if (p || pid == 0) return p;
    p = arena_push(&d->arena, sizeof *p);
    if (!p) return NULL;
    memset(p, 0, sizeof *p);
    p->pid = pid;
    DProc **b = &d->procs[(pid * 0x9e3779b1u) >> 22 & (PROC_BUCKETS - 1)];
    p->next = *b;
    *b = p;
    return p;
}

/* A thread of a traced process that is not excluded: its samples, switches
 * and wake-ups are forwarded (T1f). */
static bool is_target(const Decoder *d, const DThread *t)
{
    if (!t || !t->pid || (t->tf & (TF_PENDING | TF_GONE))) return false;
    const DProc *p = proc_get(d, t->pid);
    return p && p->traced && !p->excluded && !p->checking;
}

static uint32_t pid_of(const DThread *t)
{
    return t ? t->pid : 0;
}

/* The pid sent for a thread of any process; 0 for an excluded one (T1f). */
static uint32_t wire_pid(const Decoder *d, const DThread *t)
{
    if (!t || !t->pid) return 0;
    const DProc *p = proc_get(d, t->pid);
    return p && (p->excluded || p->checking) ? 0 : t->pid; /* checking: maybe set-id already */
}

/* The tid sent: 0 for an idle thread (events.h) and for a thread of an
 * excluded process or one whose exec check is pending. */
static uint64_t wire_tid(const Decoder *d, const DThread *t, uint64_t tid)
{
    if (!t) return tid;
    if ((t->tf & TF_IDLE) && !t->pid) return 0;
    return t->pid && !wire_pid(d, t) ? 0 : tid;
}

/* A thread counts in its process's `live` while it has a pid and is neither
 * pending nor gone; every change of those goes between these two. */
static void live_drop(Decoder *d, DThread *t)
{
    if (!t->pid || (t->tf & (TF_PENDING | TF_GONE))) return;
    DProc *p = proc_get(d, t->pid);
    if (p && p->live) p->live--;
}

static void live_add(Decoder *d, DThread *t)
{
    if (!t->pid || (t->tf & (TF_PENDING | TF_GONE))) return;
    DProc *p = proc_make(d, t->pid);
    if (p) p->live++;
}

/* --------------------------------------------------------------- output */

static void emit(Decoder *d, RecordHeader *rec, const DecodeSink *sink)
{
    uint64_t t;
    memcpy(&t, (uint8_t *)rec + sizeof(RecordHeader), 8);
    if (t < d->last_ns) {
        t = d->last_ns;
        memcpy((uint8_t *)rec + sizeof(RecordHeader), &t, 8);
    }
    d->last_ns = t;
    d->stats.emitted++;
    sink->emit(sink->ctx, rec);
}

static Slot *slot_at(Decoder *d, uint32_t off)
{
    return (Slot *)(void *)(d->ring + off);
}

static EventSample *slot_sample(Decoder *d, uint32_t off)
{
    return (EventSample *)(void *)(d->ring + off + sizeof(Slot));
}

/* Drop a pending slot and forget it in its thread. */
static void slot_kill(Decoder *d, uint32_t off)
{
    Slot *s = slot_at(d, off);
    s->state = SLOT_DEAD;
    DThread *t = thread_find(d, s->tid, false);
    if (t && t->st != ST_NONE && t->slot == off) t->st = ST_NONE;
}

/* Drop the thread's unfinished stack, if any. A wait sample still waiting for
 * its PERF_GENERIC start is counted as dropped here (its wait record stays,
 * so on_gen_start rebuilds it if the stack still comes); the callers count
 * the other states as incomplete where that applies. */
static void thread_kill(Decoder *d, DThread *t)
{
    if (t->st == ST_NONE) return;
    if (t->st == ST_AWAIT_GEN) d->stats.stacks_dropped++;
    slot_at(d, t->slot)->state = SLOT_DEAD;
    t->st = ST_NONE;
}

/* Release the head slot: emit it if ready, drop it if pending. */
static void ring_pop(Decoder *d, const DecodeSink *sink)
{
    Slot *s = slot_at(d, d->head);
    if (s->state == SLOT_PENDING) {
        d->stats.stacks_dropped++;
        slot_kill(d, d->head);
    }
    if (s->state == SLOT_HELD) {
        s->state = SLOT_DEAD;
        dyld_hold_expired(d->dyld, s->tid);
    }
    if (s->state == SLOT_CHECK) s->state = SLOT_DEAD; /* T1f: the check then puts its record */
    if (s->state == SLOT_READY) emit(d, (RecordHeader *)(void *)(s + 1), sink);
    d->used -= s->len;
    d->head += s->len;
    if (d->used == 0) {
        d->head = d->tail = 0;
        d->wrap_at = d->cap;
    } else if (d->head >= d->wrap_at) {
        d->head = 0;
        d->wrap_at = d->cap;
    }
}

/* Emit from the head until a pending slot younger than the hold limit;
 * everything when all is set. */
static void ring_release(Decoder *d, const DecodeSink *sink, bool all)
{
    while (d->used) {
        Slot *s = slot_at(d, d->head);
        if ((s->state == SLOT_PENDING || s->state == SLOT_HELD || s->state == SLOT_CHECK) && !all &&
            s->time_ns + DECODE_HOLD_NS > d->newest_ns)
            break;
        ring_pop(d, sink);
    }
}

/* A slot of `size` bytes (header included, multiple of 8) at the tail; the
 * oldest slots are released, pending or not, when the ring is full. Returns
 * its offset. */
static uint32_t ring_alloc(Decoder *d, uint32_t size, const DecodeSink *sink)
{
    for (;;) {
        if (d->used == 0) {
            d->head = d->tail = 0;
            d->wrap_at = d->cap;
        }
        uint32_t off = UINT32_MAX;
        if (d->tail > d->head || d->used == 0) {
            if (d->cap - d->tail >= size) {
                off = d->tail;
            } else if (d->head >= size) {
                d->wrap_at = d->tail;
                off = 0;
            }
        } else if (d->head - d->tail >= size) { /* tail behind head; equal means full */
            off = d->tail;
        }
        if (off != UINT32_MAX) {
            Slot *s = slot_at(d, off);
            memset(s, 0, sizeof *s);
            s->len = size;
            d->tail = off + size;
            d->used += size;
            return off;
        }
        ring_pop(d, sink);
    }
}

/* Emit now when nothing is held, else queue behind what is. */
static void put(Decoder *d, const RecordHeader *rec, const DecodeSink *sink)
{
    if (d->used == 0) {
        emit(d, (RecordHeader *)rec, sink);
        return;
    }
    uint32_t off = ring_alloc(d, (uint32_t)(sizeof(Slot) + rec->size), sink);
    Slot *s = slot_at(d, off);
    s->state = SLOT_READY;
    memcpy(s + 1, rec, rec->size);
}

/* Drop every unfinished stack (a lost-events record, flush). */
static void kill_all_pending(Decoder *d)
{
    uint32_t off = d->head, left = d->used;
    while (left) {
        if (off >= d->wrap_at) off = 0;
        Slot *s = slot_at(d, off);
        if (s->state == SLOT_PENDING) {
            d->stats.stacks_dropped++;
            slot_kill(d, off);
        }
        left -= s->len;
        off += s->len;
    }
}

/* ------------------------------------------------- module events (T1h) */

/* decode_dyld.c's view of the ring: put a record, hold a place (a SLOT_HELD
 * slot, id in Slot.tid, holding later records like a pending stack), fill it. */
typedef struct {
    Decoder          *d;
    const DecodeSink *sink;
} DyldCtx;

static void dyld_put(void *ctx, const RecordHeader *rec)
{
    DyldCtx *c = ctx;
    put(c->d, rec, c->sink);
}

static uint64_t dyld_hold(void *ctx, uint64_t time_ns, uint32_t bytes)
{
    DyldCtx *c = ctx;
    Decoder *d = c->d;
    uint32_t size = (uint32_t)RECORD_PAD(sizeof(Slot) + bytes);
    if (size > d->cap / 2) return 0;
    uint32_t off = ring_alloc(d, size, c->sink);
    Slot *s = slot_at(d, off);
    s->state = SLOT_HELD;
    if (++d->hold_seq == 0) d->hold_seq = 1;
    s->tid = d->hold_seq;
    s->time_ns = time_ns;
    return (uint64_t)d->hold_seq << 32 | off;
}

/* The held slot is looked up by walking the ring, so a slot released since
 * (expired) is never mistaken for it. */
static bool dyld_fill(void *ctx, uint64_t hold, const RecordHeader *rec)
{
    Decoder *d = ((DyldCtx *)ctx)->d;
    uint32_t want = (uint32_t)hold, id = (uint32_t)(hold >> 32);
    uint32_t off = d->head, left = d->used;
    while (left) {
        if (off >= d->wrap_at) off = 0;
        Slot *s = slot_at(d, off);
        if (off == want) {
            if (s->state != SLOT_HELD || s->tid != id) return false;
            if (!rec || sizeof(Slot) + rec->size > s->len) {
                s->state = SLOT_DEAD;
                return false;
            }
            memcpy(s + 1, rec, rec->size);
            s->state = SLOT_READY;
            return true;
        }
        left -= s->len;
        off += s->len;
    }
    return false;
}

static DyldOut dyld_out(DyldCtx *c)
{
    DyldOut o = { dyld_put, dyld_hold, dyld_fill, c };
    return o;
}

/* --------------------------------------------------------------- stacks */

/* Reserve the sample's slot for thread t. */
static void stack_open(Decoder *d, DThread *t, uint64_t time_ns, uint32_t cpu, SampleKind kind,
                       uint64_t wait_ns, bool wait_unknown, uint8_t st, const DecodeSink *sink)
{
    thread_kill(d, t);
    t->swallow = false;
    uint32_t off = ring_alloc(d, (uint32_t)(sizeof(Slot) + SAMPLE_MAX), sink);
    Slot *s = slot_at(d, off);
    s->state = SLOT_PENDING;
    s->tid = t->tid;
    s->time_ns = time_ns;
    EventSample *e = slot_sample(d, off);
    memset(e, 0, sizeof *e);
    e->h.type = EVENT_SAMPLE;
    e->time_ns = time_ns;
    e->tid = t->tid;
    e->cpu = cpu;
    e->kind = (uint16_t)kind;
    if (kind == SAMPLE_WAIT) {
        if (wait_unknown) e->flags |= SAMPLE_WAIT_UNKNOWN;
        else e->wait_ns = wait_ns;
    }
    t->slot = off;
    t->st = st;
}

/* All data is in: frames leaf first, without the fixup value (kept as lr),
 * without the null that ends the walk, pointer-auth bits stripped. */
static void stack_finish(Decoder *d, DThread *t)
{
    if (!is_target(d, t)) { /* T1f: not traced (or kperf's filter let it through) */
        d->stats.samples_filtered++;
        thread_kill(d, t);
        return;
    }
    if (t->swallow) { /* the stack of a dropped duplicate wait record (R5) */
        thread_kill(d, t);
        return;
    }
    EventSample *e = slot_sample(d, t->slot);
    uint32_t n = t->user > 0 ? t->user - 1 : 0;
    if (n > STACK_FRAMES_MAX) {
        n = STACK_FRAMES_MAX;
        e->flags |= SAMPLE_TRUNCATED;
    }
    while (n > 0 && e->frames[n - 1] == 0) n--;
    if (n == 0) {
        d->stats.stacks_empty++;
        thread_kill(d, t);
        return;
    }
    for (uint32_t i = 0; i < n; i++) e->frames[i] &= KD_USER_ADDR_MASK;
    e->frame_count = n;
    e->h.size = (uint32_t)RECORD_PAD(sizeof *e + n * sizeof(uint64_t));
    e->pid = t->pid ? t->pid : d->cfg.pid;
    if (e->flags & SAMPLE_TRUNCATED) d->stats.stacks_truncated++;
    if (e->kind == SAMPLE_WAIT) {
        d->stats.samples_wait++;
        if (e->flags & SAMPLE_WAIT_UNKNOWN) d->stats.waits_unknown++;
    } else {
        d->stats.samples_on_cpu++;
    }
    slot_at(d, t->slot)->state = SLOT_READY;
    t->st = ST_NONE;
}

static void stack_data(Decoder *d, DThread *t, uint64_t v)
{
    EventSample *e = slot_sample(d, t->slot);
    uint32_t i = t->got++;
    if (t->user > 0 && i == t->user - 1) e->lr = v & KD_USER_ADDR_MASK;
    else if (i < t->user && i < STACK_FRAMES_MAX) e->frames[i] = v; /* async frames are skipped */
}

/* ----------------------------------------------------------------- events */

static void on_lz_wait(Decoder *d, const KdBuf *ev, const DecodeSink *sink)
{
    DThread *t = thread_find(d, ev->arg5, true);
    if (!t) return;
    /* R5: xnu logs a second wait record when a thread is re-selected onto
     * itself; a thread with no switch-out since its previous one did not wait.
     * Not decided by comparing wait values (legitimate pairs match to the tick). */
    if (t->lz_seen && !t->out_since_lz && t->lz_epoch == d->epoch) {
        if (is_target(d, t)) d->stats.lz_spurious++;
        t->lz_skip = true; /* the stack the kernel pends for it is dropped too */
        return;
    }
    if (t->st >= ST_AWAIT_HDR) d->stats.stacks_incomplete++;
    thread_kill(d, t);
    t->lz_seen = true;
    t->out_since_lz = false;
    t->lz_skip = false;
    /* A new thread's first wait runs from tick 0 (about the uptime): plan
     * 5.4.2. Also refuse any wait that began before the thread existed. */
    t->lz_unknown = t->fresh || ev->arg1 >= ev->timestamp || (t->created && ev->timestamp - ev->arg1 < t->created);
    t->fresh = false;
    t->lz_time = ev->timestamp;
    t->lz_wait = ev->arg1;
    t->lz_epoch = d->epoch;
    t->lz_valid = true;
    /* For a known target thread the sample's place is here, so it is in
     * time order; the stack follows at the return to user. The wait record
     * stays valid: if this slot is dropped (the thread is switched out first;
     * kperf's user sample is a per-thread AST that can still come later),
     * on_gen_start rebuilds the sample from it. */
    if (is_target(d, t))
        stack_open(d, t, to_ns(d, ev->timestamp), ev->cpuid, SAMPLE_WAIT, to_ns(d, ev->arg1), t->lz_unknown,
                   ST_AWAIT_GEN, sink);
}

static void on_gen_start(Decoder *d, const KdBuf *ev, const DecodeSink *sink)
{
    uint32_t action = (uint32_t)ev->arg2;
    if (action != d->cfg.action_timer && action != d->cfg.action_wait) return;
    DThread *t = thread_find(d, ev->arg5, true);
    if (!t) return;
    if (action == d->cfg.action_wait && t->st == ST_AWAIT_GEN) {
        t->st = ST_AWAIT_HDR;
        t->lz_valid = false; /* consumed */
        return;
    }
    if (t->st >= ST_AWAIT_HDR) d->stats.stacks_incomplete++;
    if (action == d->cfg.action_timer) {
        stack_open(d, t, to_ns(d, ev->timestamp), ev->cpuid, SAMPLE_ON_CPU, 0, false, ST_AWAIT_HDR, sink);
        return;
    }
    /* A wait stack of a thread not known as the target's when it waited, or
     * whose slot was dropped before this start (it then lands behind later
     * records and its time is raised on output). */
    bool have = t->lz_valid && t->lz_epoch == d->epoch;
    bool skip = t->lz_skip;
    t->lz_skip = false;
    stack_open(d, t, to_ns(d, have ? t->lz_time : ev->timestamp), ev->cpuid, SAMPLE_WAIT,
               have ? to_ns(d, t->lz_wait) : 0, !have || t->lz_unknown, ST_AWAIT_HDR, sink);
    t->swallow = skip;
    t->lz_valid = false;
}

static void on_header(Decoder *d, const KdBuf *ev, const DecodeSink *sink)
{
    DThread *t = thread_find(d, ev->arg5, true);
    if (!t) return;
    if (t->st != ST_AWAIT_HDR) {
        /* no PERF_GENERIC start before it: an on-CPU sample, as the spike */
        if (t->st == ST_DATA) d->stats.stacks_incomplete++;
        stack_open(d, t, to_ns(d, ev->timestamp), ev->cpuid, SAMPLE_ON_CPU, 0, false, ST_AWAIT_HDR, sink);
    }
    /* kperf samples only the target's pid, but anyone can log a CS_UHDR:
     * believed only for an attach with no thread map (T1f) */
    if (!t->pid && d->cfg.mode != CAPTURE_LAUNCHED && !d->seeded) {
        t->pid = d->cfg.pid;
        t->tf |= TF_GUESSED;
        live_add(d, t);
    }
    if (ev->arg1 & KD_CALLSTACK_TRUNCATED) slot_sample(d, t->slot)->flags |= SAMPLE_TRUNCATED;
    uint64_t user = ev->arg2, total = ev->arg2 + ev->arg4;
    t->user = user > UINT32_MAX ? UINT32_MAX : (uint32_t)user;
    t->total = total > UINT32_MAX || total < user ? UINT32_MAX : (uint32_t)total;
    t->got = 0;
    t->st = ST_DATA;
    if (t->total == 0) stack_finish(d, t);
}

static void on_data(Decoder *d, const KdBuf *ev)
{
    DThread *t = thread_find(d, ev->arg5, false);
    if (!t || t->st != ST_DATA) return;
    uint64_t v[4] = { ev->arg1, ev->arg2, ev->arg3, ev->arg4 };
    for (int i = 0; i < 4 && t->got < t->total; i++) stack_data(d, t, v[i]);
    if (t->got == t->total) stack_finish(d, t);
}

static void on_switch(Decoder *d, const KdBuf *ev, const DecodeSink *sink)
{
    if (ev->cpuid < CPUS_MAX) d->in_intr[ev->cpuid] = 0; /* no switch inside a handler (R2) */
    DThread *out = thread_find(d, ev->arg5, false);
    DThread *in = thread_find(d, ev->arg2, false);
    if (out) {
        if (out->st >= ST_AWAIT_HDR) d->stats.stacks_incomplete++;
        thread_kill(d, out); /* a wait it came back from was not sampled */
        if (ev->arg2 != ev->arg5) out->out_since_lz = true;
    }
    if (!is_target(d, out) && !is_target(d, in)) return;
    EventContextSwitch e;
    memset(&e, 0, sizeof e);
    e.h.size = sizeof e;
    e.h.type = EVENT_CONTEXT_SWITCH;
    e.time_ns = to_ns(d, ev->timestamp);
    e.out_tid = wire_tid(d, out, ev->arg5);
    e.in_tid = wire_tid(d, in, ev->arg2);
    e.cpu = ev->cpuid;
    e.reason = (ev->arg1 & KD_SCHED_PREEMPTED) ? SWITCH_PREEMPTED : SWITCH_VOLUNTARY;
    d->stats.switches++;
    put(d, &e.h, sink);
}

static void on_wakeup(Decoder *d, const KdBuf *ev, const DecodeSink *sink)
{
    DThread *woken = thread_find(d, ev->arg1, false);
    if (!is_target(d, woken)) return;
    EventWakeup e;
    memset(&e, 0, sizeof e);
    e.h.size = sizeof e;
    e.h.type = EVENT_WAKEUP;
    e.time_ns = to_ns(d, ev->timestamp);
    e.woken_tid = ev->arg1;
    e.woken_pid = woken->pid;
    DThread *waker = thread_find(d, ev->arg5, false);
    e.waker_tid = wire_tid(d, waker, ev->arg5);
    e.waker_pid = wire_pid(d, waker);
    e.cpu = ev->cpuid;
    if (ev->cpuid < CPUS_MAX && d->in_intr[ev->cpuid]) {
        e.flags = WAKEUP_IN_INTERRUPT;
        d->stats.wakeups_in_interrupt++;
    }
    d->stats.wakeups++;
    put(d, &e.h, sink);
}

static void lost_recheck(Decoder *d, uint64_t time_ns, const DecodeSink *sink);

static void on_lost(Decoder *d, const KdBuf *ev, const DecodeSink *sink)
{
    d->stats.lost_records++;
    d->epoch++;
    kill_all_pending(d);
    dyld_lost(d->dyld);
    lost_recheck(d, to_ns(d, ev->timestamp), sink); /* T1f: an exec may be in the gap */
    bool one_cpu = ev->arg1 == 1;
    if (one_cpu && ev->cpuid < CPUS_MAX) d->in_intr[ev->cpuid] = 0;
    else if (!one_cpu) memset(d->in_intr, 0, sizeof d->in_intr);
    EventLost e;
    memset(&e, 0, sizeof e);
    e.h.size = sizeof e;
    e.h.type = EVENT_LOST;
    e.time_ns = to_ns(d, ev->timestamp);
    e.cpu = one_cpu ? ev->cpuid : UINT32_MAX;
    e.flags = LOST_IN_KERNEL;
    put(d, &e.h, sink);
}

/* ------------------------------------------------------ lifecycle (T1f) */

static void put_thread_event(Decoder *d, uint16_t type, uint64_t time_ns, const DThread *t, const DecodeSink *sink)
{
    EventThreadCreated e;
    memset(&e, 0, sizeof e);
    e.h.size = sizeof e;
    e.h.type = type;
    e.time_ns = time_ns;
    e.tid = t->tid;
    e.pid = t->pid;
    if (type == EVENT_THREAD_CREATED) d->stats.threads_created++;
    else d->stats.threads_exited++;
    put(d, &e.h, sink);
}

/* The target ended: it exited and so did every followed child, or it was
 * excluded. */
static void update_ended(Decoder *d)
{
    if (d->ended) return;
    const DProc *target = proc_get(d, d->cfg.pid);
    if (!target) return;
    if (target->excluded) {
        d->ended = STOP_SETID;
        return;
    }
    if (!target->exited) return;
    for (uint32_t b = 0; b < PROC_BUCKETS; b++)
        for (const DProc *p = d->procs[b]; p; p = p->next)
            if (p->traced && !p->exited && !p->excluded) return;
    d->ended = STOP_TARGET_EXITED;
}

/* Fails closed (plan 4.6 "Set-id processes are never forwarded"): true only
 * when the live process reads as the user's, not set-id tainted, and is the
 * process the stream names (same unique id). */
static bool proc_belongs(const Decoder *d, const DProc *p, KdProcInfo *info)
{
    memset(info, 0, offsetof(KdProcInfo, path));
    if (d->cfg.offline) return true;
    uint32_t uid = d->cfg.uid;
    if (!d->cfg.proc_info || uid == 0 || p->pid > 0x7fffffffu) return false;
    if (d->cfg.proc_info(d->cfg.proc_ctx, (int32_t)p->pid, info) != 0) return false;
    if (info->ruid != uid || info->euid != uid || info->svuid != uid) return false;
    if (info->flags & KD_PROC_SUGID) return false;
    if (!p->uniq || info->uniqueid != p->uniq) return false; /* unknown (a lost NEWTHREAD) fails too */
    if (info->path_len > KD_PROC_PATH_MAX) info->path_len = KD_PROC_PATH_MAX;
    return true;
}

/* The SLOT_CHECK place reserved at an exec (id << 32 | offset), found by
 * walking the ring so that a place released since is never mistaken for it. */
static uint64_t check_hold(Decoder *d, uint64_t time_ns, const DecodeSink *sink)
{
    uint32_t size = (uint32_t)RECORD_PAD(sizeof(Slot) + sizeof(EventProcessExec) + KD_PROC_PATH_MAX);
    if (size > d->cap / 2) return 0;
    uint32_t off = ring_alloc(d, size, sink);
    Slot *s = slot_at(d, off);
    s->state = SLOT_CHECK;
    if (++d->hold_seq == 0) d->hold_seq = 1;
    s->tid = d->hold_seq;
    s->time_ns = time_ns;
    return (uint64_t)d->hold_seq << 32 | off;
}

/* Fill the process's place with rec, or put rec at the tail when the place
 * is gone (the ring was full). */
static void check_place(Decoder *d, DProc *p, const RecordHeader *rec, const DecodeSink *sink)
{
    uint64_t hold = p->check_slot;
    p->check_slot = 0;
    uint32_t want = (uint32_t)hold, id = (uint32_t)(hold >> 32), off = d->head, left = d->used;
    while (hold && left) {
        if (off >= d->wrap_at) off = 0;
        Slot *s = slot_at(d, off);
        if (off == want) {
            if (s->state != SLOT_CHECK || s->tid != id || sizeof(Slot) + rec->size > s->len) break;
            memcpy(s + 1, rec, rec->size);
            s->state = SLOT_READY;
            return;
        }
        left -= s->len;
        off += s->len;
    }
    put(d, rec, sink);
}

static void exclude(Decoder *d, DProc *p, uint64_t time_ns, const DecodeSink *sink)
{
    p->excluded = 1;
    d->stats.setid_excluded++;
    uint64_t rec[(sizeof(EventMessage) + 160) / 8];
    EventMessage *e = (EventMessage *)(void *)rec;
    memset(rec, 0, sizeof rec);
    int n = snprintf(e->text, sizeof rec - sizeof *e,
                     "process %u became set-id, or its credentials could not be read, at an exec; "
                     "nothing more of it is recorded", p->pid);
    if (n < 0) n = 0;
    if ((size_t)n >= sizeof rec - sizeof *e) n = (int)(sizeof rec - sizeof *e - 1);
    memset(e->text + n, 0, sizeof rec - sizeof *e - (size_t)n);
    e->h.size = (uint32_t)RECORD_PAD(sizeof *e + (size_t)n);
    e->h.type = EVENT_MESSAGE;
    e->time_ns = time_ns;
    e->severity = SEVERITY_WARNING;
    e->code = MESSAGE_SETID_EXCLUDED;
    e->text_len = (uint32_t)n;
    e->pid = p->pid;
    check_place(d, p, &e->h, sink);
    update_ended(d);
}

/* The set-id check of an exec, made once the new image runs (on_exec):
 * PROCESS_EXEC in the place kept at the exec, then the new thread; or the
 * exclusion. may_pass false: the image was never seen running (fail closed). */
static void check_resolve(Decoder *d, DProc *p, bool may_pass, const DecodeSink *sink)
{
    p->checking = 0;
    d->checking--;
    DThread *t = thread_find(d, p->check_tid, false);
    if (t) t->tf &= (uint8_t)~TF_CHECK;
    KdProcInfo info;
    if (!may_pass || !proc_belongs(d, p, &info)) {
        exclude(d, p, p->check_ns, sink);
        return;
    }
    uint64_t rec[(sizeof(EventProcessExec) + KD_PROC_PATH_MAX) / 8 + 1];
    EventProcessExec *e = (EventProcessExec *)(void *)rec;
    memset(e, 0, sizeof *e);
    e->h.size = (uint32_t)RECORD_PAD(sizeof *e + info.path_len);
    e->h.type = EVENT_PROCESS_EXEC;
    e->time_ns = p->check_ns;
    e->pid = p->pid;
    e->path_len = info.path_len;
    memcpy(e->path, info.path, info.path_len);
    memset(e->path + info.path_len, 0, e->h.size - sizeof *e - info.path_len);
    check_place(d, p, &e->h, sink);
    if (!p->spawn && is_target(d, t) && !(t->tf & TF_ANNOUNCED)) {
        t->tf |= TF_ANNOUNCED;
        put_thread_event(d, EVENT_THREAD_CREATED, p->check_ns, t, sink);
    }
}

/* Every pending check whose exec is older than the hold limit at now_ns
 * (all of them when now_ns is UINT64_MAX): the new image was not seen
 * running in time, so the process is excluded. */
static void check_expire(Decoder *d, uint64_t now_ns, const DecodeSink *sink)
{
    d->check_deadline = UINT64_MAX;
    for (uint32_t b = 0; b < PROC_BUCKETS && d->checking; b++)
        for (DProc *p = d->procs[b]; p; p = p->next) {
            if (!p->checking) continue;
            if (now_ns == UINT64_MAX || p->check_ns + DECODE_HOLD_NS <= now_ns) check_resolve(d, p, false, sink);
            else if (p->check_ns + DECODE_HOLD_NS < d->check_deadline) d->check_deadline = p->check_ns + DECODE_HOLD_NS;
        }
}

/* Before each record while a check is pending: a record logged by the thread
 * that runs the new image (other than the exec's own, which name it in arg5
 * explicitly) means the kernel has switched the process to the new image. */
static void check_trigger(Decoder *d, const KdBuf *ev, const DecodeSink *sink)
{
    uint32_t id = ev->debugid & KDBG_EVENTID_MASK;
    if (id != KD_EV_EXEC && id != KD_EV_STRING_EXEC) {
        DThread *t = thread_find(d, ev->arg5, false);
        if (t && (t->tf & TF_CHECK)) {
            DProc *p = proc_get(d, t->pid);
            if (p && p->checking && p->check_tid == t->tid) check_resolve(d, p, true, sink);
        }
    }
    if (d->checking && to_ns(d, ev->timestamp) >= d->check_deadline) check_expire(d, to_ns(d, ev->timestamp), sink);
}

/* A lost-events record may hide an EXEC: a plain posix_spawn of a set-id
 * image keeps the spawned (traced, announced) thread, so every followed
 * child is checked again now. The read is made after the gap: a spawn sets
 * the credentials before its EXEC is logged, and an execve whose EXEC was
 * lost leaves its new thread pending (never forwarded) while the old image's
 * threads are the user's. The target is left to the backend's periodic
 * check. Fails closed like the exec check. */
static void lost_recheck(Decoder *d, uint64_t time_ns, const DecodeSink *sink)
{
    KdProcInfo info;
    for (uint32_t b = 0; b < PROC_BUCKETS; b++)
        for (DProc *p = d->procs[b]; p; p = p->next)
            if (p->traced && !p->excluded && !p->exited && !p->checking && p->pid != d->cfg.pid &&
                !proc_belongs(d, p, &info))
                exclude(d, p, time_ns, sink);
}

/* A pid's entry describes another process than before (pid reuse): forget
 * that the old one was traced. */
static void proc_restart(Decoder *d, DProc *p, const DecodeSink *sink)
{
    if (p->checking) check_resolve(d, p, false, sink);
    p->traced = p->excluded = p->exited = 0;
    p->parent = 0;
    p->uniq = 0;
}

/* NEWTHREAD: arg1 tid, arg2 pid (0 without a proc), arg3 1 for an exec copy,
 * arg4 unique id; logged by the creating thread (arg5). R1 section 3. */
static void on_new_thread(Decoder *d, const KdBuf *ev, const DecodeSink *sink)
{
    DThread *t = thread_find(d, ev->arg1, true);
    if (!t) return;
    if (!t->created) {
        t->created = ev->timestamp;
        t->fresh = true;
    }
    uint32_t pid = (uint32_t)ev->arg2;
    if (!pid) return;
    bool exec_copy = ev->arg3 != 0;
    /* A child: made by a traced thread whose pid the kernel gave, for a pid
     * with no live thread and a unique id not seen for it (a thread made in
     * an existing task through its port has both). */
    DThread *by = thread_find(d, ev->arg5, false);
    const DProc *old = proc_get(d, pid);
    bool child = !exec_copy && (d->cfg.flags & CAPTURE_FOLLOW_CHILDREN) && is_target(d, by) &&
                 !(by->tf & TF_GUESSED) && by->pid != pid &&
                 (!old || (old->live == 0 && old->uniq != ev->arg4 && (!old->traced || old->exited)));
    /* not a child, and the pid's entry is a process that exited or had another
     * unique id: a new, unrelated process has the pid (pid reuse) */
    DProc *p = proc_make(d, pid);
    if (p && !child && (p->exited || (ev->arg4 && p->uniq && p->uniq != ev->arg4))) proc_restart(d, p, sink);
    live_drop(d, t);
    t->pid = pid;
    t->tf = exec_copy ? TF_PENDING : 0;
    live_add(d, t);
    if (!p) return;
    if (ev->arg4) p->uniq = ev->arg4;
    uint64_t now = to_ns(d, ev->timestamp);
    if (child) {
        p->traced = 1;
        p->excluded = 0;
        p->exited = 0;
        p->parent = by->pid;
        EventProcessCreated e;
        memset(&e, 0, sizeof e);
        e.h.size = sizeof e;
        e.h.type = EVENT_PROCESS_CREATED;
        e.time_ns = now;
        e.pid = pid;
        e.parent_pid = by->pid;
        d->stats.processes_created++;
        put(d, &e.h, sink);
        DyldCtx c = { d, sink };
        DyldOut o = dyld_out(&c);
        dyld_fork(d->dyld, by->pid, pid, now, &o); /* the inherited images (T1h) */
    }
    if (!exec_copy && is_target(d, t)) {
        t->tf |= TF_ANNOUNCED;
        put_thread_event(d, EVENT_THREAD_CREATED, now, t, sink);
    }
}

/* EXEC: arg1 pid, arg5 the thread that runs the new image. For execve and
 * POSIX_SPAWN_SETEXEC that is the exec copy (a new tid) and every old thread
 * ends; for a plain posix_spawn it is the spawned thread, already live. */
static void on_exec(Decoder *d, const KdBuf *ev, const DecodeSink *sink)
{
    uint32_t pid = (uint32_t)ev->arg1;
    DThread *t = thread_find(d, ev->arg5, true);
    if (!t || !pid) return;
    if (!t->created) {
        t->created = ev->timestamp;
        t->fresh = true;
    }
    DProc *p = proc_make(d, pid);
    if (p && p->exited) proc_restart(d, p, sink); /* an exited process cannot exec: the pid was reused */
    if (p && p->checking) check_resolve(d, p, false, sink); /* exec again before the last image ran */
    bool traced = p && p->traced && !p->excluded;
    uint64_t now = to_ns(d, ev->timestamp);
    bool spawn = t->pid == pid && !(t->tf & (TF_PENDING | TF_GONE));
    if (!spawn) {
        if (traced) {
            for (uint32_t b = 0; b < BUCKETS; b++)
                for (DThread *u = d->buckets[b]; u; u = u->next) {
                    if (u == t || u->pid != pid || (u->tf & (TF_PENDING | TF_GONE))) continue;
                    if (is_target(d, u)) put_thread_event(d, EVENT_THREAD_EXITED, now, u, sink);
                    live_drop(d, u);
                    u->tf |= TF_GONE;
                }
        }
        live_drop(d, t);
        t->pid = pid;
        t->tf &= TF_IDLE;
        live_add(d, t);
    }
    if (!traced) return;
    d->stats.execs++;
    /* The set-id check waits (fails closed). TRACE_DATA_EXEC is logged in
     * exec_mach_imgact, before __mac_execve / posix_spawn call
     * proc_exec_switch_task (bsd/kern/kern_exec.c), and until then the pid
     * still finds the old proc, with the old credentials. The new image's
     * thread is released only after the switch, so the first record it logs
     * is when the pid can be read; until then nothing of the process is sent
     * and a place for its PROCESS_EXEC is kept here. Not seen within
     * DECODE_HOLD_NS: excluded. */
    p->checking = 1;
    p->spawn = spawn;
    p->check_tid = t->tid;
    p->check_ns = now;
    t->tf |= TF_CHECK;
    if (d->checking++ == 0 || now + DECODE_HOLD_NS < d->check_deadline) d->check_deadline = now + DECODE_HOLD_NS;
    p->check_slot = check_hold(d, now, sink);
}

/* THREAD_TERMINATE arg1: logged after the thread's last switch-out (R1; seen
 * in the T1c recordings), so that switch has already been sent. */
static void on_terminate(Decoder *d, const KdBuf *ev, const DecodeSink *sink)
{
    uint64_t tid = ev->arg1;
    DThread **pp = bucket(d, tid);
    for (DThread *t = *pp; t; pp = &t->next, t = t->next) {
        if (t->tid != tid) continue;
        if (t->tf & TF_PENDING) d->stats.exec_failed++; /* a failed exec: never announced */
        else if (is_target(d, t)) put_thread_event(d, EVENT_THREAD_EXITED, to_ns(d, ev->timestamp), t, sink);
        thread_kill(d, t);
        live_drop(d, t);
        *pp = t->next;
        t->next = d->free_threads;
        d->free_threads = t;
        return;
    }
}

/* BSD_PROC_EXIT END: arg1 pid, arg2 wait status. Believed only when logged
 * by a current thread of that pid whose pid the kernel gave: the exec shadow
 * process exits on the old image's thread (gone) or the exec copy
 * (pending), and DBG_BSD can be logged by anyone. */
static void on_proc_exit(Decoder *d, const KdBuf *ev, const DecodeSink *sink)
{
    if (!(ev->debugid & DBG_FUNC_END)) return;
    uint32_t pid = (uint32_t)ev->arg1;
    DProc *p = proc_get(d, pid);
    if (!p || !p->traced || p->exited) return;
    const DThread *by = thread_find(d, ev->arg5, false);
    if (!by || by->pid != pid || (by->tf & (TF_PENDING | TF_GONE | TF_GUESSED))) return;
    p->exited = 1;
    d->stats.process_exits++;
    if (!p->excluded) {
        EventProcessExited e;
        memset(&e, 0, sizeof e);
        e.h.size = sizeof e;
        e.h.type = EVENT_PROCESS_EXITED;
        e.time_ns = to_ns(d, ev->timestamp);
        e.pid = pid;
        /* bsd/sys/wait.h W_EXITCODE / signal number (| 0200 core) */
        uint32_t ws = (uint32_t)ev->arg2;
        if ((ws & 0x7f) == 0) {
            e.status = (int32_t)((ws >> 8) & 0xff);
            e.flags = EXIT_STATUS_KNOWN;
        } else if ((ws & 0x7f) != 0x7f) {
            e.status = (int32_t)(ws & 0x7f);
            e.flags = EXIT_STATUS_KNOWN | EXIT_SIGNALED;
        }
        put(d, &e.h, sink);
    }
    update_ended(d);
}

/* THREADNAME: 32 bytes per record, START on the first, END on the last. */
static void on_thread_name(Decoder *d, const KdBuf *ev, const DecodeSink *sink)
{
    DThread *t = thread_find(d, ev->arg5, false);
    if (!t) return;
    if (ev->debugid & DBG_FUNC_START) t->name_len = 0;
    uint64_t v[4] = { ev->arg1, ev->arg2, ev->arg3, ev->arg4 };
    uint32_t room = THREAD_NAME_MAX - t->name_len, n = room < sizeof v ? room : (uint32_t)sizeof v;
    memcpy(t->name + t->name_len, v, n);
    t->name_len = (uint8_t)(t->name_len + n);
    if (!(ev->debugid & DBG_FUNC_END)) return;
    uint32_t len = 0;
    while (len < t->name_len && t->name[len]) len++;
    t->name_len = 0;
    if (!is_target(d, t)) return;
    uint64_t rec[(sizeof(EventThreadNamed) + THREAD_NAME_MAX) / 8 + 1];
    EventThreadNamed *e = (EventThreadNamed *)(void *)rec;
    memset(rec, 0, sizeof rec);
    e->h.size = (uint32_t)RECORD_PAD(sizeof *e + len);
    e->h.type = EVENT_THREAD_NAMED;
    e->time_ns = to_ns(d, ev->timestamp);
    e->tid = t->tid;
    e->pid = t->pid;
    e->name_len = len;
    memcpy(e->name, t->name, len);
    d->stats.threads_named++;
    put(d, &e->h, sink);
}

/* MACH_IDLE is logged by the idle thread itself; a thread with a user pid
 * that logs one (anyone may log DBG_MACH) is not believed. */
static void on_idle(Decoder *d, const KdBuf *ev)
{
    DThread *t = thread_find(d, ev->arg5, true);
    if (t && !t->pid) t->tf |= TF_IDLE;
}

static bool life_init(Decoder *d)
{
    d->procs = arena_push(&d->arena, PROC_BUCKETS * sizeof *d->procs);
    if (!d->procs) return false;
    memset(d->procs, 0, PROC_BUCKETS * sizeof *d->procs);
    DProc *target = proc_make(d, d->cfg.pid);
    if (!target) return false;
    target->traced = 1;
    return true;
}

/* Whose module events are forwarded (plan 4.6 "What is forwarded"). */
static bool dyld_pid_traced(const Decoder *d, uint32_t pid)
{
    const DProc *p = pid ? proc_get(d, pid) : NULL; /* T1f: the target and followed children */
    return p && p->traced && !p->excluded && !p->exited;
}

/* A dyld or string record: attributed to the logging thread's process. */
static void on_dyld(Decoder *d, const KdBuf *ev, const DecodeSink *sink)
{
    DyldCtx c = { d, sink };
    DyldOut o = dyld_out(&c);
    uint32_t pid = pid_of(thread_find(d, ev->arg5, false));
    dyld_event(d->dyld, ev, pid, dyld_pid_traced(d, pid), to_ns(d, ev->timestamp), &o);
}

/* After the exec's own lifecycle records: the hold for the on-disk dyld. */
static void on_dyld_exec(Decoder *d, uint32_t pid, uint64_t ticks, const DecodeSink *sink)
{
    if (!dyld_pid_traced(d, pid)) return;
    DyldCtx c = { d, sink };
    DyldOut o = dyld_out(&c);
    dyld_exec(d->dyld, pid, to_ns(d, ticks), &o);
}

static void decode_one(Decoder *d, const KdBuf *ev, const DecodeSink *sink)
{
    if (d->checking) check_trigger(d, ev, sink); /* T1f: an exec's set-id check, first */
    if (dyld_wants(ev->debugid)) {
        on_dyld(d, ev, sink);
        return;
    }
    uint32_t id = ev->debugid & KDBG_EVENTID_MASK;
    switch (id) {
    case KD_EV_INTR:
        if (ev->cpuid < CPUS_MAX) {
            if (ev->debugid & DBG_FUNC_START) d->in_intr[ev->cpuid] = 1;
            else if (ev->debugid & DBG_FUNC_END) d->in_intr[ev->cpuid] = 0;
        }
        break;
    case KD_EV_SCHED:
    case KD_EV_STACK_HANDOFF: on_switch(d, ev, sink); break;
    case KD_EV_MAKE_RUNNABLE: on_wakeup(d, ev, sink); break;
    case KD_EV_LOST_EVENTS: on_lost(d, ev, sink); break;
    case KD_EV_LZ_WAITSAMPLE: on_lz_wait(d, ev, sink); break;
    case KD_EV_GEN_EVENT: {
        if (ev->debugid & DBG_FUNC_START) {
            on_gen_start(d, ev, sink);
        } else if (ev->debugid & DBG_FUNC_END) {
            /* the sample is over: a stack it opened and did not finish is lost */
            DThread *t = thread_find(d, ev->arg5, false);
            if (t && t->st >= ST_AWAIT_HDR) {
                if (t->st == ST_DATA) d->stats.stacks_incomplete++;
                thread_kill(d, t);
            }
        }
        break;
    }
    case KD_EV_CS_UHDR: on_header(d, ev, sink); break;
    case KD_EV_CS_UDATA: on_data(d, ev); break;
    case KD_EV_CS_ERROR: {
        d->stats.stacks_errors++;
        DThread *t = thread_find(d, ev->arg5, false);
        if (t && t->st >= ST_AWAIT_HDR) thread_kill(d, t);
        break;
    }
    case KD_EV_NEWTHREAD: on_new_thread(d, ev, sink); break;
    case KD_EV_EXEC:
        on_exec(d, ev, sink);
        on_dyld_exec(d, (uint32_t)ev->arg1, ev->timestamp, sink); /* keep last (T1h) */
        break;
    case KD_EV_THREAD_TERM: on_terminate(d, ev, sink); break;
    case KD_EV_PROC_EXIT: on_proc_exit(d, ev, sink); break;
    case KD_EV_THREADNAME: on_thread_name(d, ev, sink); break;
    case KD_EV_MACH_IDLE: on_idle(d, ev); break;
    default: break;
    }
}

/* ------------------------------------------------------------------- API */

Decoder *decode_create(const DecodeConfig *cfg)
{
    Arena a;
    if (!arena_init(&a, ARENA_RESERVE)) return NULL;
    uint32_t cap = cfg->hold_bytes ? cfg->hold_bytes : DECODE_HOLD_BYTES;
    cap &= ~7u;
    if (cap < 2 * (sizeof(Slot) + SAMPLE_MAX)) cap = 2 * (sizeof(Slot) + SAMPLE_MAX);
    Decoder *d = arena_push(&a, sizeof *d);
    DThread **buckets = arena_push(&a, BUCKETS * sizeof *buckets);
    uint8_t *ring = arena_push(&a, cap);
    if (!d || !buckets || !ring) {
        arena_release(&a);
        return NULL;
    }
    memset(d, 0, sizeof *d);
    memset(buckets, 0, BUCKETS * sizeof *buckets);
    d->cfg = *cfg;
    d->arena = a;
    d->buckets = buckets;
    d->ring = ring;
    d->cap = cap;
    d->wrap_at = cap;
    DyldConfig dc;
    memcpy(dc.cache_uuid, cfg->cache_uuid, sizeof dc.cache_uuid);
    dc.cache_size = cfg->cache_size;
    d->dyld = dyld_create(&d->arena, &dc);
    if (!d->dyld || !life_init(d)) {
        a = d->arena;
        arena_release(&a);
        return NULL;
    }
    return d;
}

void decode_batch(Decoder *d, const KdBuf *ev, size_t n, const DecodeSink *sink)
{
    for (size_t i = 0; i < n; i++) {
        d->stats.kd_events++;
        uint64_t t = to_ns(d, ev[i].timestamp);
        if (t > d->newest_ns) d->newest_ns = t;
        decode_one(d, &ev[i], sink);
    }
    ring_release(d, sink, false);
}

void decode_insert(Decoder *d, const RecordHeader *rec, const DecodeSink *sink)
{
    /* Every event has time_ns right after the header. Every kd_buf up to its
     * time has been fed, so it goes behind all that is held. */
    if (rec->size < sizeof(RecordHeader) + 8 || rec->size > RECORD_SIZE_MAX || rec->size % RECORD_ALIGN ||
        rec->size + sizeof(Slot) > d->cap) {
        d->stats.inserts_dropped++;
        return;
    }
    uint64_t t;
    memcpy(&t, (const uint8_t *)rec + sizeof(RecordHeader), 8);
    if (t > d->newest_ns) d->newest_ns = t;
    if (rec->type == EVENT_MODULE_LOADED) dyld_note(d->dyld, (const EventModule *)(const void *)rec); /* at attach */
    uint32_t off = ring_alloc(d, (uint32_t)(sizeof(Slot) + rec->size), sink);
    Slot *s = slot_at(d, off);
    s->state = SLOT_READY;
    memcpy(s + 1, rec, rec->size);
    ring_release(d, sink, false);
}

void decode_flush(Decoder *d, const DecodeSink *sink)
{
    if (d->checking) check_expire(d, UINT64_MAX, sink); /* T1f: never seen running: fail closed */
    ring_release(d, sink, true);
}

void decode_destroy(Decoder *d)
{
    if (!d) return;
    Arena a = d->arena;
    arena_release(&a);
}

void decode_stats(const Decoder *d, DecodeStats *out)
{
    *out = d->stats;
}

/* T1f */
void decode_seed_thread(Decoder *d, uint64_t tid, uint32_t pid, uint64_t time_ns, const DecodeSink *sink)
{
    DThread *t = thread_find(d, tid, true);
    if (!t) return;
    if (t->pid != pid || (t->tf & TF_GUESSED)) {
        live_drop(d, t);
        t->pid = pid;
        t->tf &= ~(uint8_t)(TF_GUESSED | TF_ANNOUNCED);
        live_add(d, t);
    }
    if (pid) proc_make(d, pid);
    if (sink && !(t->tf & TF_ANNOUNCED) && is_target(d, t)) {
        t->tf |= TF_ANNOUNCED;
        put_thread_event(d, EVENT_THREAD_CREATED, time_ns, t, sink);
    }
}

void decode_seed_done(Decoder *d)
{
    d->seeded = true;
}

void decode_set_uid(Decoder *d, uint32_t uid)
{
    d->cfg.uid = uid;
}

void decode_set_target_uniq(Decoder *d, uint64_t uniq)
{
    DProc *p = proc_get(d, d->cfg.pid);
    if (p && uniq) p->uniq = uniq;
}

uint32_t decode_ended(const Decoder *d)
{
    return d->ended;
}

void decode_dyld_stats(const Decoder *d, DyldStats *out)
{
    dyld_stats(d->dyld, out);
}
