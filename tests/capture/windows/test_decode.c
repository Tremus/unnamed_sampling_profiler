/* Tests of the ETW decoder, parts 1 and 2, and the ETWRAWS1
 * reader and writer: hand-built records, and the ETW recordings
 * build/etw_1k.raw (compared with tools/spike/etw_report.c's output for it),
 * etw_10k.raw and etw_ctrlc.raw (the target's exit) replayed. Kept in
 * tests/capture/windows/ because it builds ETW records; plain C, so it runs on
 * every platform (a recording is skipped where it is absent). */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "capture/windows/decode.h"
#include "capture/windows/etw_raw.h"

#ifndef ETWRAW_DIR
#define ETWRAW_DIR "build"
#endif

static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define FREQ   10000000ull         /* QPC 10 MHz: 1 tick = 100 ns */
#define MS     10000ull            /* ticks per ms */
#define T0     (1000 * MS)         /* first record */
#define PID    500u
#define TID_A  1000u
#define TID_B  1004u
#define TID_X  2000u               /* another process's thread */
#define PID_X  600u
#define KADDR  0xfffff80000001000ull

static uint64_t ns(uint64_t ticks) { return etw_qpc_to_ns(ticks, FREQ); }

/* ---------------------------------------------------------- collecting sink */

#define MAX_REC 512
#define REC_BYTES (sizeof(EventSample) + 300 * 8)

typedef struct {
    size_t   n;
    uint8_t  rec[MAX_REC][REC_BYTES];
    uint64_t last;
    bool     order_ok;
} Seen;

static void on_rec(void *ctx, const RecordHeader *h)
{
    Seen *s = ctx;
    uint64_t t;
    memcpy(&t, (const uint8_t *)h + 8, 8);
    if (t < s->last) s->order_ok = false;
    s->last = t;
    if (s->n < MAX_REC && h->size <= REC_BYTES) memcpy(s->rec[s->n++], h, h->size);
}

static const RecordHeader *at(const Seen *s, size_t i) { return (const RecordHeader *)(const void *)s->rec[i]; }
static uint64_t time_of(const Seen *s, size_t i) { uint64_t t; memcpy(&t, s->rec[i] + 8, 8); return t; }
#define AS(T, s, i) ((const T *)(const void *)(s)->rec[i])

/* --------------------------------------------------------- record builders */

typedef struct {
    EtwRecord r;
    uint8_t   buf[4096];
} Rec;

static const EtwRecord *mk(Rec *x, uint16_t prov, uint8_t op, uint8_t ver, uint64_t ts, uint16_t cpu, uint32_t len)
{
    memset(x, 0, sizeof *x);
    x->r.ts = ts;
    x->r.pid = ETW_ID_NONE;
    x->r.tid = ETW_ID_NONE;
    x->r.provider = prov;
    x->r.opcode = op;
    x->r.version = ver;
    x->r.cpu = cpu;
    x->r.user_len = len;
    x->r.user = x->buf;
    return &x->r;
}

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static void feed(EtwDecoder *d, const EtwRecord *r, Seen *s)
{
    EtwDecodeSink sink = { on_rec, s };
    etw_decode_record(d, r, &sink);
}

static void thread_start(EtwDecoder *d, Seen *s, uint64_t ts, uint32_t pid, uint32_t tid)
{
    Rec x;
    mk(&x, ETW_PROV_THREAD, ETW_OP_START, 3, ts, 0, 74);
    put32(x.buf + ETW_TH_PID, pid);
    put32(x.buf + ETW_TH_TID, tid);
    feed(d, &x.r, s);
}

static void sample(EtwDecoder *d, Seen *s, uint64_t ts, uint16_t cpu, uint32_t tid)
{
    Rec x;
    mk(&x, ETW_PROV_PERFINFO, ETW_OP_SAMPLED_PROFILE, ETW_SP_VER, ts, cpu, 16);
    put64(x.buf + ETW_SP_IP, 0x401000);
    put32(x.buf + ETW_SP_TID, tid);
    feed(d, &x.r, s);
}

/* A StackWalk for the event at ets of tid: n frames from fr. */
static void stack(EtwDecoder *d, Seen *s, uint64_t ts, uint64_t ets, uint32_t pid, uint32_t tid,
                  const uint64_t *fr, uint32_t n)
{
    Rec x;
    mk(&x, ETW_PROV_STACKWALK, ETW_OP_STACKWALK, ETW_SW_VER, ts, 0, 16 + 8 * n);
    put64(x.buf + ETW_SW_EVENT_TS, ets);
    put32(x.buf + ETW_SW_PID, pid);
    put32(x.buf + ETW_SW_TID, tid);
    for (uint32_t i = 0; i < n; i++) put64(x.buf + 16 + 8 * i, fr[i]);
    feed(d, &x.r, s);
}

static void cswitch(EtwDecoder *d, Seen *s, uint64_t ts, uint16_t cpu, uint32_t nt, uint32_t ot, uint8_t state)
{
    Rec x;
    mk(&x, ETW_PROV_THREAD, ETW_OP_THREAD_CSWITCH, 5, ts, cpu, 28);
    put32(x.buf + ETW_CS_NEW_TID, nt);
    put32(x.buf + ETW_CS_OLD_TID, ot);
    x.buf[ETW_CS_OLD_STATE] = state;
    feed(d, &x.r, s);
}

static void ready(EtwDecoder *d, Seen *s, uint64_t ts, uint16_t cpu, uint32_t tid, uint8_t flag)
{
    Rec x;
    mk(&x, ETW_PROV_THREAD, ETW_OP_THREAD_READY, ETW_RT_VER, ts, cpu, 8);
    put32(x.buf + ETW_RT_TID, tid);
    x.buf[ETW_RT_FLAG] = flag;
    feed(d, &x.r, s);
}

static void rd_complete(EtwDecoder *d, Seen *s, uint64_t ts)
{
    Rec x;
    mk(&x, ETW_PROV_EVENTTRACE, ETW_OP_RD_COMPLETE, 2, ts, 0, 0);
    feed(d, &x.r, s);
}

/* ASCII as UTF-16LE with its NUL at p; returns the bytes written. */
static uint32_t put_u16(uint8_t *p, const char *a)
{
    uint32_t n = (uint32_t)strlen(a);
    for (uint32_t i = 0; i <= n; i++) {
        p[2 * i] = (uint8_t)a[i];
        p[2 * i + 1] = 0;
    }
    return 2 * (n + 1);
}

/* Thread/Start, End, DCStart with a name (NULL: an empty one). */
static void thread_rec(EtwDecoder *d, Seen *s, uint8_t op, uint64_t ts, uint32_t pid, uint32_t tid, const char *name)
{
    Rec x;
    mk(&x, ETW_PROV_THREAD, op, 3, ts, 0, 74);
    put32(x.buf + ETW_TH_PID, pid);
    put32(x.buf + ETW_TH_TID, tid);
    x.r.user_len = ETW_TH_NAME + put_u16(x.buf + ETW_TH_NAME, name ? name : "");
    feed(d, &x.r, s);
}

static void setname(EtwDecoder *d, Seen *s, uint64_t ts, uint32_t pid, uint32_t tid, const char *name)
{
    Rec x;
    mk(&x, ETW_PROV_THREAD, ETW_OP_THREAD_SETNAME, ETW_SN_VER, ts, 0, 0);
    put32(x.buf + ETW_SN_PID, pid);
    put32(x.buf + ETW_SN_TID, tid);
    x.r.user_len = ETW_SN_NAME + put_u16(x.buf + ETW_SN_NAME, name);
    feed(d, &x.r, s);
}

static void proc_rec(EtwDecoder *d, Seen *s, uint8_t op, uint64_t ts, uint32_t pid, uint32_t ppid, int32_t status,
                     uint32_t flags)
{
    Rec x;
    mk(&x, ETW_PROV_PROCESS, op, 4, ts, 0, 64);
    put32(x.buf + ETW_PR_PID, pid);
    put32(x.buf + ETW_PR_PARENT, ppid);
    put32(x.buf + ETW_PR_EXIT_STATUS, (uint32_t)status);
    put32(x.buf + ETW_PR_FLAGS, flags);
    feed(d, &x.r, s);
}

static void image_rec(EtwDecoder *d, Seen *s, uint8_t op, uint64_t ts, uint32_t pid, uint64_t base, uint32_t size,
                      uint32_t tds, const char *path)
{
    Rec x;
    mk(&x, ETW_PROV_IMAGE, op, ETW_IM_VER, ts, 0, 0);
    put64(x.buf + ETW_IM_BASE, base);
    put64(x.buf + ETW_IM_SIZE, size);
    put32(x.buf + ETW_IM_PID, pid);
    put32(x.buf + ETW_IM_TIMESTAMP, tds);
    x.r.user_len = ETW_IM_NAME + put_u16(x.buf + ETW_IM_NAME, path);
    feed(d, &x.r, s);
}

static void insert_rec(EtwDecoder *d, Seen *s, const RecordHeader *h)
{
    EtwDecodeSink sink = { on_rec, s };
    etw_decode_insert(d, h, &sink);
}

/* What the backend inserts before set_target: STARTED and the target's exec. */
static void insert_start(EtwDecoder *d, Seen *s, uint64_t start_qpc, uint32_t pid, uint32_t mode, const char *exe)
{
    EventCaptureStarted st;
    memset(&st, 0, sizeof st);
    st.h.size = sizeof st;
    st.h.type = EVENT_CAPTURE_STARTED;
    st.time_ns = etw_qpc_to_ns(start_qpc, FREQ);
    st.pid = pid;
    st.rate_hz = 1000;
    st.mode = mode;
    insert_rec(d, s, &st.h);
    union {
        EventProcessExec e;
        uint8_t          b[sizeof(EventProcessExec) + 256];
    } u;
    memset(&u, 0, sizeof u);
    uint32_t n = (uint32_t)strlen(exe);
    memcpy(u.e.path, exe, n);
    u.e.h.size = (uint32_t)RECORD_PAD(sizeof u.e + n);
    u.e.h.type = EVENT_PROCESS_EXEC;
    u.e.time_ns = st.time_ns;
    u.e.pid = pid;
    u.e.path_len = n;
    insert_rec(d, s, &u.e.h);
}

static void insert_state(EtwDecoder *d, Seen *s, uint64_t ts, uint32_t state)
{
    EventCaptureState e;
    memset(&e, 0, sizeof e);
    e.h.size = sizeof e;
    e.h.type = EVENT_CAPTURE_STATE;
    e.time_ns = ns(ts);
    e.state = state;
    e.rate_hz = 1000;
    EtwDecodeSink sink = { on_rec, s };
    etw_decode_insert(d, &e.h, &sink);
}

static EtwDecoder *make(uint32_t flags)
{
    EtwDecodeConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.qpc_freq = FREQ;
    cfg.start_qpc = T0 - MS;
    cfg.pid = PID;
    cfg.mode = CAPTURE_LAUNCHED;
    cfg.flags = flags;
    cfg.hold_bytes = 64u << 10;
    cfg.offline = true;
    return etw_decode_create(&cfg);
}

/* The target's two threads and one foreign thread, then the end of the start
 * rundown (nothing is decoded before it). The two THREAD_CREATED that
 * come out are forgotten, so the basic cases count only their own records. */
static EtwDecoder *setup(Seen *s, uint32_t flags)
{
    memset(s, 0, sizeof *s);
    s->order_ok = true;
    EtwDecoder *d = make(flags);
    thread_start(d, s, T0, PID, TID_A);
    thread_start(d, s, T0, PID, TID_B);
    thread_start(d, s, T0, PID_X, TID_X);
    CHECK(s->n == 0);
    rd_complete(d, s, T0);
    CHECK(s->n == 2 && at(s, 0)->type == EVENT_THREAD_CREATED && at(s, 1)->type == EVENT_THREAD_CREATED);
    s->n = 0;
    return d;
}

static size_t count_type(const Seen *s, uint16_t type)
{
    size_t n = 0;
    for (size_t i = 0; i < s->n; i++) n += at(s, i)->type == type;
    return n;
}

/* --------------------------------------------------------------- the cases */

