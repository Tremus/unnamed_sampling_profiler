/* Tests of the kd_buf decoder (T1e): hand-built kd_buf sequences, and the two
 * raw recordings from T1c (build/trace_1k.kdraw, build/trace_10k.kdraw)
 * decoded and compared with the spike's report saved beside each. Kept in
 * src/capture/macos/ because it builds kd_bufs. */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "capture/macos/decode.h"

#ifndef KDRAW_DIR
#define KDRAW_DIR "build"
#endif

static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* ---------------------------------------------------------- collecting sink */

#define MAX_REC 4096

typedef struct {
    size_t   n;
    uint16_t type[MAX_REC];
    uint64_t time[MAX_REC];
    uint64_t a[MAX_REC], b[MAX_REC]; /* per type: see on_rec */
    uint64_t c[MAX_REC];             /* sample pid, waker pid (T1f) */
    char     str[MAX_REC][24];       /* path or name, NUL-terminated (T1f) */
    uint32_t flags[MAX_REC];
    uint64_t frames[MAX_REC][4];
    uint32_t frame_count[MAX_REC];
    uint64_t last;
    bool     order_ok, size_ok;
    bool     lifecycle; /* keep lifecycle, module and message records (T1f) */
} Seen;

/* T1f: lifecycle records. a, b, flags and str per type:
 * THREAD_CREATED/EXITED tid, pid; THREAD_NAMED tid, pid, name;
 * PROCESS_CREATED pid, parent; PROCESS_EXEC pid, -, path; PROCESS_EXITED
 * pid, status, flags; MESSAGE pid, -, code. */
static void life_rec(Seen *s, size_t i, const RecordHeader *h)
{
    if (h->type == EVENT_THREAD_CREATED || h->type == EVENT_THREAD_EXITED) {
        const EventThreadCreated *e = (const EventThreadCreated *)(const void *)h;
        s->a[i] = e->tid;
        s->b[i] = e->pid;
    } else if (h->type == EVENT_THREAD_NAMED) {
        const EventThreadNamed *e = (const EventThreadNamed *)(const void *)h;
        s->a[i] = e->tid;
        s->b[i] = e->pid;
        memcpy(s->str[i], e->name, e->name_len < 23 ? e->name_len : 23);
        s->flags[i] = e->name_len;
    } else if (h->type == EVENT_PROCESS_CREATED) {
        const EventProcessCreated *e = (const EventProcessCreated *)(const void *)h;
        s->a[i] = e->pid;
        s->b[i] = e->parent_pid;
    } else if (h->type == EVENT_PROCESS_EXEC) {
        const EventProcessExec *e = (const EventProcessExec *)(const void *)h;
        s->a[i] = e->pid;
        memcpy(s->str[i], e->path, e->path_len < 23 ? e->path_len : 23);
    } else if (h->type == EVENT_PROCESS_EXITED) {
        const EventProcessExited *e = (const EventProcessExited *)(const void *)h;
        s->a[i] = e->pid;
        s->b[i] = (uint64_t)(int64_t)e->status;
        s->flags[i] = e->flags;
    } else if (h->type == EVENT_MESSAGE) {
        const EventMessage *e = (const EventMessage *)(const void *)h;
        s->a[i] = e->pid;
        s->flags[i] = e->code;
    }
}

static void on_rec(void *ctx, const RecordHeader *h)
{
    Seen *s = ctx;
    uint64_t t;
    memcpy(&t, (const uint8_t *)h + sizeof *h, 8);
    if (t < s->last) s->order_ok = false;
    s->last = t;
    if (h->size % 8 || h->size < 16 || h->reserved) s->size_ok = false;
    /* the T1e tests count only samples, switches, wake-ups, losses and
     * control records; the T1f tests set `lifecycle` to see the rest */
    bool life = h->type >= EVENT_PROCESS_CREATED && h->type <= EVENT_MODULE_UNLOADED;
    if ((life || h->type == EVENT_MESSAGE) && !s->lifecycle) return;
    if (s->n >= MAX_REC) return;
    size_t i = s->n++;
    s->type[i] = h->type;
    s->time[i] = t;
    if (h->type == EVENT_SAMPLE) {
        const EventSample *e = (const EventSample *)(const void *)h;
        if (h->size != RECORD_PAD(sizeof *e + e->frame_count * 8)) s->size_ok = false;
        s->a[i] = e->tid;
        s->b[i] = e->kind == SAMPLE_WAIT ? e->wait_ns : e->lr;
        s->flags[i] = e->flags | (uint32_t)e->kind << 16;
        s->frame_count[i] = e->frame_count;
        for (uint32_t f = 0; f < e->frame_count && f < 4; f++) s->frames[i][f] = e->frames[f];
    } else if (h->type == EVENT_WAKEUP) {
        const EventWakeup *e = (const EventWakeup *)(const void *)h;
        s->a[i] = e->woken_tid;
        s->b[i] = e->waker_tid;
        s->flags[i] = e->flags;
    } else if (h->type == EVENT_CONTEXT_SWITCH) {
        const EventContextSwitch *e = (const EventContextSwitch *)(const void *)h;
        s->a[i] = e->out_tid;
        s->b[i] = e->in_tid;
        s->flags[i] = e->reason;
    } else if (h->type == EVENT_LOST) {
        const EventLost *e = (const EventLost *)(const void *)h;
        s->a[i] = e->cpu;
        s->flags[i] = e->flags;
    } else {
        life_rec(s, i, h);
    }
    if (h->type == EVENT_SAMPLE) s->c[i] = ((const EventSample *)(const void *)h)->pid;
    if (h->type == EVENT_WAKEUP) s->c[i] = ((const EventWakeup *)(const void *)h)->waker_pid;
}

static Seen      g_seen;
static DecodeSink g_sink = { on_rec, &g_seen };

static void seen_reset(void)
{
    memset(&g_seen, 0, sizeof g_seen);
    g_seen.order_ok = g_seen.size_ok = true;
}

/* ------------------------------------------------------- kd_buf builders */

#define PID   500u
#define T1    1001u /* target threads */
#define T2    1002u
#define OTHER 9001u /* another process's thread */

static KdBuf g_ev[256];
static size_t g_n;

static void ev(uint64_t ts, uint32_t debugid, uint32_t cpu, uint64_t tid, uint64_t a1, uint64_t a2, uint64_t a3,
               uint64_t a4)
{
    KdBuf *k = &g_ev[g_n++];
    memset(k, 0, sizeof *k);
    k->timestamp = ts;
    k->debugid = debugid;
    k->cpuid = cpu;
    k->arg5 = tid;
    k->arg1 = a1;
    k->arg2 = a2;
    k->arg3 = a3;
    k->arg4 = a4;
}

static void feed(Decoder *d)
{
    decode_batch(d, g_ev, g_n, &g_sink);
    g_n = 0;
}

static Decoder *make(uint32_t hold_bytes)
{
    DecodeConfig c;
    memset(&c, 0, sizeof c);
    c.tb_numer = c.tb_denom = 1; /* ticks are ns */
    c.pid = PID;
    c.flags = CAPTURE_WAIT_STACKS;
    c.action_timer = KD_ACTION_TIMER;
    c.action_wait = KD_ACTION_WAIT;
    c.hold_bytes = hold_bytes;
    Decoder *d = decode_create(&c);
    CHECK(d != NULL);
    seen_reset();
    return d;
}

#define INTR_START (KD_EV_INTR | DBG_FUNC_START)
#define INTR_END   (KD_EV_INTR | DBG_FUNC_END)

static void new_thread(uint64_t ts, uint64_t tid, uint32_t pid)
{
    ev(ts, KD_EV_NEWTHREAD, 0, 1, tid, pid, 0, 77);
}

static void wake(uint64_t ts, uint32_t cpu, uint64_t woken, uint64_t waker)
{
    ev(ts, KD_EV_MAKE_RUNNABLE, cpu, waker, woken, 31, 0, 0);
}

/* ----------------------------------------------------------------- tests */

static void test_interrupt_flag(void)
{
    Decoder *d = make(0);
    new_thread(10, T1, PID);
    ev(100, INTR_START, 1, OTHER, 0, 0, 0, 2);
    wake(101, 1, T1, OTHER);             /* 0: inside the bracket on cpu 1 */
    wake(102, 2, T1, OTHER);             /* 1: another CPU */
    wake(103, 1, OTHER, T1);             /* not the target's: not sent */
    ev(104, INTR_END, 1, OTHER, 0, 0, 0, 0);
    wake(105, 1, T1, OTHER);             /* 2: after END */
    ev(110, INTR_START, 1, OTHER, 0, 0, 0, 2);
    ev(111, INTR_START, 1, OTHER, 0, 0, 0, 2); /* a lost END: still open */
    wake(112, 1, T1, OTHER);             /* 3: flagged */
    ev(113, KD_EV_SCHED, 1, OTHER, 0, 4242, 0, 0); /* a switch clears it */
    wake(114, 1, T1, OTHER);             /* 4 */
    ev(120, INTR_START, 3, OTHER, 0, 0, 0, 2);
    ev(121, KD_EV_LOST_EVENTS, 3, 0, 1, 0, 0, 0); /* 5: cpu 3's gap clears cpu 3 */
    wake(122, 3, T1, OTHER);             /* 6 */
    ev(130, INTR_START, 2, OTHER, 0, 0, 0, 2);
    ev(131, INTR_START, 3, OTHER, 0, 0, 0, 2);
    ev(132, INTR_END, 5, OTHER, 0, 0, 0, 0); /* another CPU's END */
    wake(133, 2, T1, OTHER);             /* 7: flagged */
    ev(134, KD_EV_LOST_EVENTS, 0, 0, 0, 0, 0, 0); /* 8: wrap: clears every CPU */
    wake(135, 3, T1, OTHER);             /* 9 */
    /* START, wake-up and END in one tick: read order decides */
    ev(140, INTR_START, 4, OTHER, 0, 0, 0, 2);
    wake(140, 4, T1, OTHER);             /* 10: flagged */
    ev(140, INTR_END, 4, OTHER, 0, 0, 0, 0);
    wake(140, 4, T1, T2);                /* 11: not */
    feed(d);
    decode_flush(d, &g_sink);
    Seen *s = &g_seen;
    CHECK(s->n == 12);
    static const uint32_t want[12] = { 1, 0, 0, 1, 0, 0, 0, 1, 0, 0, 1, 0 };
    for (size_t i = 0; i < 12 && i < s->n; i++) {
        if (i == 5 || i == 8) {
            CHECK(s->type[i] == EVENT_LOST);
            CHECK(s->flags[i] == LOST_IN_KERNEL);
            CHECK(s->a[i] == (i == 5 ? 3u : UINT32_MAX));
            continue;
        }
        CHECK(s->type[i] == EVENT_WAKEUP);
        CHECK(s->a[i] == T1);
        CHECK((s->flags[i] & WAKEUP_IN_INTERRUPT) == (want[i] ? WAKEUP_IN_INTERRUPT : 0u));
    }
    CHECK(s->b[11] == T2);
    DecodeStats st;
    decode_stats(d, &st);
    CHECK(st.wakeups == 10 && st.wakeups_in_interrupt == 4 && st.lost_records == 2);
    CHECK(s->order_ok && s->size_ok);
    decode_destroy(d);
}