static void test_raw_format(void)
{
    EtwRawHeader h, g;
    memset(&h, 0, sizeof h);
    h.qpc_freq = FREQ;
    h.start_qpc = 123456789;
    h.target_pid = 42;
    h.requested_hz = 1000;
    h.interval_old = 10000;
    h.interval_set = 10000;
    h.enable_flags = ETW_FLAGS_CAPTURE;
    h.options = ETW_RAW_OPT_CSWITCH_STACKS;
    h.cpu_count = 22;
    uint8_t hb[ETW_RAW_HEADER_SIZE];
    etw_raw_header_write(hb, &h);
    CHECK(etw_raw_header_read(hb, sizeof hb, &g));
    CHECK(memcmp(&h, &g, sizeof h) == 0);
    CHECK(!etw_raw_header_read(hb, sizeof hb - 1, &g));
    hb[0] = 'X';
    CHECK(!etw_raw_header_read(hb, sizeof hb, &g));

    Rec x;
    mk(&x, ETW_PROV_STACKWALK, ETW_OP_STACKWALK, 2, 777, 513, 21);
    x.r.tid = 9;
    x.r.pid = 8;
    x.r.header_flags = ETW_HDR_FLAG_NO_CPUTIME;
    for (int i = 0; i < 21; i++) x.buf[i] = (uint8_t)(i + 1);
    uint8_t fb[256];
    size_t n = etw_raw_frame_write(fb, sizeof fb, &x.r);
    CHECK(n == etw_raw_frame_size(&x.r) && n == 96 + 24);
    CHECK(etw_raw_frame_write(fb, n - 1, &x.r) == 0);
    EtwRecord r;
    CHECK(etw_raw_frame_read(fb, n, &r) == n);
    CHECK(r.ts == 777 && r.tid == 9 && r.pid == 8 && r.provider == ETW_PROV_STACKWALK);
    CHECK(r.opcode == ETW_OP_STACKWALK && r.version == 2 && r.cpu == 513 && r.user_len == 21);
    CHECK(r.header_flags == (ETW_HDR_FLAG_NO_CPUTIME | ETW_HDR_FLAG_CLASSIC_HEADER | ETW_HDR_FLAG_64_BIT_HEADER |
                             ETW_HDR_FLAG_PROCESSOR_INDEX));
    CHECK(memcmp(r.user, x.buf, 21) == 0);
    CHECK(etw_raw_frame_read(fb, n - 8, &r) == 0); /* past the end */
    CHECK(etw_raw_frame_read(fb, 0, &r) == 0);
    /* An extended item is skipped; one claiming more than the frame is broken. */
    uint8_t eb[256];
    memset(eb, 0, sizeof eb);
    memcpy(eb, fb, 96);
    put32(eb, (uint32_t)(n + 16));
    eb[4] = 1;
    eb[96 + 2] = 5; /* DataSize 5, padded to 8 */
    memcpy(eb + 96 + 16, fb + 96, n - 96);
    CHECK(etw_raw_frame_read(eb, n + 16, &r) == n + 16 && r.user == eb + 112 && memcmp(r.user, x.buf, 21) == 0);
    eb[96 + 2] = 200;
    CHECK(etw_raw_frame_read(eb, n + 16, &r) == 0);
    /* A provider GUID nobody knows. */
    mk(&x, ETW_PROV_OTHER, 1, 1, 1, 0, 0);
    n = etw_raw_frame_write(fb, sizeof fb, &x.r);
    CHECK(n == 96 && etw_raw_frame_read(fb, n, &r) == 96 && r.provider == ETW_PROV_OTHER && r.user_len == 0);
}

static void test_step_back(void)
{
    static Seen s;
    EtwDecoder *d = setup(&s, 0);
    ready(d, &s, T0 + 10 * MS, 1, TID_A, ETW_RT_FLAG_INTERRUPT);
    ready(d, &s, T0 + 9 * MS, 1, TID_A, ETW_RT_FLAG_INTERRUPT); /* 1 ms back */
    ready(d, &s, T0 + 11 * MS, 1, TID_A, ETW_RT_FLAG_INTERRUPT);
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(s.order_ok);
    /* The step back is not silent: one EVENT_LOST (LOST_IN_HELPER,
     * count unknown) after the record it raised */
    CHECK(s.n == 4);
    CHECK(time_of(&s, 1) == ns(T0 + 10 * MS));
    CHECK(s.n == 4 && at(&s, 2)->type == EVENT_LOST);
    if (s.n == 4) {
        const EventLost *l = AS(EventLost, &s, 2);
        CHECK(l->flags == LOST_IN_HELPER && l->cpu == UINT32_MAX && l->time_ns == ns(T0 + 10 * MS));
    }
    CHECK(st.steps_back == 1 && st.max_step_back_ns == 1000000 && st.step_losses == 1);
    etw_decode_destroy(d);
}

/* A sample in kernel mode: kernel part, then the user part 50 ms later; a
 * switch decoded meanwhile waits behind it. */
static void test_two_part_stack(void)
{
    static Seen s;
    EtwDecoder *d = setup(&s, 0);
    uint64_t t = T0 + 5 * MS;
    sample(d, &s, t, 3, TID_A);
    uint64_t kf[2] = { KADDR, KADDR + 8 };
    stack(d, &s, t + 1, t, PID, TID_A, kf, 2);
    cswitch(d, &s, t + 10 * MS, 4, TID_B, 0, 0);
    CHECK(s.n == 0); /* held */
    uint64_t uf[3] = { 0x7ff600001000ull, 0x7ff600002000ull, 0x7ff600003000ull };
    stack(d, &s, t + 50 * MS, t, PID, TID_A, uf, 3);
    CHECK(s.n == 2);
    if (s.n == 2) {
        const EventSample *e = AS(EventSample, &s, 0);
        CHECK(e->h.type == EVENT_SAMPLE && e->kind == SAMPLE_ON_CPU && e->tid == TID_A && e->pid == PID);
        CHECK(e->time_ns == ns(t) && e->cpu == 3 && e->frame_count == 3 && e->flags == 0 && e->lr == 0);
        CHECK(e->frames[0] == uf[0] && e->frames[2] == uf[2]);
        CHECK(e->h.size == sizeof *e + 3 * 8);
        CHECK(at(&s, 1)->type == EVENT_CONTEXT_SWITCH);
    }
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.stacks_two_part == 1 && st.samples_on_cpu == 1 && st.lost_stacks == 0);
    CHECK(st.max_user_lag_ns == ns(50 * MS));
    /* A stack with kernel and user frames completes at once, kernel frames dropped. */
    uint64_t mixed[3] = { KADDR, 0x7ff600004000ull, 0x7ff600005000ull };
    sample(d, &s, t + 60 * MS, 3, TID_B);
    stack(d, &s, t + 60 * MS, t + 60 * MS, PID, TID_B, mixed, 3);
    CHECK(s.n == 3 && AS(EventSample, &s, 2)->frame_count == 2 && AS(EventSample, &s, 2)->frames[0] == mixed[1]);
    CHECK(s.order_ok);
    etw_decode_destroy(d);
}

/* The user part never comes: given up at 100 ms of stream time, the records
 * behind it go out, a LOST_STACK in its place; a late user part is orphaned. */
static void test_lost_stack(void)
{
    static Seen s;
    EtwDecoder *d = setup(&s, 0);
    uint64_t t = T0 + 5 * MS;
    sample(d, &s, t, 3, TID_A);
    uint64_t kf[1] = { KADDR };
    stack(d, &s, t, t, PID, TID_A, kf, 1);
    sample(d, &s, t + 1 * MS, 3, TID_A); /* no stack at all either */
    ready(d, &s, t + 2 * MS, 1, TID_B, ETW_RT_FLAG_INTERRUPT);
    ready(d, &s, t + 99 * MS, 1, TID_B, ETW_RT_FLAG_INTERRUPT);
    CHECK(s.n == 0);
    ready(d, &s, t + 100 * MS, 1, TID_B, ETW_RT_FLAG_INTERRUPT); /* the bound for the first */
    /* the first is given up; the wake-up at t+2 is still behind the second */
    CHECK(s.n == 1);
    ready(d, &s, t + 101 * MS, 1, TID_B, ETW_RT_FLAG_INTERRUPT);
    CHECK(s.n == 6);
    if (s.n == 6) {
        const EventLost *l = AS(EventLost, &s, 0);
        CHECK(l->h.type == EVENT_LOST && l->flags == (LOST_STACK | LOST_COUNT_KNOWN) && l->cpu == UINT32_MAX);
        CHECK(l->time_ns == ns(t));
        /* given up by two calls: two records of 1 */
        CHECK(l->count == 1);
        CHECK(at(&s, 1)->type == EVENT_LOST && AS(EventLost, &s, 1)->count == 1);
        CHECK(AS(EventLost, &s, 1)->time_ns == ns(t + 1 * MS));
        CHECK(at(&s, 2)->type == EVENT_WAKEUP && time_of(&s, 2) == ns(t + 2 * MS));
    }
    uint64_t uf[1] = { 0x7ff600001000ull };
    stack(d, &s, t + 102 * MS, t, PID, TID_A, uf, 1);
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.lost_stacks == 2 && st.lost_stacks_on_cpu == 2 && st.lost_stacks_stream == 2 && st.samples_on_cpu == 0);
    CHECK(st.stacks_orphaned == 1);
    CHECK(s.order_ok);
    etw_decode_destroy(d);
}

/* Given-up samples with nothing sent between them share one LOST_STACK;
 * the quiet backstop gives up what is held; Thread/End gives up its own. */
static void test_merge_quiet_exit(void)
{
    static Seen s;
    EtwDecoder *d = setup(&s, 0);
    EtwDecodeSink sink = { on_rec, &s };
    uint64_t t = T0 + 5 * MS;
    sample(d, &s, t, 3, TID_A);
    sample(d, &s, t + 1, 3, TID_B);
    sample(d, &s, t + 2, 3, TID_A);
    etw_decode_tick(d, 1000, &sink);
    etw_decode_tick(d, 1000 + ETW_DECODE_QUIET_NS - 1, &sink);
    CHECK(s.n == 0);
    etw_decode_tick(d, 1000 + ETW_DECODE_QUIET_NS, &sink);
    CHECK(s.n == 1 && at(&s, 0)->type == EVENT_LOST && AS(EventLost, &s, 0)->count == 3);
    CHECK(s.n == 1 && time_of(&s, 0) == ns(t));
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.lost_stacks == 3 && st.lost_stacks_quiet == 3);
    /* Thread/End: that thread's held sample goes, the other's stays. */
    sample(d, &s, t + 10 * MS, 3, TID_A);
    sample(d, &s, t + 11 * MS, 3, TID_B);
    Rec x;
    mk(&x, ETW_PROV_THREAD, ETW_OP_END, 3, t + 12 * MS, 0, 74);
    put32(x.buf + ETW_TH_PID, PID);
    put32(x.buf + ETW_TH_TID, TID_A);
    feed(d, &x.r, &s);
    CHECK(s.n == 2 && AS(EventLost, &s, 1)->count == 1 && time_of(&s, 1) == ns(t + 10 * MS));
    etw_decode_stats(d, &st);
    CHECK(st.lost_stacks_exit == 1);
    etw_decode_flush(d, &sink);
    etw_decode_stats(d, &st);
    CHECK(st.lost_stacks_flush == 1 && st.lost_stacks == 5);
    /* A's EVENT_THREAD_EXITED waited behind B's held sample */
    CHECK(s.n == 4 && at(&s, 2)->type == EVENT_LOST);
    CHECK(s.n == 4 && at(&s, 3)->type == EVENT_THREAD_EXITED && time_of(&s, 3) == ns(t + 12 * MS));
    CHECK(s.order_ok);
    etw_decode_destroy(d);
}

/* Wake-ups: the waker is the CPU's running thread from CSwitch. */
static void test_wakeups(void)
{
    static Seen s;
    EtwDecoder *d = setup(&s, 0);
    uint64_t t = T0 + MS;
    cswitch(d, &s, t, 2, TID_X, 0, 0);          /* foreign thread runs on CPU 2 */
    CHECK(s.n == 0);                            /* no target thread: not forwarded */
    ready(d, &s, t + 1, 2, TID_A, ETW_RT_FLAG_INTERRUPT); /* Flag 1: an interrupt */
    ready(d, &s, t + 2, 2, TID_A, 8);           /* Flag 8 alone: not in an interrupt */
    ready(d, &s, t + 3, 7, TID_A, 0);           /* CPU 7: no CSwitch yet */
    cswitch(d, &s, t + 4, 2, 0, TID_X, ETW_THREAD_STATE_WAITING); /* CPU 2 goes idle */
    ready(d, &s, t + 5, 2, TID_A, 0);           /* idle: unknown */
    ready(d, &s, t + 6, 2, TID_X, 0);           /* foreign woken: dropped */
    CHECK(s.n == 4);
    if (s.n == 4) {
        const EventWakeup *w = AS(EventWakeup, &s, 0);
        CHECK(w->h.type == EVENT_WAKEUP && w->flags == WAKEUP_IN_INTERRUPT && w->waker_tid == 0 && w->waker_pid == 0);
        CHECK(w->woken_tid == TID_A && w->woken_pid == PID && w->cpu == 2);
        w = AS(EventWakeup, &s, 1);
        CHECK(w->flags == 0 && w->waker_tid == TID_X && w->waker_pid == PID_X);
        w = AS(EventWakeup, &s, 2);
        CHECK(w->flags == 0 && w->waker_tid == 0 && w->waker_pid == 0 && w->cpu == 7);
        w = AS(EventWakeup, &s, 3);
        CHECK(w->flags == 0 && w->waker_tid == 0 && w->waker_pid == 0);
    }
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.wakeups == 4 && st.wakeups_in_interrupt == 1 && st.wakers_unknown == 2);
    etw_decode_destroy(d);
}

/* Switches and wait samples: reason, the switch before its held wait sample,
 * duration from the last switch-out, unknown for a first switch-in. */
static void test_switches_waits(void)
{
    static Seen s;
    EtwDecoder *d = setup(&s, CAPTURE_WAIT_STACKS);
    uint64_t t = T0 + MS;
    uint64_t uf[2] = { 0x7ff600001000ull, 0x7ff600002000ull };
    cswitch(d, &s, t, 1, TID_A, 0, 0);                              /* A's first switch-in */
    stack(d, &s, t + 1, t, PID, TID_A, uf, 2);
    cswitch(d, &s, t + 2 * MS, 1, TID_X, TID_A, ETW_THREAD_STATE_WAITING);
    cswitch(d, &s, t + 5 * MS, 1, TID_A, TID_X, ETW_THREAD_STATE_READY);
    stack(d, &s, t + 5 * MS + 3, t + 5 * MS, PID, TID_A, uf, 2);
    cswitch(d, &s, t + 6 * MS, 1, TID_X, TID_A, ETW_THREAD_STATE_READY);
    cswitch(d, &s, t + 7 * MS, 1, TID_X, TID_X, 2); /* foreign only: not sent */
    CHECK(s.n == 6);
    if (s.n == 6) {
        const EventContextSwitch *c = AS(EventContextSwitch, &s, 0);
        CHECK(c->h.type == EVENT_CONTEXT_SWITCH && c->in_tid == TID_A && c->out_tid == 0 && c->cpu == 1);
        CHECK(c->reason == SWITCH_UNKNOWN);
        const EventSample *e = AS(EventSample, &s, 1);
        CHECK(e->h.type == EVENT_SAMPLE && e->kind == SAMPLE_WAIT && e->flags == SAMPLE_WAIT_UNKNOWN && e->wait_ns == 0);
        CHECK(e->frame_count == 2);
        c = AS(EventContextSwitch, &s, 2);
        CHECK(c->out_tid == TID_A && c->in_tid == TID_X && c->reason == SWITCH_VOLUNTARY);
        CHECK(at(&s, 3)->type == EVENT_CONTEXT_SWITCH);
        e = AS(EventSample, &s, 4);
        CHECK(e->h.type == EVENT_SAMPLE && e->kind == SAMPLE_WAIT && e->flags == 0 && e->wait_ns == ns(3 * MS));
        CHECK(e->time_ns == ns(t + 5 * MS));
        c = AS(EventContextSwitch, &s, 5);
        CHECK(c->out_tid == TID_A && c->reason == SWITCH_PREEMPTED);
    }
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.switches == 4 && st.samples_wait == 2 && st.waits_unknown == 1);
    CHECK(s.order_ok);
    etw_decode_destroy(d);

    /* Without CAPTURE_WAIT_STACKS: switches, no wait samples. */
    d = setup(&s, 0);
    cswitch(d, &s, t, 1, TID_A, 0, 0);
    stack(d, &s, t + 1, t, PID, TID_A, uf, 2);
    CHECK(s.n == 1 && at(&s, 0)->type == EVENT_CONTEXT_SWITCH);
    etw_decode_destroy(d);
}

/* Switched in, out and in again inside the kernel: only the last switch-in
 * gets a user part, and the first takes it too. */
static void test_shared_user_part(void)
{
    static Seen s;
    EtwDecoder *d = setup(&s, CAPTURE_WAIT_STACKS);
    uint64_t t = T0 + MS;
    uint64_t kf[1] = { KADDR }, uf[2] = { 0x7ff600001000ull, 0x7ff600002000ull };
    cswitch(d, &s, t, 1, TID_A, 0, 0);
    stack(d, &s, t, t, PID, TID_A, kf, 1);
    cswitch(d, &s, t + MS, 1, 0, TID_A, ETW_THREAD_STATE_WAITING);
    cswitch(d, &s, t + 2 * MS, 1, TID_A, 0, 0);
    stack(d, &s, t + 2 * MS, t + 2 * MS, PID, TID_A, kf, 1);
    sample(d, &s, t + 3 * MS, 1, TID_B); /* another thread's held sample is not touched */
    CHECK(s.n == 1);                     /* the first switch only */
    stack(d, &s, t + 4 * MS, t + 2 * MS, PID, TID_A, uf, 2);
    CHECK(s.n == 5);
    if (s.n == 5) {
        const EventSample *e = AS(EventSample, &s, 1);
        CHECK(e->h.type == EVENT_SAMPLE && e->time_ns == ns(t) && e->frame_count == 2 && e->frames[1] == uf[1]);
        CHECK(at(&s, 2)->type == EVENT_CONTEXT_SWITCH && at(&s, 3)->type == EVENT_CONTEXT_SWITCH);
        e = AS(EventSample, &s, 4);
        CHECK(e->h.type == EVENT_SAMPLE && e->time_ns == ns(t + 2 * MS) && e->wait_ns == ns(MS));
        CHECK(e->frame_count == 2 && e->frames[0] == uf[0]);
    }
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.stacks_shared == 1 && st.stacks_two_part == 1 && st.samples_wait == 2 && st.samples_on_cpu == 0);
    CHECK(s.order_ok);
    etw_decode_destroy(d);

    /* Kernel-only switch-in, then a sample taken in user mode (one-part user
     * stack): the thread ran in user mode, the wait's user part will not
     * come. It is given up as LOST_STACK, never given the on-CPU stack. */
    d = setup(&s, CAPTURE_WAIT_STACKS);
    cswitch(d, &s, t, 1, TID_A, 0, 0);
    stack(d, &s, t, t, PID, TID_A, kf, 1);
    sample(d, &s, t + MS, 1, TID_A);
    CHECK(s.n == 1);
    stack(d, &s, t + MS, t + MS, PID, TID_A, uf, 2);
    CHECK(s.n == 3);
    if (s.n == 3) {
        const EventLost *l = AS(EventLost, &s, 1);
        CHECK(l->h.type == EVENT_LOST && l->flags == (LOST_STACK | LOST_COUNT_KNOWN) && l->count == 1);
        CHECK(l->time_ns == ns(t));
        const EventSample *e = AS(EventSample, &s, 2);
        CHECK(e->h.type == EVENT_SAMPLE && e->kind == SAMPLE_ON_CPU && e->frame_count == 2);
    }
    etw_decode_stats(d, &st);
    CHECK(st.stacks_shared == 0 && st.lost_stacks == 1 && st.lost_stacks_on_cpu == 0 && st.lost_stacks_skipped == 1 && st.samples_wait == 0);
    CHECK(s.order_ok);
    etw_decode_destroy(d);
}

/* Truncation: more than STACK_FRAMES_MAX user frames. */
static void test_truncation(void)
{
    static Seen s;
    EtwDecoder *d = setup(&s, 0);
    static uint64_t fr[300];
    for (int i = 0; i < 300; i++) fr[i] = 0x10000u + 16u * (uint64_t)i;
    sample(d, &s, T0 + MS, 0, TID_A);
    stack(d, &s, T0 + MS, T0 + MS, PID, TID_A, fr, 300);
    CHECK(s.n == 1);
    if (s.n == 1) {
        const EventSample *e = AS(EventSample, &s, 0);
        CHECK(e->frame_count == STACK_FRAMES_MAX && (e->flags & SAMPLE_TRUNCATED));
        CHECK(e->frames[0] == fr[0] && e->frames[STACK_FRAMES_MAX - 1] == fr[STACK_FRAMES_MAX - 1]);
    }
    etw_decode_destroy(d);
}

/* Inserts by time; pause drops samples, switches, wake-ups and LOST_STACK
 * between the paused and running marks; tables keep updating meanwhile. */
static void test_inserts_pause(void)
{
    static Seen s;
    EtwDecoder *d = setup(&s, 0);
    EtwDecodeSink sink = { on_rec, &s };
    uint64_t t = T0 + MS;
    ready(d, &s, t, 1, TID_A, 1);
    insert_state(d, &s, t + 10 * MS, CAPTURE_PAUSED); /* stamped ahead of the stream */
    CHECK(s.n == 1);
    ready(d, &s, t + 5 * MS, 1, TID_A, 1);    /* before the mark: sent, then the mark waits */
    CHECK(s.n == 2);
    ready(d, &s, t + 10 * MS, 1, TID_A, 1);   /* equal time: before the mark */
    CHECK(s.n == 3);
    cswitch(d, &s, t + 11 * MS, 2, TID_X, 0, 0); /* passes the mark; table updated while paused */
    CHECK(s.n == 4 && at(&s, 3)->type == EVENT_CAPTURE_STATE);
    sample(d, &s, t + 12 * MS, 0, TID_A);     /* timed in the pause: not held at all */
    ready(d, &s, t + 13 * MS, 2, TID_A, 0);
    insert_state(d, &s, t + 200 * MS, CAPTURE_RUNNING);
    ready(d, &s, t + 150 * MS, 2, TID_A, 0); /* the held sample expires: nothing sent */
    CHECK(s.n == 4);
    ready(d, &s, t + 201 * MS, 2, TID_A, 0); /* after the running mark */
    CHECK(s.n == 6);
    if (s.n == 6) {
        CHECK(at(&s, 4)->type == EVENT_CAPTURE_STATE && AS(EventCaptureState, &s, 4)->state == CAPTURE_RUNNING);
        const EventWakeup *w = AS(EventWakeup, &s, 5);
        CHECK(w->h.type == EVENT_WAKEUP && w->waker_tid == TID_X && w->waker_pid == PID_X); /* learnt while paused */
    }
    /* An insert earlier than a held sample goes before it; a later one waits for it. */
    sample(d, &s, t + 300 * MS, 0, TID_A);
    insert_state(d, &s, t + 299 * MS, CAPTURE_PAUSED);
    CHECK(s.n == 7 && at(&s, 6)->type == EVENT_CAPTURE_STATE);
    insert_state(d, &s, t + 302 * MS, CAPTURE_RUNNING);
    ready(d, &s, t + 303 * MS, 2, TID_A, 0);
    CHECK(s.n == 7); /* behind the held sample */
    uint64_t uf[1] = { 0x7ff600001000ull };
    stack(d, &s, t + 304 * MS, t + 300 * MS, PID, TID_A, uf, 1);
    /* the sample is in the paused span: dropped; then running, the wake-up */
    CHECK(s.n == 9 && at(&s, 7)->type == EVENT_CAPTURE_STATE && at(&s, 8)->type == EVENT_WAKEUP);
    /* After flush inserts go at once. */
    etw_decode_flush(d, &sink);
    EventCaptureStopped stop;
    memset(&stop, 0, sizeof stop);
    stop.h.size = sizeof stop;
    stop.h.type = EVENT_CAPTURE_STOPPED;
    stop.time_ns = ns(t + 305 * MS);
    stop.reason = STOP_REQUESTED;
    etw_decode_insert(d, &stop.h, &sink);
    CHECK(s.n == 10 && at(&s, 9)->type == EVENT_CAPTURE_STOPPED);
    CHECK(s.order_ok);
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.inserts_forced == 0 && st.inserts_dropped == 0 && st.steps_back == 0 && st.emit_steps_back == 0);
    /* the t + 12 ms sample was dropped as paused, not given up as a lost stack;
     * the t + 300 ms one was held before its pause was known and sent (then
     * dropped by output order) */
    CHECK(st.samples_paused == 1 && st.waits_paused == 0 && st.lost_stacks == 0);

    /* A malformed insert is dropped. */
    stop.h.size = 12;
    etw_decode_insert(d, &stop.h, &sink);
    etw_decode_stats(d, &st);
    CHECK(st.inserts_dropped == 1 && s.n == 10);
    etw_decode_destroy(d);
}

/* A full hold buffer gives up the oldest; bad layouts are counted. */
static void test_full_and_layout(void)
{
    static Seen s;
    EtwDecoder *d = setup(&s, 0); /* hold_bytes 64 KB: under 32 held samples */
    for (int i = 0; i < 40; i++) sample(d, &s, T0 + MS + (uint64_t)i, 0, TID_A);
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.lost_stacks_full > 0 && st.lost_stacks_full < 40 && st.lost_stacks == st.lost_stacks_full);
    CHECK(count_type(&s, EVENT_LOST) >= 1);
    Rec x;
    mk(&x, ETW_PROV_PERFINFO, ETW_OP_SAMPLED_PROFILE, 3, T0 + 2 * MS, 0, 16); /* unknown version */
    feed(d, &x.r, &s);
    mk(&x, ETW_PROV_THREAD, ETW_OP_THREAD_CSWITCH, 5, T0 + 2 * MS, 0, 20);     /* short */
    feed(d, &x.r, &s);
    etw_decode_stats(d, &st);
    CHECK(st.bad_layout == 2);
    CHECK(s.order_ok);
    etw_decode_destroy(d);
}

/* ------------------------------------------------------------- part 2 */

#define VOL     "\\Device\\HarddiskVolume4"
#define EXE_NT  VOL "\\code\\t.exe"
#define NTDLL   VOL "\\Windows\\System32\\ntdll.dll"
#define EXE_BASE 0x7ff7a00a0000ull
#define CPID    700u                /* a child of the target */
#define CTID    3000u

static EtwDeviceMap g_devs;

static const EtwDeviceMap *devices(void)
{
    memset(&g_devs, 0, sizeof g_devs);
    g_devs.n = 2;
    memcpy(g_devs.dev[0].nt, "\\Device\\HarddiskVolume1", 23);
    g_devs.dev[0].nt_len = 23;
    memcpy(g_devs.dev[0].dos, "D:", 2);
    g_devs.dev[0].dos_len = 2;
    memcpy(g_devs.dev[1].nt, VOL, sizeof VOL - 1);
    g_devs.dev[1].nt_len = sizeof VOL - 1;
    memcpy(g_devs.dev[1].dos, "C:", 2);
    g_devs.dev[1].dos_len = 2;
    return &g_devs;
}