/* A whole timer sample of thread tid: user frames (the last is the fixup) */
static void timer_sample(uint64_t ts, uint32_t cpu, uint64_t tid, const uint64_t *user, uint32_t nuser)
{
    ev(ts, KD_EV_GEN_EVENT | DBG_FUNC_START, cpu, tid, 9, KD_ACTION_TIMER, 0, 0);
    ev(ts + 1, KD_EV_CS_UHDR, cpu, tid, 0x45, nuser, 0, 0);
    for (uint32_t i = 0; i < nuser; i += 4) {
        uint64_t v[4] = { 0, 0, 0, 0 };
        for (uint32_t j = 0; j < 4 && i + j < nuser; j++) v[j] = user[i + j];
        ev(ts + 2, KD_EV_CS_UDATA, cpu, tid, v[0], v[1], v[2], v[3]);
    }
    ev(ts + 3, KD_EV_GEN_EVENT | DBG_FUNC_END, cpu, tid, 9, 0, 0, 0);
}

static void test_stacks(void)
{
    Decoder *d = make(0);
    new_thread(10, T1, PID);
    new_thread(11, T2, PID);
    /* on-CPU: pointer-auth bits stripped, the null ending the walk dropped,
     * the fixup value is the lr */
    uint64_t u[4] = { 0x8f2a000100001000ull, 0x100002000ull, 0, 0x0012000100003000ull };
    timer_sample(100, 2, T1, u, 4);
    feed(d);
    Seen *s = &g_seen;
    CHECK(s->n == 1 && s->type[0] == EVENT_SAMPLE && s->a[0] == T1);
    CHECK(s->frame_count[0] == 2 && s->frames[0][0] == 0x100001000ull && s->frames[0][1] == 0x100002000ull);
    CHECK(s->b[0] == 0x100003000ull && s->flags[0] == (uint32_t)SAMPLE_ON_CPU << 16 && s->time[0] == 100);

    /* first wait of a new thread: duration unknown */
    ev(200, KD_EV_LZ_WAITSAMPLE, 1, T1, 150, 3, 0, 0);
    ev(205, KD_EV_GEN_EVENT | DBG_FUNC_START, 1, T1, 9, KD_ACTION_WAIT, 0, 0);
    ev(206, KD_EV_CS_UHDR, 1, T1, 0x45, 2, 0, 0);
    ev(207, KD_EV_CS_UDATA, 1, T1, 0x100004000ull, 0x100005000ull, 0, 0);
    ev(208, KD_EV_GEN_EVENT | DBG_FUNC_END, 1, T1, 9, 0, 0, 0);
    ev(250, KD_EV_SCHED, 1, T1, 0, OTHER, 0, 0); /* T1 switched out: its next wait is real (R5) */
    /* second wait: known. Its place is the wait record: a switch logged
     * between it and the stack comes after the sample. */
    ev(300, KD_EV_LZ_WAITSAMPLE, 1, T1, 120, 3, 5, 0);
    ev(303, KD_EV_SCHED, 0, T2, 1, OTHER, 0, 0); /* T2 preempted */
    ev(305, KD_EV_GEN_EVENT | DBG_FUNC_START, 1, T1, 9, KD_ACTION_WAIT, 0, 0);
    ev(306, KD_EV_CS_UHDR, 1, T1, 0x45, 3, 0, 0);
    ev(307, KD_EV_CS_UDATA, 1, T1, 0x100006000ull, 0x100007000ull, 0x100008000ull, 0);
    ev(308, KD_EV_GEN_EVENT | DBG_FUNC_END, 1, T1, 9, 0, 0, 0);
    /* a wait that would have begun before the thread existed */
    new_thread(400, 1003, PID);
    ev(401, KD_EV_LZ_WAITSAMPLE, 1, 1003, 50, 0, 1, 0); /* fresh anyway */
    ev(402, KD_EV_SCHED, 1, 1003, 0, T1, 0, 0);
    ev(450, KD_EV_LZ_WAITSAMPLE, 1, 1003, 60, 0, 1, 0); /* began at 390 < 400 */
    ev(451, KD_EV_GEN_EVENT | DBG_FUNC_START, 1, 1003, 9, KD_ACTION_WAIT, 0, 0);
    ev(452, KD_EV_CS_UHDR, 1, 1003, 0x45, 2, 0, 0);
    ev(453, KD_EV_CS_UDATA, 1, 1003, 0x100009000ull, 0, 0, 0);
    feed(d);
    CHECK(s->n == 7);
    CHECK(s->type[1] == EVENT_SAMPLE && s->flags[1] == ((uint32_t)SAMPLE_WAIT << 16 | SAMPLE_WAIT_UNKNOWN));
    CHECK(s->b[1] == 0 && s->time[1] == 200 && s->frame_count[1] == 1 && s->frames[1][0] == 0x100004000ull);
    CHECK(s->type[2] == EVENT_CONTEXT_SWITCH && s->a[2] == T1 && s->b[2] == OTHER);
    CHECK(s->type[3] == EVENT_SAMPLE && s->flags[3] == (uint32_t)SAMPLE_WAIT << 16);
    CHECK(s->b[3] == 120 && s->time[3] == 300 && s->frame_count[3] == 2);
    CHECK(s->type[4] == EVENT_CONTEXT_SWITCH && s->a[4] == T2 && s->b[4] == OTHER && s->flags[4] == SWITCH_PREEMPTED);
    CHECK(s->type[5] == EVENT_CONTEXT_SWITCH && s->a[5] == 1003 && s->flags[5] == SWITCH_VOLUNTARY);
    CHECK(s->type[6] == EVENT_SAMPLE && s->a[6] == 1003 && (s->flags[6] & SAMPLE_WAIT_UNKNOWN));

    /* a header without all its data: dropped at the sample's end; what was
     * held behind it goes out */
    ev(500, KD_EV_GEN_EVENT | DBG_FUNC_START, 0, T2, 9, KD_ACTION_TIMER, 0, 0);
    ev(501, KD_EV_CS_UHDR, 0, T2, 0x45, 6, 0, 0);
    ev(502, KD_EV_CS_UDATA, 0, T2, 1, 2, 3, 4);
    wake(503, 3, T1, OTHER);
    feed(d);
    CHECK(s->n == 7); /* held */
    ev(504, KD_EV_GEN_EVENT | DBG_FUNC_END, 0, T2, 9, 0, 0, 0);
    feed(d);
    CHECK(s->n == 8 && s->type[7] == EVENT_WAKEUP);

    /* held past the hold limit: dropped */
    ev(600, KD_EV_GEN_EVENT | DBG_FUNC_START, 0, T2, 9, KD_ACTION_TIMER, 0, 0);
    ev(601, KD_EV_CS_UHDR, 0, T2, 0x45, 6, 0, 0);
    wake(602, 3, T1, OTHER);
    feed(d);
    CHECK(s->n == 8);
    wake(600 + DECODE_HOLD_NS, 3, T1, OTHER);
    feed(d);
    CHECK(s->n == 10 && s->type[8] == EVENT_WAKEUP && s->time[8] == 602);

    /* a lost-events record drops what is unfinished */
    ev(DECODE_HOLD_NS + 700, KD_EV_GEN_EVENT | DBG_FUNC_START, 0, T2, 9, KD_ACTION_TIMER, 0, 0);
    ev(DECODE_HOLD_NS + 701, KD_EV_LOST_EVENTS, 0, 0, 0, 0, 0, 0);
    ev(DECODE_HOLD_NS + 702, KD_EV_CS_UHDR, 0, T2, 0x45, 2, 0, 0); /* no start: on-CPU, as the spike */
    ev(DECODE_HOLD_NS + 703, KD_EV_CS_UDATA, 0, T2, 0x10000a000ull, 0x10000b000ull, 0, 0);
    feed(d);
    CHECK(s->n == 12 && s->type[10] == EVENT_LOST && s->type[11] == EVENT_SAMPLE && s->b[11] == 0x10000b000ull);

    /* an inserted record waits behind an unfinished stack */
    ev(DECODE_HOLD_NS + 800, KD_EV_GEN_EVENT | DBG_FUNC_START, 0, T1, 9, KD_ACTION_TIMER, 0, 0);
    feed(d);
    EventCaptureState cs;
    memset(&cs, 0, sizeof cs);
    cs.h.size = sizeof cs;
    cs.h.type = EVENT_CAPTURE_STATE;
    cs.time_ns = DECODE_HOLD_NS + 805;
    cs.state = CAPTURE_PAUSED;
    decode_insert(d, &cs.h, &g_sink);
    CHECK(s->n == 12);
    ev(DECODE_HOLD_NS + 806, KD_EV_CS_UHDR, 0, T1, 0x55, 2, 0, 0); /* truncated by the kernel */
    ev(DECODE_HOLD_NS + 807, KD_EV_CS_UDATA, 0, T1, 0x10000c000ull, 0x10000d000ull, 0, 0);
    feed(d);
    CHECK(s->n == 14 && s->type[12] == EVENT_SAMPLE && s->type[13] == EVENT_CAPTURE_STATE);
    CHECK(s->time[12] == DECODE_HOLD_NS + 800 && (s->flags[12] & SAMPLE_TRUNCATED));

    /* an inserted record older than the stream is raised; flush drops the
     * unfinished stack */
    ev(DECODE_HOLD_NS + 900, KD_EV_GEN_EVENT | DBG_FUNC_START, 0, T1, 9, KD_ACTION_TIMER, 0, 0);
    feed(d);
    cs.time_ns = 5;
    decode_insert(d, &cs.h, &g_sink);
    decode_flush(d, &g_sink);
    CHECK(s->n == 15 && s->type[14] == EVENT_CAPTURE_STATE && s->time[14] == DECODE_HOLD_NS + 805);

    DecodeStats st;
    decode_stats(d, &st);
    CHECK(st.samples_on_cpu == 3 && st.samples_wait == 3 && st.waits_unknown == 2);
    /* dropped: 1003's first wait slot at its switch-out, the hold limit, the
     * lost record, the flush */
    CHECK(st.stacks_incomplete == 1 && st.stacks_dropped == 4 && st.stacks_truncated == 1);
    CHECK(s->order_ok && s->size_ok);
    decode_destroy(d);
}