typedef struct {
    int      calls, answer_701;
    uint32_t pid, parent;
    uint64_t ts;
} Belongs;

static int belongs_fn(void *ctx, uint32_t pid, uint32_t parent, uint64_t ts)
{
    Belongs *b = ctx;
    b->calls++;
    b->pid = pid;
    b->parent = parent;
    b->ts = ts;
    return pid == 701 ? b->answer_701 : 1;
}

static uint32_t (*g_image_tds)(void *ctx, uint32_t pid, uint64_t base); /* the next make_cfg's */

static EtwDecoder *make_cfg(Seen *s, uint32_t pid, uint32_t mode, uint32_t flags, bool offline, Belongs *b)
{
    memset(s, 0, sizeof *s);
    s->order_ok = true;
    EtwDecodeConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.qpc_freq = FREQ;
    cfg.start_qpc = T0 - MS;
    cfg.pid = pid;
    cfg.mode = mode;
    cfg.flags = flags;
    cfg.hold_bytes = 64u << 10;
    cfg.offline = offline;
    cfg.devices = devices();
    cfg.belongs = b ? belongs_fn : NULL;
    cfg.belongs_ctx = b;
    cfg.image_tds = g_image_tds;
    g_image_tds = NULL;
    EtwDecoder *d = etw_decode_create(&cfg);
    memset(&g_devs, 0, sizeof g_devs); /* the decoder keeps its own copy */
    return d;
}

static bool path_is(const Seen *s, size_t i, const char *want)
{
    const RecordHeader *h = at(s, i);
    uint32_t n;
    const char *p;
    if (h->type == EVENT_MODULE_LOADED || h->type == EVENT_MODULE_UNLOADED) {
        n = AS(EventModule, s, i)->path_len;
        p = AS(EventModule, s, i)->path;
    } else if (h->type == EVENT_PROCESS_EXEC) {
        n = AS(EventProcessExec, s, i)->path_len;
        p = AS(EventProcessExec, s, i)->path;
    } else if (h->type == EVENT_THREAD_NAMED) {
        n = AS(EventThreadNamed, s, i)->name_len;
        p = AS(EventThreadNamed, s, i)->name;
    } else {
        return false;
    }
    return n == strlen(want) && memcmp(p, want, n) == 0;
}

/* Launch order: the target's own Process/Start, Thread/Start and the exe and
 * ntdll loads come before CreateProcess returned; nothing is decoded until
 * the pid is set and the rundown is over, then STARTED and exec first. */
static void test_launch_order(void)
{
    static Seen s;
    EtwDecodeSink sink = { on_rec, &s };
    EtwDecoder *d = make_cfg(&s, 0, CAPTURE_LAUNCHED, 0, true, NULL);
    proc_rec(d, &s, ETW_OP_DC_START, T0, PID_X, 4, 259, 0);
    thread_rec(d, &s, ETW_OP_DC_START, T0, PID_X, TID_X, "other");
    rd_complete(d, &s, T0 + 1);
    proc_rec(d, &s, ETW_OP_START, T0 + 2 * MS, PID, 77, 259, 0);
    thread_rec(d, &s, ETW_OP_START, T0 + 3 * MS, PID, TID_A, "main");
    image_rec(d, &s, ETW_OP_IMAGE_LOAD, T0 + 4 * MS, PID, EXE_BASE, 0xa000, 0x6b28b36d, EXE_NT);
    image_rec(d, &s, ETW_OP_IMAGE_LOAD, T0 + 5 * MS, PID, 0x7fffd59e0000ull, 0x268000, 0x5fd39a05, NTDLL);
    sample(d, &s, T0 + 6 * MS, 1, TID_A);
    uint64_t uf[1] = { 0x7ff7a00a1000ull };
    stack(d, &s, T0 + 6 * MS, T0 + 6 * MS, PID, TID_A, uf, 1);
    rd_complete(d, &s, T0 + 7 * MS); /* the stop rundown's: ignored */
    CHECK(s.n == 0);
    insert_start(d, &s, T0 - MS, PID, CAPTURE_LAUNCHED, "C:\\code\\t.exe");
    CHECK(s.n == 0);
    etw_decode_set_target(d, PID, &sink);
    CHECK(s.n == 7);
    if (s.n == 7) {
        CHECK(at(&s, 0)->type == EVENT_CAPTURE_STARTED && at(&s, 1)->type == EVENT_PROCESS_EXEC);
        /* the exe and ntdll at the Process/Start time, ahead of the thread */
        const EventModule *m = AS(EventModule, &s, 2);
        CHECK(m->h.type == EVENT_MODULE_LOADED && m->pid == PID && m->base == EXE_BASE && m->size == 0xa000);
        CHECK(m->time_ns == ns(T0 + 2 * MS) && m->flags == 0 && path_is(&s, 2, "C:\\code\\t.exe"));
        static const uint8_t id[8] = { 0x6d, 0xb3, 0x28, 0x6b, 0x00, 0xa0, 0x00, 0x00 };
        CHECK(m->id_kind == MODULE_ID_PE && m->id_len == 8 && memcmp(m->id, id, 8) == 0 && m->id[8] == 0);
        CHECK(path_is(&s, 3, "C:\\Windows\\System32\\ntdll.dll") && time_of(&s, 3) == ns(T0 + 2 * MS));
        const EventThreadCreated *c = AS(EventThreadCreated, &s, 4);
        CHECK(c->h.type == EVENT_THREAD_CREATED && c->tid == TID_A && c->pid == PID && c->time_ns == ns(T0 + 3 * MS));
        CHECK(at(&s, 5)->type == EVENT_THREAD_NAMED && path_is(&s, 5, "main"));
        CHECK(at(&s, 6)->type == EVENT_SAMPLE);
    }
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.pending_forced == 0 && st.pending_kept == 8 && st.processes_created == 0);
    CHECK(st.threads_created == 1 && st.threads_named == 1 && st.modules_loaded == 2 && s.order_ok);
    etw_decode_destroy(d);
}

/* Pid reuse in a launch: a process held the target's pid after StartTrace and
 * ended before CreateProcess gave the pid to the target. Its records are not
 * the target's: only what follows the target's Process/Start is. */
static void test_launch_pid_reuse(void)
{
    static Seen s;
    EtwDecodeSink sink = { on_rec, &s };
    EtwDecoder *d = make_cfg(&s, 0, CAPTURE_LAUNCHED, 0, true, NULL);
    proc_rec(d, &s, ETW_OP_DC_START, T0, PID, 4, 259, 0);         /* the old holder */
    thread_rec(d, &s, ETW_OP_DC_START, T0, PID, TID_X, "old");
    rd_complete(d, &s, T0 + 1);
    thread_rec(d, &s, ETW_OP_END, T0 + MS, PID, TID_X, NULL);
    proc_rec(d, &s, ETW_OP_END, T0 + 2 * MS, PID, 4, 1, 0);
    proc_rec(d, &s, ETW_OP_START, T0 + 3 * MS, PID, 77, 259, 0);  /* the target */
    thread_rec(d, &s, ETW_OP_START, T0 + 4 * MS, PID, TID_A, NULL);
    image_rec(d, &s, ETW_OP_IMAGE_LOAD, T0 + 5 * MS, PID, EXE_BASE, 0xa000, 1, EXE_NT);
    image_rec(d, &s, ETW_OP_IMAGE_LOAD, T0 + 6 * MS, PID, 0x7fffd59e0000ull, 0x268000, 1, NTDLL);
    insert_start(d, &s, T0 - MS, PID, CAPTURE_LAUNCHED, "C:\\code\\t.exe");
    etw_decode_set_target(d, PID, &sink);
    CHECK(s.n == 5);
    if (s.n == 5) {
        CHECK(at(&s, 2)->type == EVENT_MODULE_LOADED && time_of(&s, 2) == ns(T0 + 3 * MS));
        CHECK(at(&s, 3)->type == EVENT_MODULE_LOADED);
        const EventThreadCreated *c = AS(EventThreadCreated, &s, 4);
        CHECK(c->h.type == EVENT_THREAD_CREATED && c->tid == TID_A);
    }
    CHECK(etw_decode_ended(d) == 0 && count_type(&s, EVENT_PROCESS_EXITED) == 0);
    proc_rec(d, &s, ETW_OP_END, T0 + 7 * MS, PID, 77, 0, 0);
    CHECK(etw_decode_ended(d) == STOP_TARGET_EXITED && s.n == 6 && AS(EventProcessExited, &s, 5)->status == 0);
    etw_decode_destroy(d);

    /* The pending start was forced before set_target and the target's
     * Process/Start was decoded untraced: set_target traces it at once. */
    d = make_cfg(&s, 0, CAPTURE_LAUNCHED, 0, true, NULL);
    rd_complete(d, &s, T0);
    proc_rec(d, &s, ETW_OP_START, T0 + MS, PID, 77, 259, 0);
    ready(d, &s, T0 + 5001 * MS, 1, TID_A, 1); /* the 5 s bound */
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.pending_forced == 1 && s.n == 0);
    etw_decode_set_target(d, PID, &sink);
    thread_rec(d, &s, ETW_OP_START, T0 + 5002 * MS, PID, TID_A, NULL);
    ready(d, &s, T0 + 5003 * MS, 1, TID_A, 1);
    CHECK(s.n == 2 && at(&s, 0)->type == EVENT_THREAD_CREATED && at(&s, 1)->type == EVENT_WAKEUP);
    etw_decode_destroy(d);
}

/* A pending start resolved by set_target after a quiet spell: the next tick
 * does not give up the target's wait for its exe and ntdll at once. */
static void test_quiet_resolve(void)
{
    static Seen s;
    EtwDecodeSink sink = { on_rec, &s };
    EtwDecoder *d = make_cfg(&s, 0, CAPTURE_LAUNCHED, 0, true, NULL);
    rd_complete(d, &s, T0);
    proc_rec(d, &s, ETW_OP_START, T0 + MS, PID, 77, 259, 0);
    etw_decode_tick(d, 1000, &sink);
    etw_decode_tick(d, 1000 + 2 * ETW_DECODE_QUIET_NS, &sink); /* quiet while pending: nothing */
    etw_decode_set_target(d, PID, &sink);
    etw_decode_tick(d, 1000 + 3 * ETW_DECODE_QUIET_NS, &sink);
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.proc_loads_short == 0);
    etw_decode_tick(d, 1000 + 4 * ETW_DECODE_QUIET_NS, &sink); /* now a real quiet spell */
    etw_decode_stats(d, &st);
    CHECK(st.proc_loads_short == 1 && st.proc_loads_short_quiet == 1 && s.n == 0);
    etw_decode_destroy(d);
}

/* Attach with the pending start forced: a DCStart decoded late does not load
 * again an image a live Load already sent. */
static void test_late_image_dcstart(void)
{
    static Seen s;
    EtwDecoder *d = make_cfg(&s, PID, CAPTURE_ATTACHED, 0, true, NULL);
    insert_start(d, &s, T0 - MS, PID, CAPTURE_ATTACHED, "C:\\code\\t.exe");
    image_rec(d, &s, ETW_OP_IMAGE_LOAD, T0, PID, 0x10000, 0x1000, 1, VOL "\\a.dll");
    ready(d, &s, T0 + 5000 * MS, 1, TID_A, 1); /* the 5 s bound, no RDComplete */
    CHECK(s.n == 3 && at(&s, 2)->type == EVENT_MODULE_LOADED);
    image_rec(d, &s, ETW_OP_DC_START, T0 + 5001 * MS, PID, 0x10000, 0x1000, 1, VOL "\\a.dll");
    image_rec(d, &s, ETW_OP_DC_START, T0 + 5002 * MS, PID, 0x20000, 0x1000, 1, VOL "\\b.dll");
    CHECK(s.n == 4 && path_is(&s, 3, "C:\\b.dll") && AS(EventModule, &s, 3)->flags == MODULE_AT_START);
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.dcstart_dup == 1 && st.pending_forced == 1 && s.order_ok);
    etw_decode_destroy(d);
}

/* Attach: the rundown seeds the target's threads, a name and its images at
 * the start time; a thread born during the rundown keeps its live Start. */
static void test_attach_seed(void)
{
    static Seen s;
    EtwDecodeSink sink = { on_rec, &s };
    EtwDecoder *d = make_cfg(&s, PID, CAPTURE_ATTACHED, 0, true, NULL);
    insert_start(d, &s, T0 - MS, PID, CAPTURE_ATTACHED, "C:\\code\\t.exe");
    proc_rec(d, &s, ETW_OP_DC_START, T0, PID, 77, 259, 0);
    thread_rec(d, &s, ETW_OP_DC_START, T0 + 1, PID, TID_A, "worker");
    thread_rec(d, &s, ETW_OP_START, T0 + 2, PID, 1008, NULL);     /* born during the rundown */
    thread_rec(d, &s, ETW_OP_DC_START, T0 + 3, PID, 1008, NULL);  /* left out */
    thread_rec(d, &s, ETW_OP_DC_START, T0 + 4, PID, TID_B, NULL);
    image_rec(d, &s, ETW_OP_DC_START, T0 + 5, PID, EXE_BASE, 0xa000, 0x6b28b36d, EXE_NT);
    image_rec(d, &s, ETW_OP_DC_START, T0 + 6, PID_X, EXE_BASE, 0xa000, 1, VOL "\\x.exe");
    thread_rec(d, &s, ETW_OP_DC_START, T0 + 7, PID_X, TID_X, NULL);
    cswitch(d, &s, T0 + 8, 2, TID_X, 0, 0);  /* foreign: not sent, but CPU 2 runs TID_X */
    ready(d, &s, T0 + 9, 2, TID_A, 0); /* the waker's pid is known from the rundown */
    CHECK(s.n == 0);
    rd_complete(d, &s, T0 + 10);
    CHECK(s.n == 8);
    if (s.n == 8) {
        uint64_t t0 = ns(T0 - MS);
        CHECK(at(&s, 0)->type == EVENT_CAPTURE_STARTED && at(&s, 1)->type == EVENT_PROCESS_EXEC);
        const EventThreadCreated *c = AS(EventThreadCreated, &s, 2);
        CHECK(c->h.type == EVENT_THREAD_CREATED && c->tid == TID_A && c->time_ns == t0);
        CHECK(at(&s, 3)->type == EVENT_THREAD_NAMED && path_is(&s, 3, "worker") && time_of(&s, 3) == t0);
        c = AS(EventThreadCreated, &s, 4);
        CHECK(c->h.type == EVENT_THREAD_CREATED && c->tid == TID_B && c->time_ns == t0);
        const EventModule *m = AS(EventModule, &s, 5);
        CHECK(m->h.type == EVENT_MODULE_LOADED && m->flags == MODULE_AT_START && m->time_ns == t0);
        CHECK(path_is(&s, 5, "C:\\code\\t.exe") && m->id_kind == MODULE_ID_PE);
        c = AS(EventThreadCreated, &s, 6);
        CHECK(c->h.type == EVENT_THREAD_CREATED && c->tid == 1008 && c->time_ns == ns(T0 + 2));
        const EventWakeup *w = AS(EventWakeup, &s, 7);
        CHECK(w->h.type == EVENT_WAKEUP && w->waker_tid == TID_X && w->waker_pid == PID_X);
    }
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.dcstart_dup == 1 && st.pending_forced == 0 && s.order_ok);
    /* DCEnd at stop is ignored */
    thread_rec(d, &s, ETW_OP_DC_END, T0 + 20, PID, TID_A, "worker");
    etw_decode_flush(d, &sink);
    CHECK(s.n == 8);
    etw_decode_destroy(d);
}

/* Attach, a target thread that ended and an image unloaded during the
 * rundown, before the target's DCStart block: no DCStart, only the live End
 * and UnLoad. They are seeded from those (created / MODULE_AT_START at the
 * start time), so the thread's wake-up is sent and its exit follows a
 * creation. A thread with a live Start first is not seeded. */
static uint32_t tds_of(void *ctx, uint32_t pid, uint64_t base)
{
    (void)ctx;
    return pid == PID && base == EXE_BASE ? 0x6b28b36du : 0;
}

/* User-mode Image/DCStart records carry TimeDateStamp 0. The attach
 * seed asks image_tds for it; an image whose TimeDateStamp stays 0 has no id,
 * never a (0, size) one. A live load with 0 has none either. */
static void test_attach_seed_tds(void)
{
    static Seen s;
    g_image_tds = tds_of;
    EtwDecoder *d = make_cfg(&s, PID, CAPTURE_ATTACHED, 0, true, NULL);
    insert_start(d, &s, T0 - MS, PID, CAPTURE_ATTACHED, "C:\\code\\t.exe");
    proc_rec(d, &s, ETW_OP_DC_START, T0, PID, 77, 259, 0);
    image_rec(d, &s, ETW_OP_DC_START, T0 + 1, PID, EXE_BASE, 0xa000, 0, EXE_NT);
    image_rec(d, &s, ETW_OP_DC_START, T0 + 2, PID, 0x20000, 0x1000, 0, VOL "\\b.dll");
    rd_complete(d, &s, T0 + 3);
    image_rec(d, &s, ETW_OP_IMAGE_LOAD, T0 + 4, PID, 0x30000, 0x1000, 0, VOL "\\c.dll");
    CHECK(s.n == 5);
    if (s.n == 5) {
        const EventModule *m = AS(EventModule, &s, 2);
        static const uint8_t want[8] = { 0x6d, 0xb3, 0x28, 0x6b, 0x00, 0xa0, 0x00, 0x00 };
        CHECK(m->flags == MODULE_AT_START && m->id_kind == MODULE_ID_PE && m->id_len == 8 &&
              !memcmp(m->id, want, 8));
        m = AS(EventModule, &s, 3);
        CHECK(m->flags == MODULE_AT_START && m->id_kind == MODULE_ID_NONE && m->id_len == 0);
        m = AS(EventModule, &s, 4);
        CHECK(m->flags == 0 && m->id_kind == MODULE_ID_NONE);
    }
    etw_decode_destroy(d);
}

static void test_attach_seed_ended(void)
{
    static Seen s;
    EtwDecodeSink sink = { on_rec, &s };
    EtwDecoder *d = make_cfg(&s, PID, CAPTURE_ATTACHED, 0, true, NULL);
    insert_start(d, &s, T0 - MS, PID, CAPTURE_ATTACHED, "C:\\code\\t.exe");
    ready(d, &s, T0 + 1, 3, 3001, 1);                        /* 3001 is woken, then ends */
    thread_rec(d, &s, ETW_OP_END, T0 + 2, PID, 3001, NULL);
    image_rec(d, &s, ETW_OP_IMAGE_UNLOAD, T0 + 3, PID, 0x7ff900000000ull, 0x3000, 7, VOL "\\code\\gone.dll");
    thread_rec(d, &s, ETW_OP_START, T0 + 4, PID, 3002, NULL); /* born and ended live: not seeded */
    thread_rec(d, &s, ETW_OP_END, T0 + 5, PID, 3002, NULL);
    thread_rec(d, &s, ETW_OP_END, T0 + 6, PID_X, 3003, NULL); /* another process: nothing */
    proc_rec(d, &s, ETW_OP_DC_START, T0 + 7, PID, 77, 259, 0);
    thread_rec(d, &s, ETW_OP_DC_START, T0 + 8, PID, TID_A, NULL);
    rd_complete(d, &s, T0 + 10);
    etw_decode_flush(d, &sink);
    uint64_t t0 = ns(T0 - MS);
    unsigned created_3001 = 0, exited_3001 = 0, created_3002 = 0, wake = 0, mod_load = 0, mod_unload = 0, other = 0;
    size_t first_exit = 0, first_create = 0;
    for (size_t i = 0; i < s.n; i++) {
        const RecordHeader *h = at(&s, i);
        if (h->type == EVENT_THREAD_CREATED || h->type == EVENT_THREAD_EXITED) {
            const EventThreadCreated *c = (const EventThreadCreated *)(const void *)h;
            if (c->pid != PID) other++;
            if (c->tid == 3001 && h->type == EVENT_THREAD_CREATED) {
                created_3001++;
                first_create = i;
                CHECK(c->time_ns == t0);
            }
            if (c->tid == 3001 && h->type == EVENT_THREAD_EXITED) {
                exited_3001++;
                first_exit = i;
            }
            if (c->tid == 3002 && h->type == EVENT_THREAD_CREATED) created_3002++;
        } else if (h->type == EVENT_WAKEUP) {
            if (((const EventWakeup *)(const void *)h)->woken_tid == 3001) wake++;
        } else if (h->type == EVENT_MODULE_LOADED) {
            const EventModule *m = (const EventModule *)(const void *)h;
            if (m->base == 0x7ff900000000ull) {
                mod_load++;
                CHECK(m->flags == MODULE_AT_START && m->time_ns == t0);
            }
        } else if (h->type == EVENT_MODULE_UNLOADED) {
            if (((const EventModule *)(const void *)h)->base == 0x7ff900000000ull) mod_unload++;
        }
    }
    CHECK(created_3001 == 1 && exited_3001 == 1 && first_create < first_exit);
    CHECK(wake == 1 && created_3002 == 1 && mod_load == 1 && mod_unload == 1 && other == 0);
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.seeded_from_end == 2 && s.order_ok);
    etw_decode_destroy(d);
}

/* The pending start's bounds: 5 s of stream time, the keep buffer, flush. */
static void test_pending_bounds(void)
{
    static Seen s;
    EtwDecodeSink sink = { on_rec, &s };
    EtwDecoder *d = make_cfg(&s, PID, CAPTURE_LAUNCHED, 0, true, NULL); /* no RDComplete ever */
    thread_start(d, &s, T0, PID, TID_A);
    ready(d, &s, T0 + 4999 * MS, 1, TID_A, 1);
    CHECK(s.n == 0);
    ready(d, &s, T0 + 5000 * MS, 1, TID_A, 1);
    CHECK(s.n == 3 && at(&s, 0)->type == EVENT_THREAD_CREATED && at(&s, 2)->type == EVENT_WAKEUP);
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.pending_forced == 1 && st.pending_kept == 3);
    rd_complete(d, &s, T0 + 5001 * MS); /* too late: nothing changes */
    ready(d, &s, T0 + 5002 * MS, 1, TID_A, 1);
    CHECK(s.n == 4);
    etw_decode_destroy(d);

    d = make_cfg(&s, 0, CAPTURE_LAUNCHED, 0, true, NULL); /* the pid never comes */
    rd_complete(d, &s, T0);
    thread_start(d, &s, T0 + 1, PID, TID_A);
    etw_decode_flush(d, &sink);
    etw_decode_stats(d, &st);
    CHECK(s.n == 0 && st.pending_forced == 1 && st.pending_kept == 1);
    etw_decode_destroy(d);

    EtwDecodeConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.qpc_freq = FREQ;
    cfg.pid = PID;
    cfg.mode = CAPTURE_LAUNCHED;
    cfg.offline = true;
    cfg.pending_bytes = 400; /* a few records */
    d = etw_decode_create(&cfg);
    memset(&s, 0, sizeof s);
    s.order_ok = true;
    for (int i = 0; i < 4; i++) ready(d, &s, T0 + (uint64_t)i, 1, TID_A, 1);
    thread_start(d, &s, T0 + 10, PID, TID_A);
    for (int i = 0; i < 4; i++) ready(d, &s, T0 + 20 + (uint64_t)i, 1, TID_A, 1);
    etw_decode_stats(d, &st);
    CHECK(st.pending_forced == 1 && st.pending_kept < 9);
    CHECK(s.n == 5 && at(&s, 0)->type == EVENT_THREAD_CREATED && s.order_ok);
    etw_decode_destroy(d);
}

/* A followed child: created, exec with the first image's path (held until
 * it, records behind it wait), threads, a name, an unload, its stacks, exits;
 * the end of the capture waits for every followed child. */