/* R5: a second wait record with no switch-out since the previous one (a thread
 * re-selected onto itself) is dropped, whatever its wait value; a pair with a
 * real switch-out between is kept; a self SCHED does not count as a switch-out. */
static void test_lz_duplicate(void)
{
    Decoder *d = make(0);
    new_thread(10, T1, PID);
    ev(100, KD_EV_LZ_WAITSAMPLE, 1, T1, 50, 0, 0, 0);   /* first: kept */
    ev(200, KD_EV_SCHED, 1, T1, 0, T1, 0, 0);           /* self re-selection */
    ev(201, KD_EV_LZ_WAITSAMPLE, 1, T1, 50, 0, 0, 0);   /* duplicate: dropped */
    ev(300, KD_EV_SCHED, 1, T1, 0, OTHER, 0, 0);        /* real switch-out */
    ev(350, KD_EV_LZ_WAITSAMPLE, 1, T1, 50, 0, 0, 0);   /* same wait value, legitimate: kept */
    feed(d);
    decode_flush(d, &g_sink);
    DecodeStats st;
    decode_stats(d, &st);
    CHECK(st.lz_spurious == 1);
    CHECK(g_seen.n == 2); /* the two switches logged; no stacks were sent */
    decode_destroy(d);
}

/* A target thread is switched out after its wait record and before its
 * stack (kperf's user sample is a per-thread AST): the slot is dropped, the
 * wait is not lost. */
static void test_wait_after_switch(void)
{
    Decoder *d = make(0);
    new_thread(10, T1, PID);
    ev(100, KD_EV_LZ_WAITSAMPLE, 1, T1, 100, 0, 0, 0); /* first wait */
    ev(101, KD_EV_GEN_EVENT | DBG_FUNC_START, 1, T1, 9, KD_ACTION_WAIT, 0, 0);
    ev(102, KD_EV_CS_UHDR, 1, T1, 0x45, 2, 0, 0);
    ev(103, KD_EV_CS_UDATA, 1, T1, 0x100001000ull, 0, 0, 0);
    ev(1500, KD_EV_SCHED, 1, T1, 0, OTHER, 0, 0);    /* real wait between (R5) */
    ev(1900, KD_EV_SCHED, 1, OTHER, 0, T1, 0, 0);
    ev(2000, KD_EV_LZ_WAITSAMPLE, 1, T1, 1000, 0, 5, 0);
    ev(2010, KD_EV_SCHED, 1, T1, 0x1, OTHER, 0, 0);  /* preempted */
    ev(2050, KD_EV_SCHED, 2, OTHER, 0, T1, 0, 0);    /* back on CPU */
    ev(2060, KD_EV_GEN_EVENT | DBG_FUNC_START, 2, T1, 9, KD_ACTION_WAIT, 0, 0);
    ev(2061, KD_EV_CS_UHDR, 2, T1, 0x45, 2, 0, 0);
    ev(2062, KD_EV_CS_UDATA, 2, T1, 0x100002000ull, 0, 0, 0);
    feed(d);
    decode_flush(d, &g_sink);
    Seen *s = &g_seen;
    CHECK(s->n == 6);
    CHECK(s->type[0] == EVENT_SAMPLE && (s->flags[0] & SAMPLE_WAIT_UNKNOWN));
    CHECK(s->type[1] == EVENT_CONTEXT_SWITCH && s->flags[1] == SWITCH_VOLUNTARY);
    CHECK(s->type[2] == EVENT_CONTEXT_SWITCH && s->b[2] == T1);
    CHECK(s->type[3] == EVENT_CONTEXT_SWITCH && s->flags[3] == SWITCH_PREEMPTED);
    CHECK(s->type[4] == EVENT_CONTEXT_SWITCH && s->b[4] == T1);
    CHECK(s->type[5] == EVENT_SAMPLE && s->flags[5] == (uint32_t)SAMPLE_WAIT << 16);
    CHECK(s->b[5] == 1000 && s->time[5] == 2050 && s->frames[5][0] == 0x100002000ull); /* time raised */
    DecodeStats st;
    decode_stats(d, &st);
    CHECK(st.samples_wait == 2 && st.waits_unknown == 1 && st.stacks_dropped == 1);
    CHECK(s->order_ok && s->size_ok);
    decode_destroy(d);
}

/* AST_PREEMPT, AST_QUANTUM and AST_URGENT each mean preempted. */
static void test_switch_reasons(void)
{
    Decoder *d = make(0);
    new_thread(10, T1, PID);
    static const uint64_t reason[6] = { 0x1, 0x2, 0x4, 0x0, 0x8, 0x22 };
    static const uint32_t want[6] = { SWITCH_PREEMPTED, SWITCH_PREEMPTED, SWITCH_PREEMPTED, SWITCH_VOLUNTARY,
                                      SWITCH_VOLUNTARY, SWITCH_PREEMPTED };
    for (int i = 0; i < 6; i++) ev(100 + (uint64_t)i, KD_EV_SCHED, 0, T1, reason[i], OTHER, 0, 0);
    feed(d);
    CHECK(g_seen.n == 6);
    for (int i = 0; i < 6 && i < (int)g_seen.n; i++) CHECK(g_seen.flags[i] == want[i]);
    decode_destroy(d);
}

/* A small hold buffer: the ring wraps many times, a full ring drops the
 * oldest unfinished stack, nothing else is lost or reordered. */
static void test_ring(void)
{
    Decoder *d = make(5000); /* raised to two sample slots */
    new_thread(1, T1, PID);
    new_thread(2, T2, PID);
    feed(d);
    uint64_t ts = 10, switches = 0, samples = 0;
    /* Two threads' stacks overlap, so the ring is never empty: each new slot
     * must wrap to the start while the other thread's (young) stack is still
     * pending. Nothing may be dropped. */
    ev(ts++, KD_EV_GEN_EVENT | DBG_FUNC_START, 0, T2, 9, KD_ACTION_TIMER, 0, 0);
    ev(ts++, KD_EV_CS_UHDR, 0, T2, 0x45, 3, 0, 0);
    for (int round = 0; round < 50; round++) {
        uint64_t a = (round & 1) ? T2 : T1, b = (round & 1) ? T1 : T2;
        ev(ts++, KD_EV_GEN_EVENT | DBG_FUNC_START, 0, a, 9, KD_ACTION_TIMER, 0, 0);
        ev(ts++, KD_EV_CS_UHDR, 0, a, 0x45, 3, 0, 0);
        ev(ts++, KD_EV_CS_UDATA, 0, b, 0x100000000ull + samples, 0x200000000ull, 0, 0);
        samples++;
        feed(d);
    }
    ev(ts++, KD_EV_CS_UDATA, 0, T2, 0x100000000ull + samples, 0x200000000ull, 0, 0); /* round 49 opened T2 */
    samples++;
    feed(d);
    DecodeStats st0;
    decode_stats(d, &st0);
    CHECK(st0.stacks_dropped == 0 && st0.samples_on_cpu == samples);
    for (int round = 0; round < 300; round++) {
        ev(ts++, KD_EV_GEN_EVENT | DBG_FUNC_START, 0, T1, 9, KD_ACTION_TIMER, 0, 0);
        ev(ts++, KD_EV_CS_UHDR, 0, T1, 0x45, 3, 0, 0);
        int k = round % 7;
        for (int i = 0; i < k; i++, switches++) ev(ts++, KD_EV_SCHED, 1, T2, 0, OTHER, 0, 0);
        ev(ts++, KD_EV_CS_UDATA, 0, T1, 0x100000000ull + samples, 0x200000000ull, 0, 0);
        samples++;
        feed(d);
    }
    /* far more held records than fit, behind one stack that never ends */
    ev(ts++, KD_EV_GEN_EVENT | DBG_FUNC_START, 0, T1, 9, KD_ACTION_TIMER, 0, 0);
    for (int i = 0; i < 200; i++, switches++) ev(ts++, KD_EV_SCHED, 1, T2, 0, OTHER, 0, 0);
    feed(d);
    decode_flush(d, &g_sink);
    Seen *s = &g_seen;
    uint64_t got_sw = 0, got_sa = 0;
    bool frames_ok = true;
    for (size_t i = 0; i < s->n; i++) {
        if (s->type[i] == EVENT_CONTEXT_SWITCH) got_sw++;
        if (s->type[i] == EVENT_SAMPLE) {
            if (s->frames[i][0] != 0x100000000ull + got_sa) frames_ok = false;
            got_sa++;
        }
    }
    CHECK(got_sw == switches && got_sa == samples && frames_ok);
    DecodeStats st;
    decode_stats(d, &st);
    CHECK(st.stacks_dropped == 1);
    CHECK(s->order_ok && s->size_ok);
    decode_destroy(d);
}

/* ------------------------------------------- target filter, lifecycle (T1f) */

#define CHILD 600u   /* the target's child */
#define C1    6001u  /* its first thread (forked) */
#define C2    6002u  /* the thread its execve makes */
#define C3    6003u  /* an exec copy whose exec fails */
#define FOREIGN 700u /* an existing process the target makes a thread in */
#define IDLE  608u   /* a CPU's idle thread */

static KdProcInfo g_pi;
static int        g_pi_err, g_pi_calls;

static int fake_proc_info(void *ctx, int32_t pid, KdProcInfo *out)
{
    (void)ctx;
    (void)pid;
    g_pi_calls++;
    if (g_pi_err) return g_pi_err;
    *out = g_pi;
    return 0;
}

static void pi_user(uint32_t uid, uint64_t uniq, const char *path)
{
    memset(&g_pi, 0, sizeof g_pi);
    g_pi.ruid = g_pi.euid = g_pi.svuid = uid;
    g_pi.uniqueid = uniq;
    g_pi.path_len = (uint32_t)strlen(path);
    memcpy(g_pi.path, path, g_pi.path_len);
    g_pi_err = 0;
    g_pi_calls = 0;
}

static uint32_t g_cfg_uid = 501; /* DecodeConfig.uid for make_life */

/* mode, flags, and whether the set-id check has a process reader */
static Decoder *make_life(uint32_t mode, uint32_t flags, bool reader)
{
    DecodeConfig c;
    memset(&c, 0, sizeof c);
    c.tb_numer = c.tb_denom = 1;
    c.pid = PID;
    c.flags = flags;
    c.action_timer = KD_ACTION_TIMER;
    c.action_wait = KD_ACTION_WAIT;
    c.mode = mode;
    c.uid = g_cfg_uid;
    c.proc_info = reader ? fake_proc_info : NULL;
    Decoder *d = decode_create(&c);
    CHECK(d != NULL);
    seen_reset();
    g_seen.lifecycle = true;
    return d;
}