static void test_child(void)
{
    static Seen s;
    EtwDecodeSink sink = { on_rec, &s };
    EtwDecoder *d = make_cfg(&s, PID, CAPTURE_LAUNCHED, CAPTURE_FOLLOW_CHILDREN, true, NULL);
    thread_start(d, &s, T0, PID, TID_A);
    rd_complete(d, &s, T0);
    s.n = 0;
    uint64_t t = T0 + 10 * MS;
    proc_rec(d, &s, ETW_OP_START, t, CPID, PID, 259, 0);
    ready(d, &s, t + 1, 1, TID_A, 1);
    thread_rec(d, &s, ETW_OP_START, t + 2, CPID, CTID, NULL);
    CHECK(s.n == 1 && at(&s, 0)->type == EVENT_PROCESS_CREATED); /* the exec holds what follows */
    image_rec(d, &s, ETW_OP_IMAGE_LOAD, t + 3, CPID, 0x7ff600000000ull, 0x5000, 0x1234, VOL "\\bin\\child.exe");
    image_rec(d, &s, ETW_OP_IMAGE_LOAD, t + 4, CPID, 0x7fffd59e0000ull, 0x268000, 0x5fd39a05, NTDLL);
    CHECK(s.n == 6);
    if (s.n == 6) {
        const EventProcessCreated *c = AS(EventProcessCreated, &s, 0);
        CHECK(c->pid == CPID && c->parent_pid == PID && c->time_ns == ns(t));
        const EventProcessExec *x = AS(EventProcessExec, &s, 1);
        CHECK(x->h.type == EVENT_PROCESS_EXEC && x->pid == CPID && x->time_ns == ns(t));
        CHECK(path_is(&s, 1, "C:\\bin\\child.exe"));
        /* the exe and ntdll at the child's start time, before what waited behind them */
        CHECK(path_is(&s, 2, "C:\\bin\\child.exe") && path_is(&s, 3, "C:\\Windows\\System32\\ntdll.dll"));
        CHECK(time_of(&s, 2) == ns(t) && time_of(&s, 3) == ns(t) && AS(EventModule, &s, 2)->pid == CPID);
        CHECK(at(&s, 4)->type == EVENT_WAKEUP && at(&s, 5)->type == EVENT_THREAD_CREATED);
    }
    sample(d, &s, t + 5, 2, CTID);
    uint64_t uf[1] = { 0x7ff600001000ull };
    stack(d, &s, t + 5, t + 5, CPID, CTID, uf, 1);
    setname(d, &s, t + 6, CPID, CTID, "pool");
    image_rec(d, &s, ETW_OP_IMAGE_UNLOAD, t + 7, CPID, 0x7fffd59e0000ull, 0x268000, 0x5fd39a05, NTDLL);
    thread_rec(d, &s, ETW_OP_END, t + 8, CPID, CTID, NULL);
    proc_rec(d, &s, ETW_OP_END, t + 9, CPID, PID, 3, 0);
    CHECK(s.n == 11);
    if (s.n == 11) {
        const EventSample *e = AS(EventSample, &s, 6);
        CHECK(e->h.type == EVENT_SAMPLE && e->pid == CPID && e->tid == CTID && e->frame_count == 1);
        CHECK(at(&s, 7)->type == EVENT_THREAD_NAMED && path_is(&s, 7, "pool"));
        const EventModule *m = AS(EventModule, &s, 8);
        CHECK(m->h.type == EVENT_MODULE_UNLOADED && m->base == 0x7fffd59e0000ull && m->id_kind == MODULE_ID_PE);
        CHECK(at(&s, 9)->type == EVENT_THREAD_EXITED);
        const EventProcessExited *x = AS(EventProcessExited, &s, 10);
        CHECK(x->h.type == EVENT_PROCESS_EXITED && x->pid == CPID && x->status == 3 && x->flags == EXIT_STATUS_KNOWN);
    }
    CHECK(etw_decode_ended(d) == 0);
    /* A second child that never loads an image: its exec goes empty after 100 ms. */
    uint64_t u = t + 20 * MS;
    proc_rec(d, &s, ETW_OP_START, u, CPID + 1, PID, 259, 0);
    ready(d, &s, u + 99 * MS, 1, TID_A, 1);
    CHECK(s.n == 12);
    ready(d, &s, u + 100 * MS, 1, TID_A, 1);
    CHECK(s.n == 15 && at(&s, 12)->type == EVENT_PROCESS_EXEC && AS(EventProcessExec, &s, 12)->path_len == 0);
    /* Its own child (a grandchild of the target) is followed too. */
    proc_rec(d, &s, ETW_OP_START, u + 101 * MS, CPID + 2, CPID + 1, 259, 0);
    image_rec(d, &s, ETW_OP_IMAGE_LOAD, u + 102 * MS, CPID + 2, 0x7ff600000000ull, 0x5000, 0, VOL "\\g.exe");
    CHECK(s.n == 16); /* waits for ntdll */
    image_rec(d, &s, ETW_OP_IMAGE_LOAD, u + 102 * MS + 1, CPID + 2, 0x7fffd59e0000ull, 0x268000, 1, NTDLL);
    image_rec(d, &s, ETW_OP_IMAGE_LOAD, u + 102 * MS + 2, CPID + 2, 0x7fffd5300000ull, 0xcb000, 1, VOL "\\k.dll");
    CHECK(s.n == 20 && path_is(&s, 16, "C:\\g.exe") && path_is(&s, 17, "C:\\g.exe"));
    CHECK(s.n == 20 && AS(EventModule, &s, 17)->id_kind == MODULE_ID_NONE /* TimeDateStamp 0: no id */ && time_of(&s, 18) == ns(u + 101 * MS));
    CHECK(s.n == 20 && path_is(&s, 19, "C:\\k.dll") && time_of(&s, 19) == ns(u + 102 * MS + 2));
    /* A child that ends before any load: its exec goes empty at its end. */
    proc_rec(d, &s, ETW_OP_START, u + 102 * MS + 3, CPID + 3, PID, 259, 0);
    proc_rec(d, &s, ETW_OP_END, u + 102 * MS + 4, CPID + 3, PID, 9, 0);
    CHECK(s.n == 23 && at(&s, 21)->type == EVENT_PROCESS_EXEC && AS(EventProcessExec, &s, 21)->path_len == 0);
    CHECK(s.n == 23 && at(&s, 22)->type == EVENT_PROCESS_EXITED);
    /* The target exits; the capture ends when its followed children have. */
    thread_rec(d, &s, ETW_OP_END, u + 103 * MS, PID, TID_A, NULL);
    proc_rec(d, &s, ETW_OP_END, u + 104 * MS, PID, 77, 0, 0);
    CHECK(etw_decode_ended(d) == 0);
    proc_rec(d, &s, ETW_OP_END, u + 105 * MS, CPID + 1, PID, 0, 0);
    CHECK(etw_decode_ended(d) == 0);
    proc_rec(d, &s, ETW_OP_END, u + 106 * MS, CPID + 2, CPID + 1, 0, 0);
    CHECK(etw_decode_ended(d) == STOP_TARGET_EXITED);
    etw_decode_flush(d, &sink);
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.processes_created == 4 && st.process_exits == 5 && st.execs_no_path == 2);
    CHECK(st.proc_loads_short == 2 && st.proc_loads_short_stream == 1 && st.proc_loads_short_exit == 1);
    CHECK(st.modules_unloaded == 1 && st.threads_named == 1 && s.order_ok);
    etw_decode_destroy(d);
}

/* Children that are not followed: not the user's (belongs fails), WoW64, a
 * child of an excluded one, any child without CAPTURE_FOLLOW_CHILDREN. */
static void test_child_excluded(void)
{
    static Seen s;
    Belongs b;
    memset(&b, 0, sizeof b);
    EtwDecoder *d = make_cfg(&s, PID, CAPTURE_LAUNCHED, CAPTURE_FOLLOW_CHILDREN, false, &b);
    thread_start(d, &s, T0, PID, TID_A);
    rd_complete(d, &s, T0);
    s.n = 0;
    uint64_t t = T0 + 10 * MS;
    proc_rec(d, &s, ETW_OP_START, t, 701, PID, 259, 0);
    CHECK(b.calls == 1 && b.pid == 701 && b.parent == PID && b.ts == t);
    thread_rec(d, &s, ETW_OP_START, t + 1, 701, 3100, NULL);
    sample(d, &s, t + 2, 1, 3100);
    proc_rec(d, &s, ETW_OP_START, t + 3, 703, 701, 259, 0);        /* its child */
    proc_rec(d, &s, ETW_OP_START, t + 4, 704, PID, 259, ETW_PR_FLAG_WOW64 | 1);
    CHECK(b.calls == 1);
    proc_rec(d, &s, ETW_OP_END, t + 5, 701, PID, 0, 0);
    CHECK(s.n == 2);
    if (s.n == 2) {
        const EventMessage *m = AS(EventMessage, &s, 0);
        CHECK(m->h.type == EVENT_MESSAGE && m->code == MESSAGE_SETID_EXCLUDED && m->pid == 701 && m->text_len > 0);
        CHECK(m->severity == SEVERITY_WARNING && m->time_ns == ns(t));
        m = AS(EventMessage, &s, 1);
        CHECK(m->h.type == EVENT_MESSAGE && m->code == MESSAGE_GENERIC && m->pid == 704);
    }
    b.answer_701 = -1; /* gone before the check: not followed, but not set-id */
    proc_rec(d, &s, ETW_OP_START, t + 6, 701, PID, 259, 0);
    proc_rec(d, &s, ETW_OP_START, t + 7, 702, PID, 259, 0);
    CHECK(b.calls == 3 && s.n == 4 && at(&s, 2)->type == EVENT_MESSAGE && at(&s, 3)->type == EVENT_PROCESS_CREATED);
    if (s.n == 4) {
        const EventMessage *m = AS(EventMessage, &s, 2);
        CHECK(m->code == MESSAGE_GENERIC && m->severity == SEVERITY_INFO && m->pid == 701);
    }
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.children_excluded == 1 && st.children_gone == 1 && st.wow64_skipped == 1 && st.processes_created == 1);
    etw_decode_destroy(d);

    /* Not offline and no callback: fails closed. */
    d = make_cfg(&s, PID, CAPTURE_LAUNCHED, CAPTURE_FOLLOW_CHILDREN, false, NULL);
    rd_complete(d, &s, T0);
    proc_rec(d, &s, ETW_OP_START, t, 702, PID, 259, 0);
    CHECK(s.n == 1 && AS(EventMessage, &s, 0)->code == MESSAGE_SETID_EXCLUDED);
    etw_decode_destroy(d);

    /* Without CAPTURE_FOLLOW_CHILDREN nothing of a child is sent or asked. */
    memset(&b, 0, sizeof b);
    d = make_cfg(&s, PID, CAPTURE_LAUNCHED, 0, false, &b);
    rd_complete(d, &s, T0);
    proc_rec(d, &s, ETW_OP_START, t, 702, PID, 259, 0);
    thread_rec(d, &s, ETW_OP_START, t + 1, 702, 3100, "x");
    proc_rec(d, &s, ETW_OP_END, t + 2, 702, PID, 0, 0);
    CHECK(s.n == 0 && b.calls == 0);
    etw_decode_destroy(d);
}

/* Losses: the session counters become one EVENT_LOST per increase, placed by
 * time; RT_LostEvent records are only counted. */
static void test_losses(void)
{
    static Seen s;
    EtwDecodeSink sink = { on_rec, &s };
    EtwDecoder *d = setup(&s, 0);
    EtwCounters c;
    memset(&c, 0, sizeof c);
    etw_decode_counters(d, T0 + 5 * MS, &c, &sink); /* nothing lost */
    c.events_lost = 7;
    etw_decode_counters(d, T0 + 5 * MS, &c, &sink);
    CHECK(s.n == 0); /* held until stream time reaches it */
    ready(d, &s, T0 + 4 * MS, 1, TID_A, 1);
    ready(d, &s, T0 + 6 * MS, 1, TID_A, 1);
    CHECK(s.n == 3);
    if (s.n == 3) {
        const EventLost *l = AS(EventLost, &s, 1);
        CHECK(l->h.type == EVENT_LOST && l->flags == (LOST_IN_KERNEL | LOST_COUNT_KNOWN) && l->count == 7);
        CHECK(l->cpu == UINT32_MAX && l->time_ns == ns(T0 + 5 * MS));
    }
    c.rt_buffers_lost = 2; /* a lost buffer: the count is not known */
    etw_decode_counters(d, T0 + 7 * MS, &c, &sink);
    etw_decode_counters(d, T0 + 8 * MS, &c, &sink); /* no increase */
    Rec x;
    mk(&x, ETW_PROV_RT_LOST, ETW_OP_RT_LOST_EVENT, 2, T0 + 9 * MS, 0, 0);
    feed(d, &x.r, &s);
    CHECK(s.n == 4 && at(&s, 3)->type == EVENT_LOST && AS(EventLost, &s, 3)->flags == LOST_IN_KERNEL);
    EtwDecodeStats st;
    etw_decode_stats(d, &st);
    CHECK(st.rt_lost_records == 1 && st.counter_losses == 2 && s.order_ok);
    /* A lost log buffer is a loss of unknown count too */
    c.log_buffers_lost = 1;
    etw_decode_counters(d, T0 + 10 * MS, &c, &sink);
    ready(d, &s, T0 + 11 * MS, 1, TID_A, 1);
    CHECK(s.n == 6 && at(&s, 4)->type == EVENT_LOST && AS(EventLost, &s, 4)->flags == LOST_IN_KERNEL);
    etw_decode_destroy(d);
}

/* Names and paths: UTF-16 to UTF-8, cut at the limit on a code point; a path
 * under no device stays NT, "\??\" is dropped, the device must end at '\'. */
static void test_names_paths(void)
{
    static Seen s;
    EtwDecoder *d = setup(&s, 0);
    Rec x;
    mk(&x, ETW_PROV_THREAD, ETW_OP_THREAD_SETNAME, ETW_SN_VER, T0 + MS, 0, 0);
    put32(x.buf + ETW_SN_PID, PID);
    put32(x.buf + ETW_SN_TID, TID_A);
    /* "a" U+00E9 U+20AC U+1F600, then 70 'z' */
    static const uint16_t w[] = { 'a', 0xe9, 0x20ac, 0xd83d, 0xde00 };
    uint32_t n = 0;
    for (uint32_t i = 0; i < 5; i++, n += 2) memcpy(x.buf + ETW_SN_NAME + n, &w[i], 2);
    for (uint32_t i = 0; i < 70; i++, n += 2) {
        x.buf[ETW_SN_NAME + n] = 'z';
        x.buf[ETW_SN_NAME + n + 1] = 0;
    }
    x.r.user_len = ETW_SN_NAME + n; /* no NUL: ends with the payload */
    feed(d, &x.r, &s);
    CHECK(s.n == 1);
    if (s.n == 1) {
        const EventThreadNamed *e = AS(EventThreadNamed, &s, 0);
        CHECK(e->name_len == THREAD_NAME_MAX);
        CHECK(memcmp(e->name, "a\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80zz", 12) == 0);
    }
    setname(d, &s, T0 + 2 * MS, PID, TID_A, ""); /* a rename to nothing is sent */
    CHECK(s.n == 2 && AS(EventThreadNamed, &s, 1)->name_len == 0);
    setname(d, &s, T0 + 3 * MS, PID_X, TID_X, "x"); /* not traced */
    CHECK(s.n == 2);
    etw_decode_destroy(d);

    d = make_cfg(&s, PID, CAPTURE_LAUNCHED, 0, true, NULL);
    rd_complete(d, &s, T0);
    image_rec(d, &s, ETW_OP_IMAGE_LOAD, T0 + 1, PID, 0x1000, 0, 0, "\\Device\\HarddiskVolume42\\a.dll");
    image_rec(d, &s, ETW_OP_IMAGE_LOAD, T0 + 2, PID, 0x2000, 0, 0, "\\??\\E:\\b.dll");
    image_rec(d, &s, ETW_OP_IMAGE_LOAD, T0 + 3, PID, 0x3000, 0, 0, "\\device\\harddiskvolume1\\c.dll");
    CHECK(s.n == 3);
    if (s.n == 3) {
        CHECK(path_is(&s, 0, "\\Device\\HarddiskVolume42\\a.dll"));
        CHECK(AS(EventModule, &s, 0)->id_kind == MODULE_ID_NONE && AS(EventModule, &s, 0)->id_len == 0);
        CHECK(path_is(&s, 1, "E:\\b.dll") && path_is(&s, 2, "D:\\c.dll"));
    }
    etw_decode_destroy(d);
}