/* NEWTHREAD logged by `by`: tid in pid, exec copy or not, unique id */
static void newthread(uint64_t ts, uint64_t by, uint64_t tid, uint32_t pid, int exec_copy, uint64_t uniq)
{
    ev(ts, KD_EV_NEWTHREAD, 0, by, tid, pid, (uint64_t)exec_copy, uniq);
}

static void exec_ev(uint64_t ts, uint32_t pid, uint64_t new_tid)
{
    ev(ts, KD_EV_EXEC, 0, new_tid, pid, 0x1a01000011ull, 0x3bdb6f8, 0);
}

static void proc_exit(uint64_t ts, uint64_t by, uint32_t pid, uint32_t status)
{
    ev(ts, KD_EV_PROC_EXIT | DBG_FUNC_START, 0, by, pid, status, 0, 0);
    ev(ts + 1, KD_EV_PROC_EXIT | DBG_FUNC_END, 0, by, pid, status, 0, 0);
}

static size_t find(size_t from, uint16_t type)
{
    for (size_t i = from; i < g_seen.n; i++)
        if (g_seen.type[i] == type) return i;
    return SIZE_MAX;
}

static size_t count(uint16_t type)
{
    size_t k = 0;
    for (size_t i = 0; i < g_seen.n; i++) k += g_seen.type[i] == type;
    return k;
}

/* A record logged by tid (an interrupt's END: changes nothing else). An exec's
 * set-id check waits for the first record of the thread that runs the new
 * image. */
static void ran(uint64_t ts, uint64_t tid)
{
    ev(ts, KD_EV_INTR | DBG_FUNC_END, 7, tid, 0, 0, 0, 0);
}

static void string_exec(uint64_t ts, uint64_t new_tid)
{
    ev(ts, KD_EV_STRING_EXEC, 0, new_tid, 0x6c6c656873ull /* "shell" */, 0, 0, 0);
}

/* A launch that forks a child, which execs (execve: a new tid), names a
 * thread, fails another exec, and exits; then the target exits. */
static void test_child_fork_exec(void)
{
    Decoder *d = make_life(CAPTURE_LAUNCHED, CAPTURE_FOLLOW_CHILDREN, true);
    pi_user(501, 88, "/bin/child");
    newthread(10, 1, T1, PID, 0, 77);                 /* 0: THREAD_CREATED T1 */
    newthread(20, OTHER, 7001, FOREIGN, 0, 99);       /* another process: nothing */
    newthread(30, T1, C1, CHILD, 0, 88);              /* 1, 2: PROCESS_CREATED, THREAD_CREATED C1 */
    newthread(40, T1, 7002, FOREIGN, 0, 99);          /* a thread made in an existing task: no child */
    uint64_t u[3] = { 0x100001000ull, 0x100002000ull, 0x100003000ull };
    timer_sample(50, 1, C1, u, 3);                    /* 3: the child's sample */
    wake(60, 2, C1, OTHER);                           /* 4 */
    /* the child's execve: the exec copy, EXEC and its string (both name C2
     * in arg5 but are logged by C1: the check must wait) */
    newthread(70, C1, C2, CHILD, 1, 88);              /* pending: nothing */
    exec_ev(80, CHILD, C2);                           /* 5: EXITED C1 now; 6: EXEC kept a place */
    string_exec(80, C2);
    ev(81, KD_EV_SCHED, 1, C1, 0, C2, 0, 0);          /* C2 in while the check waits: not sent */
    proc_exit(82, C1, CHILD, 0);                      /* the shadow process: ignored */
    feed(d);
    Seen *s = &g_seen;
    CHECK(g_pi_calls == 0 && count(EVENT_PROCESS_EXEC) == 0 && count(EVENT_CONTEXT_SWITCH) == 0);
    /* a traced thread switches to C2 while its check waits: sent, before the
     * PROCESS_EXEC's kept place is filled, with C2 as 0 (7) */
    ev(83, KD_EV_SCHED, 2, T1, 0, C2, 0, 0);
    ev(84, KD_EV_THREAD_TERM, 1, C2, C1, 0, 0, 0);    /* logged by C2: the check; 6 filled, 8: CREATED C2 */
    uint64_t nm[8] = { 0 }; /* 39 bytes: two records */
    memcpy(nm, "a-thread-name-longer-than-32-bytes-long", 39);
    ev(90, KD_EV_THREADNAME | DBG_FUNC_START, 1, C2, nm[0], nm[1], nm[2], nm[3]);
    ev(91, KD_EV_THREADNAME | DBG_FUNC_END, 1, C2, nm[4], nm[5], nm[6], nm[7]); /* 9: THREAD_NAMED */
    timer_sample(100, 1, C2, u, 3);                   /* 10 */
    newthread(110, C2, C3, CHILD, 1, 88);             /* an exec that fails: */
    ev(111, KD_EV_THREAD_TERM, 1, C2, C3, 0, 0, 0);   /* dropped, never announced */
    proc_exit(112, OTHER, PID, 0);                    /* forged (anyone may log DBG_BSD): ignored */
    ev(120, KD_EV_SCHED, 1, C2, 0, OTHER, 0, 0);      /* 11: C2's last switch-out, to another process */
    proc_exit(121, C2, CHILD, 3u << 8);               /* 12: PROCESS_EXITED, exit(3) */
    ev(125, KD_EV_THREAD_TERM, 1, OTHER, C2, 0, 0, 0);/* 13: THREAD_EXITED C2, after its switch */
    feed(d);
    decode_flush(d, &g_sink); /* the exec holds later records for dyld's first image (T1h) */
    static const uint16_t want[14] = {
        EVENT_THREAD_CREATED, EVENT_PROCESS_CREATED, EVENT_THREAD_CREATED, EVENT_SAMPLE, EVENT_WAKEUP,
        EVENT_THREAD_EXITED, EVENT_PROCESS_EXEC, EVENT_CONTEXT_SWITCH, EVENT_THREAD_CREATED, EVENT_THREAD_NAMED,
        EVENT_SAMPLE, EVENT_CONTEXT_SWITCH, EVENT_PROCESS_EXITED, EVENT_THREAD_EXITED,
    };
    CHECK(s->n == 14);
    if (s->n != 14)
        for (size_t i = 0; i < s->n; i++)
            fprintf(stderr, "  %zu: type %u time %llu a %llu b %llu\n", i, s->type[i], (unsigned long long)s->time[i],
                    (unsigned long long)s->a[i], (unsigned long long)s->b[i]);
    for (size_t i = 0; i < 14 && i < s->n; i++) CHECK(s->type[i] == want[i]);
    if (s->n == 14) {
        CHECK(s->a[0] == T1 && s->b[0] == PID);
        CHECK(s->a[1] == CHILD && s->b[1] == PID);
        CHECK(s->a[2] == C1 && s->b[2] == CHILD);
        CHECK(s->a[3] == C1 && s->c[3] == CHILD);
        CHECK(s->a[4] == C1 && s->b[4] == OTHER);
        CHECK(s->a[5] == C1 && s->b[5] == CHILD && s->time[5] == 80);
        CHECK(s->a[6] == CHILD && strcmp(s->str[6], "/bin/child") == 0 && s->time[6] == 80);
        CHECK(s->a[7] == T1 && s->b[7] == 0 && s->time[7] == 83);
        CHECK(s->a[8] == C2 && s->b[8] == CHILD);
        CHECK(s->a[9] == C2 && s->b[9] == CHILD && strcmp(s->str[9], "a-thread-name-longer-th") == 0);
        CHECK(s->flags[9] == 39);
        CHECK(s->a[10] == C2 && s->c[10] == CHILD);
        CHECK(s->a[11] == C2 && s->b[11] == OTHER);
        CHECK(s->a[12] == CHILD && s->b[12] == 3 && s->flags[12] == EXIT_STATUS_KNOWN);
        CHECK(s->a[13] == C2 && s->time[13] == 125);
    }
    CHECK(g_pi_calls == 1);
    DecodeStats st;
    decode_stats(d, &st);
    CHECK(st.processes_created == 1 && st.execs == 1 && st.exec_failed == 1 && st.process_exits == 1);
    CHECK(st.threads_named == 1 && st.samples_on_cpu == 2 && st.setid_excluded == 0);
    CHECK(decode_ended(d) == 0);

    /* the child's pid is reused by an unrelated process (another unique id,
     * made by a thread that is not traced): nothing of it is sent */
    size_t before = s->n;
    newthread(130, OTHER, 6100, CHILD, 0, 89);
    ev(131, KD_EV_SCHED, 1, 6100, 0, OTHER, 0, 0);
    wake(132, 1, 6100, OTHER);
    timer_sample(133, 1, 6100, u, 3);
    ev(134, KD_EV_THREADNAME | DBG_FUNC_START | DBG_FUNC_END, 1, 6100, 0x41, 0, 0, 0);
    exec_ev(135, CHILD, 6100);
    ran(136, 6100);
    proc_exit(137, 6100, CHILD, 0);
    ev(138, KD_EV_THREAD_TERM, 1, OTHER, 6100, 0, 0, 0);
    feed(d);
    decode_flush(d, &g_sink);
    CHECK(s->n == before);
    /* reused again, now by a fork of the target: a child again */
    newthread(140, T1, 6200, CHILD, 0, 91);
    feed(d);
    CHECK(s->n == before + 2 && s->type[before] == EVENT_PROCESS_CREATED && s->a[before] == CHILD);
    /* the target exits (killed by signal 9) while that child lives: not over */
    proc_exit(200, T1, PID, 9);
    feed(d);
    CHECK(s->n == before + 3 && s->type[before + 2] == EVENT_PROCESS_EXITED && s->b[before + 2] == 9 &&
          s->flags[before + 2] == (EXIT_STATUS_KNOWN | EXIT_SIGNALED));
    CHECK(decode_ended(d) == 0);
    proc_exit(210, 6200, CHILD, 0);
    feed(d);
    CHECK(decode_ended(d) == STOP_TARGET_EXITED);
    CHECK(s->order_ok && s->size_ok);
    decode_destroy(d);

    /* the same fork without CAPTURE_FOLLOW_CHILDREN: nothing of the child */
    d = make_life(CAPTURE_LAUNCHED, 0, true);
    newthread(10, 1, T1, PID, 0, 77);
    newthread(30, T1, C1, CHILD, 0, 88);
    timer_sample(50, 1, C1, u, 3);
    wake(60, 2, C1, OTHER);
    feed(d);
    CHECK(s->n == 1 && s->type[0] == EVENT_THREAD_CREATED && s->a[0] == T1);
    decode_stats(d, &st);
    CHECK(st.samples_filtered == 1);
    decode_destroy(d);
}

/* Each half of the child rule, the guessed-pid exclusions, and a plain
 * posix_spawn. */
static void test_child_rule(void)
{
    Decoder *d = make_life(CAPTURE_LAUNCHED, CAPTURE_FOLLOW_CHILDREN, true);
    pi_user(501, 90, "/bin/spawned");
    newthread(10, 1, T1, PID, 0, 77);
    /* pid 702 has a live thread: a thread the target makes there (an unseen
     * unique id even) is not a child */
    newthread(20, OTHER, 7101, 702, 0, 0x55);
    newthread(21, T1, 7102, 702, 0, 0x56);
    /* pid 703 has no live thread but its unique id was seen: not a child */
    newthread(30, OTHER, 7201, 703, 0, 0x57);
    ev(31, KD_EV_THREAD_TERM, 0, OTHER, 7201, 0, 0, 0);
    newthread(32, T1, 7202, 703, 0, 0x57);
    feed(d);
    CHECK(count(EVENT_PROCESS_CREATED) == 0 && count(EVENT_THREAD_CREATED) == 1);
    /* a plain posix_spawn: the spawned thread runs the image and keeps its tid */
    newthread(40, T1, 6004, 601, 0, 90);
    exec_ev(50, 601, 6004);
    string_exec(50, 6004);
    ran(51, 6004);
    feed(d);
    decode_flush(d, &g_sink);
    Seen *s = &g_seen;
    CHECK(count(EVENT_PROCESS_CREATED) == 1 && count(EVENT_PROCESS_EXEC) == 1 && count(EVENT_THREAD_CREATED) == 2 &&
          count(EVENT_THREAD_EXITED) == 0);
    size_t x = find(0, EVENT_PROCESS_EXEC);
    CHECK(x != SIZE_MAX && s->a[x] == 601 && strcmp(s->str[x], "/bin/spawned") == 0);
    /* that child exits and the target forks again into the same pid (a traced
     * entry that exited): a child again */
    proc_exit(60, 6004, 601, 0);
    ev(62, KD_EV_THREAD_TERM, 0, OTHER, 6004, 0, 0, 0);
    newthread(70, T1, 6005, 601, 0, 93);
    feed(d);
    CHECK(count(EVENT_PROCESS_CREATED) == 2 && count(EVENT_PROCESS_EXITED) == 1);
    decode_destroy(d);

    /* attach without a thread map: a thread whose pid came from a kperf stack
     * is neither believed for a child nor for an exit */
    d = make_life(CAPTURE_ATTACHED, CAPTURE_FOLLOW_CHILDREN, true);
    uint64_t u[2] = { 0x100001000ull, 0x100002000ull };
    timer_sample(10, 1, 8001, u, 2); /* 8001 gets the target's pid, guessed */
    newthread(20, 8001, 8002, 704, 0, 0x60);
    proc_exit(30, 8001, PID, 0);
    feed(d);
    CHECK(count(EVENT_SAMPLE) == 1 && count(EVENT_PROCESS_CREATED) == 0 && count(EVENT_PROCESS_EXITED) == 0);
    CHECK(decode_ended(d) == 0);
    decode_destroy(d);
}

/* Set-id: the check waits for the new image, fails closed, and an excluded
 * process sends nothing more. */
static void test_setid(void)
{
    uint64_t u[2] = { 0x100001000ull, 0x100002000ull };
    /* target launched: its exec is checked once the new image runs */
    Decoder *d = make_life(CAPTURE_LAUNCHED, 0, true);
    pi_user(501, 77, "/Users/me/prog");
    decode_seed_thread(d, T1, PID, 5, &g_sink);       /* the held child's thread */
    decode_seed_done(d);
    newthread(10, T1, T2, PID, 1, 77);
    exec_ev(20, PID, T2);
    string_exec(20, T2);
    feed(d);
    CHECK(g_pi_calls == 0);
    ran(25, T2);
    feed(d);
    decode_flush(d, &g_sink);
    Seen *s = &g_seen;
    CHECK(g_pi_calls == 1);
    CHECK(s->n == 4 && s->type[0] == EVENT_THREAD_CREATED && s->type[1] == EVENT_THREAD_EXITED &&
          s->type[2] == EVENT_PROCESS_EXEC && s->type[3] == EVENT_THREAD_CREATED && s->a[3] == T2);
    CHECK(s->n == 4 && s->time[2] == 20);
    decode_destroy(d);

    /* each way to fail: set-uid, set-id tainted, another unique id, unreadable,
     * no reader, the user unknown (uid 0), the unique id unknown (no NEWTHREAD
     * gave one), the new image not seen running within the hold limit, nor by
     * the end */
    for (int k = 0; k < 9; k++) {
        g_cfg_uid = k == 5 ? 0 : 501;
        d = make_life(CAPTURE_LAUNCHED, 0, k != 4);
        pi_user(k == 5 ? 0 : 501, 77, "/usr/bin/su");
        if (k == 0) g_pi.euid = 0;
        if (k == 1) g_pi.flags = KD_PROC_SUGID;
        if (k == 2) g_pi.uniqueid = 78;
        if (k == 3) g_pi_err = 3;
        if (k == 6) g_pi.uniqueid = 0;
        uint64_t uq = k == 6 ? 0 : 77;
        newthread(10, 1, T1, PID, 0, uq);
        newthread(20, T1, T2, PID, 1, uq);
        exec_ev(30, PID, T2);
        if (k < 7) ran(35, T2);
        if (k == 7) ran(30 + DECODE_HOLD_NS, OTHER);  /* too late: excluded before T2's records */
        timer_sample(30 + DECODE_HOLD_NS + 10, 1, T2, u, 2); /* not sent */
        ev(30 + DECODE_HOLD_NS + 50, KD_EV_SCHED, 1, T2, 0, OTHER, 0, 0);   /* not sent */
        wake(30 + DECODE_HOLD_NS + 60, 1, T2, OTHER);                       /* not sent */
        ev(30 + DECODE_HOLD_NS + 70, KD_EV_THREADNAME | DBG_FUNC_START | DBG_FUNC_END, 1, T2, 0x41, 0, 0, 0);
        proc_exit(30 + DECODE_HOLD_NS + 80, T2, PID, 0);
        if (k == 8) g_n = 3; /* only up to the EXEC: the end comes first */
        feed(d);
        decode_flush(d, &g_sink);
        size_t m = find(0, EVENT_MESSAGE);
        CHECK(m != SIZE_MAX && s->a[m] == PID && s->flags[m] == MESSAGE_SETID_EXCLUDED && s->time[m] == 30);
        CHECK(s->n == 3 && count(EVENT_PROCESS_EXEC) == 0 && count(EVENT_SAMPLE) == 0 &&
              count(EVENT_CONTEXT_SWITCH) == 0 && count(EVENT_PROCESS_EXITED) == 0 && count(EVENT_THREAD_NAMED) == 0);
        CHECK(decode_ended(d) == STOP_SETID);
        if (k >= 7) CHECK(g_pi_calls == 0); /* never read: excluded unseen */
        decode_destroy(d);
    }
    g_cfg_uid = 501;

    /* a followed child becomes set-id: the target goes on; the child's thread
     * waking a target thread is sent as tid 0, pid 0; when the target exits
     * the excluded child does not keep the capture going */
    d = make_life(CAPTURE_LAUNCHED, CAPTURE_FOLLOW_CHILDREN, true);
    pi_user(501, 88, "/usr/bin/sudo");
    g_pi.svuid = 0;
    newthread(10, 1, T1, PID, 0, 77);
    newthread(20, T1, C1, CHILD, 0, 88);
    newthread(30, C1, C2, CHILD, 1, 88);
    exec_ev(40, CHILD, C2);
    timer_sample(50, 1, C2, u, 2);
    wake(60, 1, T1, C2);
    ev(70, KD_EV_SCHED, 1, C2, 0, T1, 0, 0);
    feed(d);
    decode_flush(d, &g_sink);
    size_t m = find(0, EVENT_MESSAGE);
    CHECK(m != SIZE_MAX && s->a[m] == CHILD);
    size_t w = find(0, EVENT_WAKEUP), sw = find(0, EVENT_CONTEXT_SWITCH);
    CHECK(w != SIZE_MAX && s->b[w] == 0 && s->c[w] == 0);
    CHECK(sw != SIZE_MAX && s->a[sw] == 0 && s->b[sw] == T1);
    CHECK(count(EVENT_SAMPLE) == 0 && count(EVENT_PROCESS_EXEC) == 0 && decode_ended(d) == 0);
    proc_exit(90, T1, PID, 0);
    feed(d);
    CHECK(count(EVENT_PROCESS_EXITED) == 1 && decode_ended(d) == STOP_TARGET_EXITED);
    CHECK(s->order_ok && s->size_ok);
    decode_destroy(d);
}

/* A followed child (pid CHILD, unique id 88) of the launched target T1. */
static Decoder *with_child(void)
{
    Decoder *d = make_life(CAPTURE_LAUNCHED, CAPTURE_FOLLOW_CHILDREN, true);
    newthread(10, 1, T1, PID, 0, 77);
    newthread(20, T1, C1, CHILD, 0, 88);
    return d;
}

/* Pid reuse, an exec while a check waits, the check while a thread switches
 * to the new image, and the recheck after a lost-events record. */