/* ------------------------------------------------------------ the recording */

/* tools/spike/etw_report.c on build/etw_1k.raw: target
 * pid 3892, 2683 target samples (2682 with a stack), burn_sin 1687 :
 * burn_sqrt 557 = 3.03, waiter tid 18892 woken 397 times, 395 by the
 * callback thread tid 22040; main thread tid 7604; 2661 switch-ins of a
 * target thread, all with a stack, 6 of them a first switch-in. */
#define R1K_PID      3892u
#define R1K_SAMPLES  2683u
#define R1K_WAITS    2661u
#define R1K_RATIO    3.03
#define R1K_MAIN     7604u
#define R1K_WAITER   18892u
#define R1K_CALLBACK 22040u

#define BOTTOM 12 /* outermost frames kept per main-thread sample */

typedef struct {
    uint32_t pid;      /* the recording's target */
    uint64_t last, records, samples, waits, lost_stack_records, lost_stack_count;
    bool     order_ok;
    /* Lifecycle, by output position (0 = not seen) */
    uint64_t first_sample, exec_at, exe_at, ntdll_at, started_at;
    uint64_t threads_created, threads_exited, modules, unloads, exits, other_pid_records;
    int32_t  exit_status;
    bool     exe_id_ok, paths_dos;
    /* main thread: its outermost frames, from the bottom */
    uint64_t (*bottom)[BOTTOM];
    uint32_t *depth;
    size_t   nmain, capmain;
    /* waiter's wakers */
    uint64_t waker_tid[64], waker_n[64];
    size_t   nwakers;
    uint64_t waiter_woken;
} Replay;

static void on_replay(void *ctx, const RecordHeader *h)
{
    Replay *r = ctx;
    uint64_t t;
    memcpy(&t, (const uint8_t *)h + 8, 8);
    if (t < r->last) r->order_ok = false;
    r->last = t;
    r->records++;
    if (h->type == EVENT_CAPTURE_STARTED && !r->started_at) r->started_at = r->records;
    if (h->type == EVENT_PROCESS_EXEC && !r->exec_at) r->exec_at = r->records;
    if (h->type == EVENT_MODULE_LOADED || h->type == EVENT_MODULE_UNLOADED) {
        const EventModule *m = (const EventModule *)(const void *)h;
        if (m->pid != r->pid) r->other_pid_records++;
        if (h->type == EVENT_MODULE_UNLOADED) {
            r->unloads++;
            return;
        }
        r->modules++;
        if (m->path_len < 3 || m->path[1] != ':' || m->path[2] != '\\') r->paths_dos = false;
        static const char exe[] = "\\spike_target.exe", nt[] = "\\System32\\ntdll.dll";
        if (!r->exe_at && m->path_len >= sizeof exe - 1 &&
            memcmp(m->path + m->path_len - (sizeof exe - 1), exe, sizeof exe - 1) == 0) {
            r->exe_at = r->records;
            r->exe_id_ok = m->id_kind == MODULE_ID_PE && m->id_len == 8 && m->size != 0 &&
                           memcmp(m->id + 4, &(uint32_t){ (uint32_t)m->size }, 4) == 0;
        }
        if (!r->ntdll_at && m->path_len >= sizeof nt - 1 &&
            memcmp(m->path + m->path_len - (sizeof nt - 1), nt, sizeof nt - 1) == 0)
            r->ntdll_at = r->records;
        return;
    }
    if (h->type == EVENT_THREAD_CREATED || h->type == EVENT_THREAD_EXITED) {
        const EventThreadCreated *c = (const EventThreadCreated *)(const void *)h;
        if (c->pid != r->pid) r->other_pid_records++;
        if (h->type == EVENT_THREAD_CREATED) r->threads_created++;
        else r->threads_exited++;
        return;
    }
    if (h->type == EVENT_PROCESS_EXITED) {
        const EventProcessExited *x = (const EventProcessExited *)(const void *)h;
        if (x->pid != r->pid || x->flags != EXIT_STATUS_KNOWN) r->other_pid_records++;
        r->exits++;
        r->exit_status = x->status;
        return;
    }
    if (h->type == EVENT_PROCESS_CREATED) r->other_pid_records++; /* no child in these recordings */
    if (h->type == EVENT_SAMPLE) {
        const EventSample *e = (const EventSample *)(const void *)h;
        if (e->pid != r->pid) return;
        if (!r->first_sample) r->first_sample = r->records;
        if (e->kind == SAMPLE_WAIT) {
            r->waits++;
            return;
        }
        r->samples++;
        if (e->tid == R1K_MAIN && r->nmain < r->capmain) {
            uint32_t n = e->frame_count;
            for (uint32_t k = 0; k < BOTTOM; k++) r->bottom[r->nmain][k] = k < n ? e->frames[n - 1 - k] : 0;
            r->depth[r->nmain++] = n;
        }
    } else if (h->type == EVENT_WAKEUP) {
        const EventWakeup *w = (const EventWakeup *)(const void *)h;
        if (w->woken_tid != R1K_WAITER) return;
        r->waiter_woken++;
        size_t i = 0;
        while (i < r->nwakers && r->waker_tid[i] != w->waker_tid) i++;
        if (i == r->nwakers) {
            if (i == 64) return;
            r->waker_tid[r->nwakers++] = w->waker_tid;
        }
        r->waker_n[i]++;
    } else if (h->type == EVENT_LOST) {
        const EventLost *l = (const EventLost *)(const void *)h;
        if (l->flags & LOST_STACK) {
            r->lost_stack_records++;
            r->lost_stack_count += l->count;
        }
    }
}

/* burn_sin : burn_sqrt without symbols: main's samples share their outermost
 * frames (RtlUserThreadStart .. main) and part at the return address in main
 * of the burn_* call; the two most common values there are the two calls. */
static double shape_ratio(const Replay *r)
{
    static uint64_t val[256], cnt[256];
    for (uint32_t k = 0; k < BOTTOM; k++) {
        size_t nv = 0;
        uint64_t total = 0;
        for (size_t i = 0; i < r->nmain; i++) {
            if (r->depth[i] <= k) continue;
            total++;
            size_t j = 0;
            while (j < nv && val[j] != r->bottom[i][k]) j++;
            if (j == nv) {
                if (nv == 256) continue;
                val[nv] = r->bottom[i][k];
                cnt[nv++] = 0;
            }
            cnt[j]++;
        }
        uint64_t a = 0, b = 0; /* the two largest counts */
        for (size_t j = 0; j < nv; j++) {
            if (cnt[j] > a) {
                b = a;
                a = cnt[j];
            } else if (cnt[j] > b) {
                b = cnt[j];
            }
        }
        if (total && a * 10 < total * 9) return b ? (double)a / (double)b : 0.0;
    }
    return 0.0;
}

static uint8_t *load_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = n > 0 ? malloc((size_t)n) : NULL;
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    *len = buf ? (size_t)n : 0;
    return buf;
}

/* The order a live real-time consumer receives records in (the first
 * elevated selfcheck saw steps back of up to 656 ms). Each CPU logs into its
 * own buffer of buf_bytes; a buffer that fills is delivered at once, on its
 * own; the others are flushed together every FlushTimer (1 s, counted from the
 * session start) and arrive merged by time. So a busy CPU's full buffer comes
 * ahead of the other CPUs' records of the same second. A record takes its
 * payload plus 48 bytes. Returns the frame offsets in delivery order
 * (malloc'd, *n of them) or NULL; *steps counts records delivered after a
 * later one. */
typedef struct {
    uint64_t at;  /* delivery time of the record's buffer (raw ts) */
    uint32_t idx; /* file position */
    uint32_t off;
} LiveRec;

static int live_cmp(const void *a, const void *b)
{
    const LiveRec *x = a, *y = b;
    if (x->at != y->at) return x->at < y->at ? -1 : 1;
    return x->idx < y->idx ? -1 : x->idx > y->idx;
}

#define LIVE_CPUS 256u

static uint32_t *live_order(const uint8_t *buf, size_t len, const EtwRawHeader *h, uint32_t buf_bytes, size_t *n,
                            uint64_t *steps)
{
    size_t cap = 0;
    EtwRecord rec;
    for (size_t off = ETW_RAW_HEADER_SIZE, fsz; (fsz = etw_raw_frame_read(buf + off, len - off, &rec)) != 0; off += fsz)
        cap++;
    if (!cap) return NULL;
    LiveRec *lr = malloc(cap * sizeof *lr);
    uint32_t *bufid = malloc(cap * sizeof *bufid);
    uint64_t *at = malloc(cap * sizeof *at);
    uint64_t *ts = malloc(cap * sizeof *ts);
    uint32_t *out = malloc(cap * sizeof *out);
    if (!lr || !bufid || !at || !ts || !out) {
        free(lr); free(bufid); free(at); free(ts); free(out);
        return NULL;
    }
    struct { uint32_t id; uint64_t used, deadline, last_ts; bool open; } cpu[LIVE_CPUS];
    memset(cpu, 0, sizeof cpu);
    uint32_t nbuf = 0;
    size_t cnt = 0;
    for (size_t off = ETW_RAW_HEADER_SIZE, fsz; (fsz = etw_raw_frame_read(buf + off, len - off, &rec)) != 0;
         off += fsz, cnt++) {
        uint32_t c = rec.cpu % LIVE_CPUS;
        uint64_t size = (uint64_t)rec.user_len + 48;
        if (cpu[c].open && rec.ts >= cpu[c].deadline) cpu[c].open = false; /* flushed at the deadline */
        if (cpu[c].open && cpu[c].used + size > buf_bytes) {
            at[cpu[c].id] = cpu[c].last_ts; /* full: delivered with its last record */
            cpu[c].open = false;
        }
        if (!cpu[c].open) {
            cpu[c].id = nbuf++;
            cpu[c].used = 0;
            uint64_t k = rec.ts > h->start_qpc ? (rec.ts - h->start_qpc) / h->qpc_freq + 1 : 1;
            cpu[c].deadline = h->start_qpc + k * h->qpc_freq;
            at[cpu[c].id] = cpu[c].deadline;
            cpu[c].open = true;
        }
        cpu[c].used += size;
        cpu[c].last_ts = rec.ts;
        bufid[cnt] = cpu[c].id;
        ts[cnt] = rec.ts;
        lr[cnt].idx = (uint32_t)cnt;
        lr[cnt].off = (uint32_t)off;
    }
    for (size_t i = 0; i < cnt; i++) lr[i].at = at[bufid[i]];
    qsort(lr, cnt, sizeof *lr, live_cmp);
    uint64_t hi = 0;
    *steps = 0;
    for (size_t i = 0; i < cnt; i++) {
        out[i] = lr[i].off;
        uint64_t t = ts[lr[i].idx];
        if (t < hi) (*steps)++;
        else hi = t;
    }
    *n = cnt;
    free(lr); free(bufid); free(at); free(ts);
    return out;
}

/* Replays build/<name> as a launch the backend would make: STARTED and the
 * target's exec inserted first (the recordings were made on drive C: =
 * \Device\HarddiskVolume4), every record, flush. False when the file is
 * absent or another recording. live_bytes 0: in file order; else in the
 * delivery order of live_order with buffers of that size. */