static void test_reuse_and_rechecks(void)
{
    Seen *s = &g_seen;
    /* an exited child's pid reused with no unique id in the record: not
     * traced; then the target forks into it again: a child again (the old
     * unique id was forgotten) */
    Decoder *d = with_child();
    pi_user(501, 88, "/bin/child");
    proc_exit(30, C1, CHILD, 0);
    ev(32, KD_EV_THREAD_TERM, 0, OTHER, C1, 0, 0, 0);
    newthread(40, OTHER, 6100, CHILD, 0, 0);
    ev(41, KD_EV_SCHED, 1, 6100, 0, OTHER, 0, 0);
    wake(42, 1, 6100, OTHER);
    feed(d);
    CHECK(count(EVENT_CONTEXT_SWITCH) == 0 && count(EVENT_WAKEUP) == 0 && count(EVENT_THREAD_CREATED) == 2);
    ev(43, KD_EV_THREAD_TERM, 0, OTHER, 6100, 0, 0, 0);
    newthread(50, T1, 6101, CHILD, 0, 88);
    feed(d);
    CHECK(count(EVENT_PROCESS_CREATED) == 2);
    decode_destroy(d);

    /* a child whose exit was lost; its pid shows another unique id: not traced */
    d = with_child();
    ev(30, KD_EV_THREAD_TERM, 0, OTHER, C1, 0, 0, 0);
    newthread(40, OTHER, 6200, CHILD, 0, 89);
    ev(41, KD_EV_SCHED, 1, 6200, 0, OTHER, 0, 0);
    wake(42, 1, 6200, OTHER);
    feed(d);
    CHECK(count(EVENT_THREAD_CREATED) == 2 && count(EVENT_CONTEXT_SWITCH) == 0 && count(EVENT_WAKEUP) == 0);
    decode_destroy(d);

    /* an EXEC for an exited child's pid (its NEWTHREAD lost): not traced, not checked */
    d = with_child();
    pi_user(501, 88, "/bin/child");
    proc_exit(30, C1, CHILD, 0);
    ev(32, KD_EV_THREAD_TERM, 0, OTHER, C1, 0, 0, 0);
    exec_ev(40, CHILD, 6300);
    ran(41, 6300);
    feed(d);
    decode_flush(d, &g_sink);
    CHECK(count(EVENT_PROCESS_EXEC) == 0 && g_pi_calls == 0);
    decode_destroy(d);

    /* the pid of a child whose exec check waits is reused: that check ends
     * (excluded) at once */
    d = with_child();
    pi_user(501, 88, "/bin/child");
    newthread(30, C1, C2, CHILD, 1, 88);
    exec_ev(40, CHILD, C2);
    newthread(50, OTHER, 6400, CHILD, 0, 90);
    feed(d);
    size_t m = find(0, EVENT_MESSAGE);
    CHECK(m != SIZE_MAX && s->a[m] == CHILD && s->time[m] == 40);
    decode_destroy(d);

    /* a second exec before the first image ran: the first check fails
     * closed, and the excluded process's second exec is not checked */
    d = with_child();
    pi_user(501, 88, "/bin/child");
    newthread(30, C1, C2, CHILD, 1, 88);
    exec_ev(40, CHILD, C2);
    newthread(45, 1, C3, CHILD, 1, 88);
    exec_ev(50, CHILD, C3);
    ran(55, C3);
    feed(d);
    decode_flush(d, &g_sink);
    CHECK(count(EVENT_MESSAGE) == 1 && count(EVENT_PROCESS_EXEC) == 0 && g_pi_calls == 0);
    decode_destroy(d);

    /* a child execs a set-id image; a traced thread switches to the new
     * thread before it logs anything: the new thread is sent as 0 */
    d = with_child();
    pi_user(501, 88, "/usr/bin/sudo");
    g_pi.euid = 0;
    newthread(30, C1, C2, CHILD, 1, 88);
    exec_ev(40, CHILD, C2);
    ev(45, KD_EV_SCHED, 1, T1, 0, C2, 0, 0);
    wake(46, 2, T1, C2);
    ran(50, C2);
    feed(d);
    decode_flush(d, &g_sink);
    size_t sw = find(0, EVENT_CONTEXT_SWITCH), w = find(0, EVENT_WAKEUP);
    CHECK(sw != SIZE_MAX && s->a[sw] == T1 && s->b[sw] == 0);
    CHECK(w != SIZE_MAX && s->b[w] == 0 && s->c[w] == 0);
    CHECK(count(EVENT_MESSAGE) == 1 && count(EVENT_PROCESS_EXEC) == 0);
    decode_destroy(d);

    /* a plain posix_spawn of a set-id image whose EXEC fell in a lost-events
     * gap: the child is checked again at the lost record and excluded; the
     * target is not read there */
    for (int ok = 0; ok < 2; ok++) {
        d = with_child();
        pi_user(501, 88, "/usr/bin/sudo");
        if (!ok) g_pi.svuid = 0;
        ev(30, KD_EV_LOST_EVENTS, 0, 0, 0, 0, 0, 0);
        ev(40, KD_EV_SCHED, 1, C1, 0, OTHER, 0, 0);
        wake(41, 1, C1, OTHER);
        ev(42, KD_EV_THREADNAME | DBG_FUNC_START | DBG_FUNC_END, 1, C1, 0x41, 0, 0, 0);
        newthread(43, C1, 6500, CHILD, 0, 88);
        proc_exit(44, C1, CHILD, 0);
        feed(d);
        decode_flush(d, &g_sink);
        CHECK(g_pi_calls == 1);
        if (!ok) {
            m = find(0, EVENT_MESSAGE);
            CHECK(m != SIZE_MAX && s->a[m] == CHILD && s->time[m] == 30);
            CHECK(count(EVENT_CONTEXT_SWITCH) == 0 && count(EVENT_WAKEUP) == 0 && count(EVENT_THREAD_NAMED) == 0 &&
                  count(EVENT_THREAD_CREATED) == 2 && count(EVENT_PROCESS_EXITED) == 0);
        } else {
            CHECK(count(EVENT_MESSAGE) == 0 && count(EVENT_CONTEXT_SWITCH) == 1 && count(EVENT_THREAD_CREATED) == 3 &&
                  count(EVENT_PROCESS_EXITED) == 1);
        }
        decode_destroy(d);
    }
}

/* Forged kperf stacks, the idle thread, and a seeded attach. */
static void test_filter(void)
{
    uint64_t u[2] = { 0x100001000ull, 0x100002000ull };
    uint64_t other_tid = 9100;
    for (int k = 0; k < 3; k++) {
        /* 0 launch, 1 attach without a thread map, 2 attach seeded (the other
         * thread is not in the seed: only "seeded" stops the guess) */
        Decoder *d = make_life(k == 0 ? CAPTURE_LAUNCHED : CAPTURE_ATTACHED, 0, true);
        if (k == 2) {
            decode_seed_thread(d, T1, PID, 1, &g_sink);
            decode_seed_thread(d, IDLE, 0, 1, &g_sink);
            decode_seed_done(d);
        } else {
            newthread(1, 1, T1, PID, 0, 77);
        }
        timer_sample(10, 1, other_tid, u, 2);         /* a stack on a thread of unknown pid */
        ev(20, KD_EV_MACH_IDLE | DBG_FUNC_START, 2, IDLE, 0, 0, 0, 0);
        ev(30, KD_EV_SCHED, 2, IDLE, 0, T1, 0, 0);    /* idle out, T1 in */
        ev(40, KD_EV_SCHED, 2, T1, 0, IDLE, 0, 0);    /* T1 out, idle in */
        feed(d);
        Seen *s = &g_seen;
        DecodeStats st;
        decode_stats(d, &st);
        CHECK(count(EVENT_THREAD_CREATED) == 1);
        CHECK(count(EVENT_SAMPLE) == (k == 1 ? 1u : 0u) && st.samples_filtered == (k == 1 ? 0u : 1u));
        size_t a = find(0, EVENT_CONTEXT_SWITCH), b = a == SIZE_MAX ? a : find(a + 1, EVENT_CONTEXT_SWITCH);
        CHECK(a != SIZE_MAX && b != SIZE_MAX);
        if (b != SIZE_MAX) CHECK(s->a[a] == 0 && s->b[a] == T1 && s->a[b] == T1 && s->b[b] == 0);
        decode_destroy(d);
    }
    /* a thread of a user process logging MACH_IDLE is not believed */
    Decoder *d = make_life(CAPTURE_LAUNCHED, 0, true);
    newthread(1, 1, T1, PID, 0, 77);
    newthread(2, 1, 7001, FOREIGN, 0, 99);
    ev(3, KD_EV_MACH_IDLE | DBG_FUNC_START, 2, 7001, 0, 0, 0, 0);
    ev(4, KD_EV_SCHED, 2, 7001, 0, T1, 0, 0);
    feed(d);
    size_t a = find(0, EVENT_CONTEXT_SWITCH);
    CHECK(a != SIZE_MAX && g_seen.a[a] == 7001);
    decode_destroy(d);
}

/* T5c: after a kernel lost-events record a launch goes on for every thread
 * already known, but a thread whose NEWTHREAD was in the gap is never given a
 * pid (no kperf-stack guess in a launch), so none of its samples is sent. The
 * selftest's first forced-loss run (stalled from the launch on) lost the
 * target's exec and every thread that way: 0 samples in the whole capture. */
static void test_after_lost(void)
{
    uint64_t u[2] = { 0x100001000ull, 0x100002000ull };
    Decoder *d = make_life(CAPTURE_LAUNCHED, 0, true);
    newthread(1, 1, T1, PID, 0, 77);
    timer_sample(10, 1, T1, u, 2);
    ev(20, KD_EV_LOST_EVENTS, 0, 0, 0, 0, 0, 0); /* wrap: the oldest records are gone */
    timer_sample(30, 1, T1, u, 2);                /* known before the gap: still sent */
    timer_sample(40, 2, 9200, u, 2);              /* created in the gap: filtered */
    timer_sample(50, 1, T1, u, 2);
    feed(d);
    DecodeStats st;
    decode_stats(d, &st);
    CHECK(count(EVENT_LOST) == 1);
    CHECK(count(EVENT_SAMPLE) == 3 && st.samples_filtered == 1);
    size_t l = find(0, EVENT_LOST), a = find(l == SIZE_MAX ? 0 : l, EVENT_SAMPLE);
    CHECK(l != SIZE_MAX && a != SIZE_MAX && g_seen.a[a] == T1);
    decode_destroy(d);
}

/* T5e: the selftest's forced-loss workload ("flood": two threads hand a turn
 * back and forth through condition variables) with lost-events records at
 * every place in a hand-off, half of them with the record at that place lost
 * in the gap. Each hand-off is one switch (the waker blocks straight into the
 * woken thread, the common case) and one wait stack; whatever the gaps leave
 * of per-thread state, the decoder sends at most one wait sample per wait
 * record and per wait stack, exactly one switch per MACH_SCHED, never two
 * waits of a thread at one time, and no more wait time per thread than the
 * capture is long. */
static void test_flood_lost(void)
{
    enum { ROUNDS = 400, PER = 7 };
    Decoder *d = make_life(CAPTURE_LAUNCHED, 0, true);
    newthread(1, 1, T1, PID, 0, 77);
    newthread(2, T1, T2, PID, 0, 77);
    feed(d);
    uint64_t lz_fed = 0, gen_fed = 0, sched_fed = 0, gaps = 0, ts = 0;
    for (int r = 0; r < ROUNDS; r++) {
        uint64_t x = r % 2 ? T2 : T1, y = r % 2 ? T1 : T2;
        ts = 1000 + (uint64_t)r * 100;
        KdBuf one[PER];
        g_n = 0;
        wake(ts, 0, y, x);
        ev(ts + 10, KD_EV_SCHED, 0, x, 0, y, 0, 0);                  /* x blocks into y */
        ev(ts + 11, KD_EV_LZ_WAITSAMPLE, 0, y, 101, 0, 0, 0);        /* y waited since its switch-out */
        ev(ts + 12, KD_EV_GEN_EVENT | DBG_FUNC_START, 0, y, 9, KD_ACTION_WAIT, 0, 0);
        ev(ts + 13, KD_EV_CS_UHDR, 0, y, 0x45, 2, 0, 0);
        ev(ts + 14, KD_EV_CS_UDATA, 0, y, 0x100001000ull + (uint64_t)r, 0x100002000ull, 0, 0);
        ev(ts + 15, KD_EV_GEN_EVENT | DBG_FUNC_END, 0, y, 9, 0, 0, 0);
        memcpy(one, g_ev, sizeof one);
        g_n = 0;
        int at = r % 7 == 3 ? (r / 7) % PER : -1;  /* a gap after record `at` */
        bool drop = at >= 0 && (r / 7) % 2;        /* and the record after it lost in it */
        for (int i = 0; i < PER; i++) {
            if (drop && i == at + 1) continue;
            g_ev[g_n++] = one[i];
            uint32_t id = one[i].debugid & KDBG_EVENTID_MASK;
            lz_fed += id == KD_EV_LZ_WAITSAMPLE;
            sched_fed += id == KD_EV_SCHED;
            gen_fed += id == KD_EV_GEN_EVENT && (one[i].debugid & DBG_FUNC_START);
            if (i == at) {
                ev(one[i].timestamp, KD_EV_LOST_EVENTS, 0, 0, gaps % 2, 0, 0, 0);
                gaps++;
            }
        }
        feed(d);
    }
    decode_flush(d, &g_sink);
    DecodeStats st;
    decode_stats(d, &st);
    Seen *s = &g_seen;
    uint64_t waits = 0, on_cpu = 0, sum[2] = { 0, 0 }, last[2] = { 0, 0 };
    bool same_time = false;
    for (size_t i = 0; i < s->n; i++) {
        if (s->type[i] != EVENT_SAMPLE) continue;
        if ((s->flags[i] >> 16) != SAMPLE_WAIT) {
            on_cpu++;
            continue;
        }
        waits++;
        int k = s->a[i] == T2;
        if (last[k] == s->time[i]) same_time = true;
        last[k] = s->time[i];
        if (!(s->flags[i] & SAMPLE_WAIT_UNKNOWN)) sum[k] += s->b[i];
    }
    CHECK(gaps > 40 && count(EVENT_LOST) == gaps && st.lost_records == gaps);
    CHECK(count(EVENT_CONTEXT_SWITCH) == sched_fed && st.switches == sched_fed);
    CHECK(waits <= lz_fed && waits <= gen_fed && waits == st.samples_wait);
    CHECK(waits + 2 * gaps >= ROUNDS);       /* a gap costs at most the hand-off it cuts and the next */
    CHECK(on_cpu <= gaps);                   /* a stack whose start was lost reads as on-CPU */
    CHECK(!same_time && st.lz_spurious == 0); /* the epoch keeps a wait after a lost switch-out */
    CHECK(sum[0] <= ts && sum[1] <= ts);
    CHECK(s->order_ok && s->size_ok);
    decode_destroy(d);
}

/* --------------------------------------------------------- recorded traces */

#define REPORT_THREADS 64
#define TIDS           (1u << 12)

typedef struct {
    uint64_t on_cpu, waits;
    struct {
        uint64_t tid, samples, wakeups, waits, waker, waker_count;
    } t[REPORT_THREADS];
    int n;
} Report;

/* The spike's printed report: totals and the thread table. */
static bool read_report(const char *path, Report *r)
{
    FILE *f = fopen(path, "r");
    if (!f) return false;
    memset(r, 0, sizeof *r);
    char line[512];
    bool table = false, totals = false;
    while (fgets(line, sizeof line, f)) {
        unsigned long long a, b;
        if (sscanf(line, "on-cpu samples: %llu in %*f s (%*f/s); wait stacks: %llu", &a, &b) == 2) {
            r->on_cpu = a;
            r->waits = b;
            totals = true;
        } else if (strstr(line, "woken most by")) {
            table = true;
        } else if (table && strncmp(line, "total on-cpu", 12) == 0) {
            table = false;
        } else if (table && r->n < REPORT_THREADS) {
            unsigned long long tid, samples, sw, pre, wk, ws, waker = 0, wc = 0;
            double ms, wms;
            char rest[256] = "";
            if (sscanf(line, "%llu %lf %llu %llu %llu %llu %llu %lf %255[^\n]", &tid, &ms, &samples, &sw, &pre, &wk, &ws,
                       &wms, rest) < 8)
                continue;
            sscanf(rest, "thread %llu (%llu)", &waker, &wc);
            r->t[r->n].tid = tid;
            r->t[r->n].samples = samples;
            r->t[r->n].wakeups = wk;
            r->t[r->n].waits = ws;
            r->t[r->n].waker = waker;
            r->t[r->n].waker_count = wc;
            r->n++;
        }
    }
    fclose(f);
    return totals && r->n > 0;
}

/* What the decoder sent, per thread of the target. */
typedef struct {
    uint64_t tid, on_cpu, waits, wakeups, wakeups_intr;
    struct { uint64_t tid, count; } wakers[8];
} TidCount;

typedef struct {
    TidCount t[TIDS];
    uint64_t on_cpu, waits, switches, wakeups, lost, other;
    uint64_t records, created, exited, execs, idle_switches; /* T1f */
    uint64_t longest_wait, last;
    bool     order_ok, size_ok, pid_ok;
    uint32_t pid;
} Totals;

static TidCount *tid_count(Totals *x, uint64_t tid)
{
    for (unsigned i = 0; i < TIDS; i++) {
        TidCount *c = &x->t[(tid * 0x9e3779b97f4a7c15ull + i) & (TIDS - 1)];
        if (c->tid == tid) return c;
        if (c->tid == 0) {
            c->tid = tid;
            return c;
        }
    }
    return NULL;
}

static void count_rec(void *ctx, const RecordHeader *h)
{
    Totals *x = ctx;
    uint64_t t;
    memcpy(&t, (const uint8_t *)h + sizeof *h, 8);
    if (t < x->last) x->order_ok = false;
    x->last = t;
    if (h->size % 8 || h->size < 16) x->size_ok = false;
    x->records++;
    if (h->type == EVENT_THREAD_CREATED) x->created++;
    if (h->type == EVENT_THREAD_EXITED) x->exited++;
    if (h->type == EVENT_PROCESS_EXEC) x->execs++;
    if (h->type == EVENT_CONTEXT_SWITCH) {
        const EventContextSwitch *e = (const EventContextSwitch *)(const void *)h;
        if (e->in_tid == 0 || e->out_tid == 0) x->idle_switches++;
    }
    if (h->type == EVENT_SAMPLE) {
        const EventSample *e = (const EventSample *)(const void *)h;
        if (h->size != RECORD_PAD(sizeof *e + e->frame_count * 8) || e->frame_count == 0) x->size_ok = false;
        if (e->pid != x->pid) x->pid_ok = false;
        TidCount *c = tid_count(x, e->tid);
        if (e->kind == SAMPLE_WAIT) {
            x->waits++;
            if (c) c->waits++;
            if (e->wait_ns > x->longest_wait) x->longest_wait = e->wait_ns;
            if ((e->flags & SAMPLE_WAIT_UNKNOWN) && e->wait_ns) x->longest_wait = UINT64_MAX;
        } else {
            x->on_cpu++;
            if (c) c->on_cpu++;
        }
    } else if (h->type == EVENT_WAKEUP) {
        const EventWakeup *e = (const EventWakeup *)(const void *)h;
        x->wakeups++;
        if (e->woken_pid != x->pid) x->pid_ok = false;
        TidCount *c = tid_count(x, e->woken_tid);
        if (!c) return;
        c->wakeups++;
        if (e->flags & WAKEUP_IN_INTERRUPT) c->wakeups_intr++;
        int slot = -1;
        for (int i = 0; i < 8; i++) {
            if (c->wakers[i].tid == e->waker_tid) { slot = i; break; }
            if (slot < 0 && c->wakers[i].count == 0) slot = i;
        }
        if (slot >= 0) {
            c->wakers[slot].tid = e->waker_tid;
            c->wakers[slot].count++;
        }
    } else if (h->type == EVENT_CONTEXT_SWITCH) {
        x->switches++;
    } else if (h->type == EVENT_LOST) {
        x->lost++;
    } else {
        x->other++;
    }
}

/* A T1c recording: its kd_bufs (malloc'd, the test's own scratch) and the
 * header fields; NULL when absent. */
static KdBuf *load_kdraw(const char *path, uint32_t hf[10], size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t hdr[48];
    bool ok = fread(hdr, sizeof hdr, 1, f) == 1 && memcmp(hdr, "KDRAWSP1", 8) == 0;
    CHECK(ok);
    memcpy(hf, hdr + 8, 10 * sizeof *hf);
    CHECK(hf[0] == 1 && hf[1] == 48 && hf[2] == sizeof(KdBuf));
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, (long)hf[1], SEEK_SET);
    *n = (size_t)(size - (long)hf[1]) / sizeof(KdBuf);
    KdBuf *evs = ok && *n ? malloc(*n * sizeof *evs) : NULL;
    CHECK(evs && fread(evs, sizeof *evs, *n, f) == *n);
    fclose(f);
    return evs;
}

/* Decode a recording into x as the backend would for the spike's launch;
 * the decoder is returned for its stats (NULL on failure). */
static Decoder *decode_kdraw(const KdBuf *evs, size_t n, const uint32_t hf[10], Totals *x)
{
    DecodeConfig c;
    memset(&c, 0, sizeof c);
    c.tb_numer = hf[3];
    c.tb_denom = hf[4];
    c.pid = hf[5];
    c.flags = CAPTURE_WAIT_STACKS;
    c.action_timer = hf[7];
    c.action_wait = hf[8];
    c.mode = CAPTURE_LAUNCHED; /* the spike launched spike_target: no kperf-stack pid guess */
    c.offline = true;
    Decoder *d = decode_create(&c);
    if (!d) return NULL;
    memset(x, 0, sizeof *x);
    x->order_ok = x->size_ok = x->pid_ok = true;
    x->pid = c.pid;
    DecodeSink sink = { count_rec, x };
    /* What KERN_KDTHRMAP would have given the backend at enable: the held
     * child's thread (the one that logs the exec copy's NEWTHREAD). */
    for (size_t i = 0; i < n; i++)
        if ((evs[i].debugid & KDBG_EVENTID_MASK) == KD_EV_NEWTHREAD && evs[i].arg3 == 1 && evs[i].arg2 == c.pid) {
            decode_seed_thread(d, evs[i].arg5, c.pid, kd_ticks_to_ns(evs[0].timestamp, c.tb_numer, c.tb_denom),
                               &sink);
            break;
        }
    decode_seed_done(d);
    /* in the read sizes the spike saw (up to 7011 per read) */
    for (size_t off = 0; off < n; off += 4096) decode_batch(d, evs + off, n - off < 4096 ? n - off : 4096, &sink);
    decode_flush(d, &sink);
    return d;
}