static bool replay_order(const char *name, uint32_t want_pid, Replay *r, EtwDecodeStats *st, uint32_t *ended,
                         size_t *frames, uint32_t live_bytes, uint64_t *live_steps)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", ETWRAW_DIR, name);
    size_t len = 0;
    uint8_t *buf = load_file(path, &len);
    EtwRawHeader h;
    if (!buf || !etw_raw_header_read(buf, len, &h) || h.target_pid != want_pid) {
        printf("etw decode test: %s absent (or another recording): skipped\n", path);
        free(buf);
        return false;
    }
    r->order_ok = true;
    r->paths_dos = true;
    r->pid = h.target_pid;
    EtwDeviceMap dev;
    memset(&dev, 0, sizeof dev);
    dev.n = 1;
    memcpy(dev.dev[0].nt, VOL, sizeof VOL - 1);
    dev.dev[0].nt_len = sizeof VOL - 1;
    memcpy(dev.dev[0].dos, "C:", 2);
    dev.dev[0].dos_len = 2;
    EtwDecodeConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.qpc_freq = h.qpc_freq;
    cfg.start_qpc = h.start_qpc;
    cfg.pid = 0; /* a launch: the pid comes by set_target, after the inserts */
    cfg.mode = CAPTURE_LAUNCHED;
    cfg.flags = (h.options & ETW_RAW_OPT_CSWITCH_STACKS) ? CAPTURE_WAIT_STACKS : 0;
    cfg.offline = true;
    cfg.devices = &dev;
    EtwDecoder *d = etw_decode_create(&cfg);
    CHECK(d != NULL);
    if (!d) {
        free(buf);
        return false;
    }
    EtwDecodeSink sink = { on_replay, r };
    EventCaptureStarted st0;
    memset(&st0, 0, sizeof st0);
    st0.h.size = sizeof st0;
    st0.h.type = EVENT_CAPTURE_STARTED;
    st0.time_ns = etw_qpc_to_ns(h.start_qpc, h.qpc_freq);
    st0.pid = h.target_pid;
    st0.rate_hz = h.requested_hz;
    st0.mode = CAPTURE_LAUNCHED;
    etw_decode_insert(d, &st0.h, &sink);
    union {
        EventProcessExec e;
        uint8_t          b[sizeof(EventProcessExec) + 64];
    } x;
    static const char exe[] = "C:\\code\\unnamed_sampling_profiler\\build\\spike_target.exe";
    memset(&x, 0, sizeof x);
    x.e.h.size = (uint32_t)RECORD_PAD(sizeof x.e + sizeof exe - 1);
    x.e.h.type = EVENT_PROCESS_EXEC;
    x.e.time_ns = st0.time_ns;
    x.e.pid = h.target_pid;
    x.e.path_len = sizeof exe - 1;
    memcpy(x.e.path, exe, sizeof exe - 1);
    etw_decode_insert(d, &x.e.h, &sink);
    etw_decode_set_target(d, h.target_pid, &sink);
    *frames = 0;
    EtwRecord rec;
    if (live_bytes) {
        size_t n = 0;
        uint64_t steps = 0;
        uint32_t *order = live_order(buf, len, &h, live_bytes, &n, &steps);
        CHECK(order != NULL);
        if (live_steps) *live_steps = steps;
        for (size_t i = 0; order && i < n; i++) {
            etw_raw_frame_read(buf + order[i], len - order[i], &rec);
            etw_decode_record(d, &rec, &sink);
            (*frames)++;
        }
        free(order);
    } else {
        size_t off = ETW_RAW_HEADER_SIZE, fsz;
        while ((fsz = etw_raw_frame_read(buf + off, len - off, &rec)) != 0) {
            etw_decode_record(d, &rec, &sink);
            off += fsz;
            (*frames)++;
        }
    }
    etw_decode_flush(d, &sink);
    etw_decode_stats(d, st);
    *ended = etw_decode_ended(d);
    etw_decode_destroy(d);
    free(buf);
    return true;
}

static bool replay(const char *name, uint32_t want_pid, Replay *r, EtwDecodeStats *st, uint32_t *ended,
                   size_t *frames)
{
    return replay_order(name, want_pid, r, st, ended, frames, 0, NULL);
}

/* The ETW recordings delivered in live order (live_order). */
static void test_replay_live(void)
{
    static const struct { const char *name; uint32_t pid; } runs[] = {
        { "etw_1k.raw", R1K_PID }, { "etw_10k.raw", 20392u }, { "etw_spin8k.raw", 20520u },
    };
    static const uint32_t sizes[] = { 1u << 20, 256u << 10, 64u << 10 };
    for (size_t i = 0; i < sizeof runs / sizeof runs[0]; i++) {
        for (size_t k = 0; k < sizeof sizes / sizeof sizes[0]; k++) {
            static Replay r;
            memset(&r, 0, sizeof r);
            EtwDecodeStats st;
            uint32_t ended = 0;
            size_t frames = 0;
            uint64_t steps = 0;
            if (!replay_order(runs[i].name, runs[i].pid, &r, &st, &ended, &frames, sizes[k], &steps)) break;
            CHECK(r.order_ok); /* the output keeps time order whatever the delivery */

            printf("etw live order %s, %u KB buffers: %llu delivered late; samples %llu, waits %llu, lost stacks "
                   "%llu (stream %llu, skipped %llu), orphaned %llu, steps back %llu (max %.1f ms)\n",
                   runs[i].name, sizes[k] >> 10, (unsigned long long)steps, (unsigned long long)r.samples,
                   (unsigned long long)r.waits, (unsigned long long)st.lost_stacks,
                   (unsigned long long)st.lost_stacks_stream, (unsigned long long)st.lost_stacks_skipped,
                   (unsigned long long)st.stacks_orphaned, (unsigned long long)st.steps_back,
                   st.max_step_back_ns / 1e6);
        }
    }
}

static void test_replay_1k(void)
{
    const char *path = ETWRAW_DIR "/etw_1k.raw";
    static Replay r;
    memset(&r, 0, sizeof r);
    r.capmain = 8192;
    r.bottom = malloc(r.capmain * sizeof *r.bottom);
    r.depth = malloc(r.capmain * sizeof *r.depth);
    CHECK(r.bottom && r.depth);
    EtwDecodeStats st;
    uint32_t ended = 0;
    size_t frames = 0;
    if (!r.bottom || !r.depth || !replay("etw_1k.raw", R1K_PID, &r, &st, &ended, &frames)) {
        free(r.bottom);
        free(r.depth);
        return;
    }
    double ratio = shape_ratio(&r);
    uint64_t top = 0, top_n = 0;
    for (size_t i = 0; i < r.nwakers; i++)
        if (r.waker_n[i] > top_n) {
            top_n = r.waker_n[i];
            top = r.waker_tid[i];
        }
    printf("etw decode %s: %zu records, %llu out; samples %llu (analyser %u), lost stacks %llu (%llu records), "
           "waits %llu (%llu unknown); burn_sin:burn_sqrt %.2f (analyser %.2f); waiter woken %llu, top waker %llu "
           "x%llu; switches %llu, wake-ups %llu (in interrupt %llu, waker unknown %llu); two-part %llu, orphaned "
           "%llu, shared %llu, skipped %llu, max user lag %.1f ms; steps back %llu, bad layout %llu\n",
           path, frames, (unsigned long long)r.records, (unsigned long long)r.samples, R1K_SAMPLES,
           (unsigned long long)st.lost_stacks, (unsigned long long)r.lost_stack_records, (unsigned long long)r.waits,
           (unsigned long long)st.waits_unknown, ratio, R1K_RATIO, (unsigned long long)r.waiter_woken,
           (unsigned long long)top, (unsigned long long)top_n, (unsigned long long)st.switches,
           (unsigned long long)st.wakeups, (unsigned long long)st.wakeups_in_interrupt,
           (unsigned long long)st.wakers_unknown, (unsigned long long)st.stacks_two_part,
           (unsigned long long)st.stacks_orphaned, (unsigned long long)st.stacks_shared,
           (unsigned long long)st.lost_stacks_skipped, st.max_user_lag_ns / 1e6, (unsigned long long)st.steps_back,
           (unsigned long long)st.bad_layout);
    CHECK(frames == 158796);
    CHECK(r.order_ok);
    CHECK(st.steps_back == 0 && st.bad_layout == 0);
    CHECK(r.samples * 100 >= R1K_SAMPLES * 98 && r.samples * 100 <= R1K_SAMPLES * 102);
    CHECK(r.samples + st.lost_stacks >= R1K_SAMPLES - 5); /* every target sample is either sent or counted */
    CHECK(ratio > R1K_RATIO * 0.97 && ratio < R1K_RATIO * 1.03);
    CHECK(top == R1K_CALLBACK && top_n * 10 >= r.waiter_woken * 9);
    CHECK(r.lost_stack_count == st.lost_stacks);
    /* Every target event is either sent or counted as a lost stack: 2676 + 2591 + 77 = 2683 + 2661. 76
     * kernel-only events (70 of them waits) are given up because their thread then ran in user mode
     * (lost_stacks_skipped), so the waits sent are about 97% of the analyser's switch-ins. */
    CHECK(r.samples + r.waits + st.lost_stacks == R1K_SAMPLES + R1K_WAITS);
    CHECK(r.waits * 100 >= R1K_WAITS * 97 && r.waits <= R1K_WAITS && st.waits_unknown == 6);
    /* STARTED, the exec, then the exe and ntdll loads, all before the
     * first target sample; the 6 threads; no exit (the capture stopped first:
     * no Process/End of pid 3892 in the file, see test_replay_exit). */
    printf("etw decode %s lifecycle: started #%llu, exec #%llu, exe #%llu, ntdll #%llu, first sample #%llu; "
           "threads %llu created, %llu exited; modules %llu, unloads %llu; exits %llu; pending kept %llu, forced "
           "%llu, dcstart dup %llu\n",
           path, (unsigned long long)r.started_at, (unsigned long long)r.exec_at, (unsigned long long)r.exe_at,
           (unsigned long long)r.ntdll_at, (unsigned long long)r.first_sample, (unsigned long long)r.threads_created,
           (unsigned long long)r.threads_exited, (unsigned long long)r.modules, (unsigned long long)r.unloads,
           (unsigned long long)r.exits, (unsigned long long)st.pending_kept, (unsigned long long)st.pending_forced,
           (unsigned long long)st.dcstart_dup);
    CHECK(r.started_at == 1 && r.exec_at == 2);
    CHECK(r.exe_at > 2 && r.ntdll_at > r.exe_at && r.first_sample > r.ntdll_at);
    CHECK(r.exe_id_ok && r.paths_dos && r.other_pid_records == 0);
    CHECK(r.threads_created == 6 && r.modules == 9 && r.exits == 0 && ended == 0);
    CHECK(st.pending_forced == 0 && st.pending_kept > 0 && st.processes_created == 0 && st.proc_loads_short == 0);
    free(r.bottom);
    free(r.depth);
}

/* The target's exit: etw_10k.raw (spike_target returns 0) and etw_ctrlc.raw
 * (Ctrl-C: STATUS_CONTROL_C_EXIT). Its threads end, its images unload, it
 * exits, and the decoder reports the end. */
static void test_replay_exit(void)
{
    static const struct {
        const char *name;
        uint32_t    pid;
        int32_t     status;
    } runs[] = {
        { "etw_10k.raw", 20392u, 0 },
        { "etw_ctrlc.raw", 4996u, (int32_t)0xC000013Au },
    };
    for (size_t i = 0; i < sizeof runs / sizeof runs[0]; i++) {
        static Replay r;
        memset(&r, 0, sizeof r);
        EtwDecodeStats st;
        uint32_t ended = 0;
        size_t frames = 0;
        if (!replay(runs[i].name, runs[i].pid, &r, &st, &ended, &frames)) continue;
        printf("etw decode %s: %zu records; exec #%llu, exe #%llu, ntdll #%llu, first sample #%llu; threads %llu "
               "created, %llu exited; modules %llu, unloads %llu; exits %llu status %ld; ended %u; samples %llu, "
               "lost stacks %llu, steps back %llu, bad layout %llu\n",
               runs[i].name, frames, (unsigned long long)r.exec_at, (unsigned long long)r.exe_at,
               (unsigned long long)r.ntdll_at, (unsigned long long)r.first_sample,
               (unsigned long long)r.threads_created, (unsigned long long)r.threads_exited,
               (unsigned long long)r.modules, (unsigned long long)r.unloads, (unsigned long long)r.exits,
               (long)r.exit_status, (unsigned)ended, (unsigned long long)r.samples,
               (unsigned long long)st.lost_stacks, (unsigned long long)st.steps_back,
               (unsigned long long)st.bad_layout);
        CHECK(r.order_ok && st.steps_back == 0 && st.bad_layout == 0 && r.other_pid_records == 0);
        CHECK(st.proc_loads_short == 0);
        CHECK(r.exec_at == 2 && r.exe_at > 2 && r.ntdll_at > r.exe_at && r.first_sample > r.ntdll_at);
        CHECK(r.exits == 1 && r.exit_status == runs[i].status && ended == STOP_TARGET_EXITED);
        CHECK(r.threads_exited == r.threads_created && r.unloads == r.modules && r.paths_dos && r.exe_id_ok);
    }
}

int test_etw_decode(void)
{
    failures = 0;
    test_raw_format();
    test_step_back();
    test_two_part_stack();
    test_lost_stack();
    test_merge_quiet_exit();
    test_wakeups();
    test_switches_waits();
    test_shared_user_part();
    test_truncation();
    test_inserts_pause();
    test_full_and_layout();
    test_launch_order();
    test_launch_pid_reuse();
    test_quiet_resolve();
    test_late_image_dcstart();
    test_attach_seed();
    test_attach_seed_ended();
    test_attach_seed_tds();
    test_pending_bounds();
    test_child();
    test_child_excluded();
    test_losses();
    test_names_paths();
    test_replay_1k();
    test_replay_exit();
    test_replay_live();
    return failures;

}