/* T5e: the recording again with kernel gaps cut into it: from 20% on, every
 * 3000 kd_bufs the next 500 are dropped and a lost-events record takes their
 * place (alternately one CPU's gap and a wrap), 3 to 4 times the T5c forced-loss
 * run's rate of lost records. Stale per-thread state across a gap (a wait
 * record before it, its stack after; a switch-out lost, the wait kept) must
 * never make more of anything than the whole recording gives: the decoder
 * makes at most one sample per kernel stack and one switch per MACH_SCHED. */
static void test_trace_lost(const char *name, const KdBuf *evs, size_t n, const uint32_t hf[10], const Totals *clean)
{
    KdBuf *cut = malloc(n * sizeof *cut);
    Totals *x = calloc(1, sizeof *x);
    if (!cut || !x) {
        CHECK(!"scratch");
        free(cut);
        free(x);
        return;
    }
    size_t m = 0, gaps = 0, from = n / 5;
    uint64_t lz_kept = 0, sched_kept = 0;
    for (size_t i = 0; i < n;) {
        if (i >= from && (i - from) % 3500 == 3000 && i + 500 < n) {
            KdBuf *l = &cut[m++];
            memset(l, 0, sizeof *l);
            l->timestamp = evs[i].timestamp;
            l->debugid = KD_EV_LOST_EVENTS;
            l->cpuid = evs[i].cpuid;
            l->arg1 = gaps++ % 2; /* 1: this CPU's gap, 0: a wrap */
            i += 500;
            continue;
        }
        uint32_t id = evs[i].debugid & KDBG_EVENTID_MASK;
        lz_kept += id == KD_EV_LZ_WAITSAMPLE;
        sched_kept += id == KD_EV_SCHED || id == KD_EV_STACK_HANDOFF;
        cut[m++] = evs[i++];
    }
    Decoder *d = decode_kdraw(cut, m, hf, x);
    CHECK(d != NULL);
    if (d) {
        DecodeStats st;
        decode_stats(d, &st);
        CHECK(x->lost == gaps && st.lost_records == gaps);
        CHECK(x->waits <= clean->waits && x->waits <= lz_kept);
        CHECK(x->switches <= clean->switches && x->switches <= sched_kept);
        CHECK(x->wakeups <= clean->wakeups);
        /* a wait stack whose PERF_GENERIC start was in a gap is taken as
         * on-CPU (no start: as the spike), at most one per gap edge */
        CHECK(x->on_cpu + x->waits <= clean->on_cpu + clean->waits);
        CHECK(x->on_cpu <= clean->on_cpu + gaps);
        CHECK(x->waits * 2 >= clean->waits && x->on_cpu * 2 >= clean->on_cpu); /* still decoding */
        CHECK(x->order_ok && x->size_ok && x->pid_ok);
        printf("decode %s with %zu cut gaps (T5e): on-cpu %llu (whole %llu), waits %llu (whole %llu, wait records "
               "kept %llu), switches %llu (whole %llu, MACH_SCHED kept %llu), wake-ups %llu (whole %llu)\n",
               name, gaps, (unsigned long long)x->on_cpu, (unsigned long long)clean->on_cpu,
               (unsigned long long)x->waits, (unsigned long long)clean->waits, (unsigned long long)lz_kept,
               (unsigned long long)x->switches, (unsigned long long)clean->switches, (unsigned long long)sched_kept,
               (unsigned long long)x->wakeups, (unsigned long long)clean->wakeups);
    }
    decode_destroy(d);
    free(cut);
    free(x);
}

/* R5: `dup_stacks` is how many of the spike's wait stacks belong to duplicate
 * wait records (the spike counted them), `dup_records` how many duplicates the
 * decoder must drop (one of the 10 kHz ones has no stack). */
static void test_trace(const char *name, uint64_t dup_stacks, uint64_t dup_records)
{
    char path[1024], rpath[1024];
    snprintf(path, sizeof path, "%s/%s.kdraw", KDRAW_DIR, name);
    snprintf(rpath, sizeof rpath, "%s/%s.txt", KDRAW_DIR, name);
    Report rep;
    uint32_t hf[10];
    size_t n = 0;
    KdBuf *evs = read_report(rpath, &rep) ? load_kdraw(path, hf, &n) : NULL;
    if (!evs) {
        printf("decode test: %s or its report is absent: skipped (record it with T1c's command)\n", path);
        return;
    }
    Totals *x = calloc(1, sizeof *x);
    Decoder *d = x ? decode_kdraw(evs, n, hf, x) : NULL;
    if (!d || !x) {
        CHECK(!"decoder or totals");
        free(evs);
        free(x);
        decode_destroy(d);
        return;
    }
    DecodeStats st;
    decode_stats(d, &st);
    uint64_t span_ns = kd_ticks_to_ns(evs[n - 1].timestamp - evs[0].timestamp, hf[3], hf[4]);

    CHECK(st.kd_events == n);
    CHECK(x->on_cpu == rep.on_cpu);
    CHECK(x->waits + dup_stacks == rep.waits);
    CHECK(st.lz_spurious == dup_records);
    CHECK(x->order_ok && x->size_ok && x->pid_ok);
    CHECK(x->longest_wait <= span_ns);
    /* T1f: the target filter forwards under 5% of the input; the lifecycle
     * of a launch: the held child's thread (seeded), ended at the exec, the
     * exec'd main thread and spike_target's two threads */
    /* at 10 kHz the target's own samples alone are 6.1% of the recording, and
     * none may be lost: what is not a sample is held to 1% at both rates */
    CHECK((x->records - x->on_cpu - x->waits) * 100 < n);
    if (rep.on_cpu < 5000) CHECK(x->records * 20 < n);
    CHECK(x->created == 4 && x->exited == 1 && x->execs == 1 && st.threads_created == 4);
    CHECK(x->idle_switches > 0 && st.setid_excluded == 0 && decode_ended(d) == 0);
    printf("decode %s (T1f): forwarded %llu of %zu (%.2f%%), threads created %llu, exited %llu, execs %llu, "
           "switches with the idle thread %llu, stacks of other threads %llu\n",
           name, (unsigned long long)x->records, n, 100.0 * (double)x->records / (double)n,
           (unsigned long long)x->created, (unsigned long long)x->exited, (unsigned long long)x->execs,
           (unsigned long long)x->idle_switches, (unsigned long long)st.samples_filtered);
    bool threads_ok = true;
    int waiter = -1;
    uint64_t fewer = 0;
    for (int i = 0; i < rep.n; i++) {
        TidCount *tc = tid_count(x, rep.t[i].tid);
        if (tc && tc->waits <= rep.t[i].waits) fewer += rep.t[i].waits - tc->waits;
        if (!tc || tc->on_cpu != rep.t[i].samples || tc->waits > rep.t[i].waits) {
            threads_ok = false;
            fprintf(stderr, "%s: thread %llu: samples %llu/%llu, waits %llu/%llu (decoded/spike)\n", name,
                    (unsigned long long)rep.t[i].tid, tc ? (unsigned long long)tc->on_cpu : 0ull,
                    (unsigned long long)rep.t[i].samples, tc ? (unsigned long long)tc->waits : 0ull,
                    (unsigned long long)rep.t[i].waits);
        }
        /* the waiter: woken most by another thread of the target */
        for (int j = 0; j < rep.n; j++)
            if (j != i && rep.t[i].waker == rep.t[j].tid &&
                (waiter < 0 || rep.t[i].waker_count > rep.t[waiter].waker_count))
                waiter = i;
    }
    CHECK(threads_ok && fewer == dup_stacks);
    CHECK(waiter >= 0);
    uint64_t top = 0, top_count = 0, wk = 0, wk_intr = 0;
    if (waiter >= 0) {
        TidCount *tc = tid_count(x, rep.t[waiter].tid);
        if (tc) {
            wk = tc->wakeups;
            wk_intr = tc->wakeups_intr;
            for (int i = 0; i < 8; i++)
                if (tc->wakers[i].count > top_count) {
                    top = tc->wakers[i].tid;
                    top_count = tc->wakers[i].count;
                }
        }
        CHECK(wk == rep.t[waiter].wakeups);
        CHECK(top == rep.t[waiter].waker && top_count == rep.t[waiter].waker_count);
    }
    printf("decode %s: %zu kd_bufs, %.2f s; on-cpu %llu (spike %llu), waits %llu (spike %llu, %llu unknown), "
           "switches %llu, wake-ups %llu (%llu in interrupt), lost %llu; waiter %llu woken %llu (spike %llu, %llu in "
           "interrupt), most by %llu x%llu (spike %llu x%llu); longest known wait %.1f ms; incomplete %llu, "
           "dropped %llu, empty %llu, spurious waits %llu\n",
           name, n, span_ns / 1e9, (unsigned long long)x->on_cpu, (unsigned long long)rep.on_cpu,
           (unsigned long long)x->waits, (unsigned long long)rep.waits, (unsigned long long)st.waits_unknown,
           (unsigned long long)x->switches, (unsigned long long)x->wakeups,
           (unsigned long long)st.wakeups_in_interrupt, (unsigned long long)x->lost,
           waiter >= 0 ? (unsigned long long)rep.t[waiter].tid : 0ull, (unsigned long long)wk,
           waiter >= 0 ? (unsigned long long)rep.t[waiter].wakeups : 0ull, (unsigned long long)wk_intr,
           (unsigned long long)top, (unsigned long long)top_count,
           waiter >= 0 ? (unsigned long long)rep.t[waiter].waker : 0ull,
           waiter >= 0 ? (unsigned long long)rep.t[waiter].waker_count : 0ull,
           x->longest_wait == UINT64_MAX ? -1.0 : x->longest_wait / 1e6, (unsigned long long)st.stacks_incomplete,
           (unsigned long long)st.stacks_dropped, (unsigned long long)st.stacks_empty, (unsigned long long)st.lz_spurious);
    decode_destroy(d);
    test_trace_lost(name, evs, n, hf, x);
    free(x);
    free(evs);
}

int test_macos_decode(void)
{
    failures = 0;
    test_interrupt_flag();
    test_stacks();
    test_wait_after_switch();
    test_lz_duplicate();
    test_switch_reasons();
    test_ring();
    test_child_fork_exec();
    test_child_rule();
    test_setid();
    test_reuse_and_rechecks();
    test_filter();
    test_after_lost();
    test_flood_lost();
    test_trace("trace_1k", 1, 1);
    test_trace("trace_10k", 18, 19);
    return failures;
}
