/*
 * kperf_spike.c - throwaway spike: can we sample user stacks and read context
 * switches for one process through kperf + kdebug on this macOS version?
 *
 * Build:  cc -O2 -g -Wall -Wextra -o build/kperf_spike tools/spike/kperf_spike.c
 * Run:    sudo build/kperf_spike [-s seconds] [-r hz] [-w usec] [-W] [-p] [-v] [-o file] <pid>
 *         sudo build/kperf_spike [-s seconds] [-r hz] [-w usec] [-W] [-p] [-v] [-o file] -- <program> [args...]
 *
 *   -s  capture duration in seconds (default 5)
 *   -r  sample rate in Hz (default 1000)
 *   -p  PET mode: sample every thread of the target each tick, blocked ones too
 *   -w  only take a wait stack when a thread was off CPU for more than this many
 *       microseconds (default 0: every wait)
 *   -W  no wait stacks
 *   -v  print a histogram of every event id that came out of the trace buffer
 *   -o  also write every kd_buf read from the trace buffer, unfiltered, to <file>
 *
 * -o file format (all integers little-endian, as on arm64 and x86_64 macOS):
 *   offset size field
 *        0    8 magic        "KDRAWSP1" (bytes 4b 44 52 41 57 53 50 31)
 *        8    4 version      1
 *       12    4 header_size  48; records start at this offset
 *       16    4 record_size  sizeof(kd_buf) = 64
 *       20    4 tb_numer     mach_timebase_info numer
 *       24    4 tb_denom     mach_timebase_info denom; ns = ticks * numer / denom
 *       28    4 pid          target pid (int32)
 *       32    4 sample_hz    requested rate from -r (the kperf timer period is rounded)
 *       36    4 action_timer action id of the timer (on-CPU) samples (arg2 of PERF_GENERIC start)
 *       40    4 action_wait  action id of the lazy wait samples; always 2, even when -W is
 *                              given or the kernel refuses wait stacks
 *       44    4 reserved     0
 *       48    .  records     raw kd_buf, record_size bytes each, in read order, to end of file
 *   kd_buf: u64 timestamp (mach ticks), u64 arg1..arg4, u64 arg5 (thread id),
 *   u32 debugid, u32 cpuid, u64 unused (the kernel's 64-bit kd_buf; see the struct below). Record count =
 *   (file size - header_size) / record_size.
 *
 * kperf.framework and CoreSymbolication.framework are private. The event
 * layouts are taken from xnu's osfmk/kperf/{buffer.h,callstack.c} and
 * bsd/sys/kdebug.h. kdebug is one system-wide session: starting this takes the
 * trace buffer away from whoever had it (Instruments, tailspin, fs_usage...).
 */

#include <dlfcn.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---------------------------------------------------------------- arena */

/* One huge address-space reservation, committed in steps as it fills. Pointers
 * into it stay valid for the whole session because it never moves. */
typedef struct {
    uint8_t *base;
    size_t   reserved;
    size_t   committed;
    size_t   used;
} Arena;

#define ARENA_COMMIT_STEP ((size_t)16 << 20)

static bool arena_init(Arena *a, size_t reserve)
{
    void *p = mmap(NULL, reserve, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return false;
    *a = (Arena){ .base = p, .reserved = reserve };
    return true;
}

/* NULL when the reservation is exhausted; the caller ends the capture. */
static void *arena_push(Arena *a, size_t size)
{
    size = (size + 7) & ~(size_t)7;
    if (size > a->reserved - a->used) return NULL;
    size_t end = a->used + size;
    if (end > a->committed) {
        size_t want = (end + ARENA_COMMIT_STEP - 1) & ~(ARENA_COMMIT_STEP - 1);
        if (want > a->reserved) want = a->reserved;
        if (mprotect(a->base + a->committed, want - a->committed, PROT_READ | PROT_WRITE) != 0)
            return NULL;
        a->committed = want;
    }
    void *p = a->base + a->used;
    a->used = end;
    return p;
}

/* The check the real profiler would run now and then, to chain a second
 * reservation before the first one runs out. */
static bool arena_nearly_full(const Arena *a)
{
    return a->used > a->reserved / 4 * 3;
}

/* --------------------------------------------------------------- kperf */

#define KPERF_SAMPLER_USTACK (1U << 3)

static int      (*kperf_action_count_set)(uint32_t count);
static int      (*kperf_action_samplers_set)(uint32_t actionid, uint32_t samplers);
static int      (*kperf_action_filter_set_by_pid)(uint32_t actionid, int32_t pid);
static int      (*kperf_timer_count_set)(uint32_t count);
static int      (*kperf_timer_period_set)(uint32_t timerid, uint64_t ticks);
static int      (*kperf_timer_action_set)(uint32_t timerid, uint32_t actionid);
static int      (*kperf_timer_pet_set)(uint32_t timerid);
static int      (*kperf_lazy_wait_action_set)(uint32_t actionid);
static int      (*kperf_lazy_wait_time_threshold_set)(uint64_t ticks);
static int      (*kperf_sample_set)(uint32_t enabled);
static int      (*kperf_reset)(void);
static uint64_t (*kperf_ns_to_ticks)(uint64_t ns);

static bool kperf_load(void)
{
    void *h = dlopen("/System/Library/PrivateFrameworks/kperf.framework/kperf", RTLD_LAZY);
    if (!h) {
        fprintf(stderr, "dlopen kperf: %s\n", dlerror());
        return false;
    }
    struct { const char *name; void **fn; } syms[] = {
        { "kperf_action_count_set",         (void **)&kperf_action_count_set },
        { "kperf_action_samplers_set",      (void **)&kperf_action_samplers_set },
        { "kperf_action_filter_set_by_pid", (void **)&kperf_action_filter_set_by_pid },
        { "kperf_timer_count_set",          (void **)&kperf_timer_count_set },
        { "kperf_timer_period_set",         (void **)&kperf_timer_period_set },
        { "kperf_timer_action_set",         (void **)&kperf_timer_action_set },
        { "kperf_timer_pet_set",            (void **)&kperf_timer_pet_set },
        { "kperf_lazy_wait_action_set",         (void **)&kperf_lazy_wait_action_set },
        { "kperf_lazy_wait_time_threshold_set", (void **)&kperf_lazy_wait_time_threshold_set },
        { "kperf_sample_set",               (void **)&kperf_sample_set },
        { "kperf_reset",                    (void **)&kperf_reset },
        { "kperf_ns_to_ticks",              (void **)&kperf_ns_to_ticks },
    };
    bool ok = true;
    for (size_t i = 0; i < sizeof syms / sizeof syms[0]; i++) {
        *syms[i].fn = dlsym(h, syms[i].name);
        if (!*syms[i].fn) {
            fprintf(stderr, "kperf.framework has no %s\n", syms[i].name);
            ok = false;
        }
    }
    return ok;
}

/* -------------------------------------------------------------- kdebug */

/* bsd/sys/kdebug_private.h, 64-bit layout */
typedef struct {
    uint64_t  timestamp;
    uintptr_t arg1, arg2, arg3, arg4;
    uintptr_t arg5; /* thread id */
    uint32_t  debugid;
    uint32_t  cpuid;
    uintptr_t unused;
} kd_buf;

typedef struct {
    int          nkdbufs;
    int          nolog;
    unsigned int flags;
    int          nkdthreads;
    int          bufid;
} kbufinfo_t;

#define KDBG_EVENTID(cls, sub, code) \
    (((uint32_t)(cls) << 24) | ((uint32_t)(sub) << 16) | ((uint32_t)(code) << 2))
#define KDBG_EVENTID_MASK 0xfffffffcu

#define DBG_MACH       1
#define DBG_TRACE      7
#define DBG_PERF       37
#define DBG_MACH_SCHED 0x40
#define DBG_TRACE_DATA 0
#define DBG_TRACE_INFO 2
#define PERF_GENERIC   0
#define PERF_CALLSTACK 2
#define PERF_LAZY      9
#define DBG_FUNC_START 1u

#define ACTION_TIMER 1
#define ACTION_WAIT  2

#define EV_SCHED         KDBG_EVENTID(DBG_MACH, DBG_MACH_SCHED, 0x0)
#define EV_STACK_HANDOFF KDBG_EVENTID(DBG_MACH, DBG_MACH_SCHED, 0x2)
#define EV_MAKE_RUNNABLE KDBG_EVENTID(DBG_MACH, DBG_MACH_SCHED, 0x6)
#define EV_NEWTHREAD     KDBG_EVENTID(DBG_TRACE, DBG_TRACE_DATA, 1)
#define EV_LOST_EVENTS   KDBG_EVENTID(DBG_TRACE, DBG_TRACE_INFO, 2)
#define EV_GEN_EVENT     KDBG_EVENTID(DBG_PERF, PERF_GENERIC, 0)
#define EV_LZ_WAITSAMPLE KDBG_EVENTID(DBG_PERF, PERF_LAZY, 1)
#define EV_CS_UDATA      KDBG_EVENTID(DBG_PERF, PERF_CALLSTACK, 4)
#define EV_CS_UHDR       KDBG_EVENTID(DBG_PERF, PERF_CALLSTACK, 6)
#define EV_CS_ERROR      KDBG_EVENTID(DBG_PERF, PERF_CALLSTACK, 7)

#define TYPEFILTER_BYTES (256 * 256 / 8)

static int kd_ctl(int op, int value)
{
    int mib[4] = { CTL_KERN, KERN_KDEBUG, op, value };
    return sysctl(mib, 4, NULL, NULL, NULL, 0);
}

static int kd_bufinfo(kbufinfo_t *info)
{
    int mib[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDGETBUF };
    size_t size = sizeof *info;
    return sysctl(mib, 3, info, &size, NULL, 0);
}

static void typefilter_allow(uint8_t *bits, unsigned cls, unsigned sub)
{
    unsigned i = cls << 8 | sub;
    bits[i / 8] |= (uint8_t)(1u << (i % 8));
}

static int kd_set_typefilter(uint8_t *bits)
{
    int mib[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDSET_TYPEFILTER };
    size_t size = TYPEFILTER_BYTES;
    return sysctl(mib, 3, bits, &size, NULL, 0);
}

/* Returns the number of events read, or -1. */
static long kd_read(kd_buf *buf, size_t capacity)
{
    int mib[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDREADTR };
    size_t size = capacity * sizeof *buf; /* bytes in, event count out */
    if (sysctl(mib, 3, buf, &size, NULL, 0) != 0) return -1;
    return (long)size;
}

/* ---------------------------------------------------- CoreSymbolication */

typedef struct { uintptr_t a, b; } CSTypeRef;
typedef struct { uint64_t location, length; } CSRange;
#define kCSNow 0x8000000000000000ull

static CSTypeRef   (*CSSymbolicatorCreateWithPid)(pid_t pid);
static CSTypeRef   (*CSSymbolicatorGetSymbolWithAddressAtTime)(CSTypeRef, uint64_t addr, uint64_t time);
static CSTypeRef   (*CSSymbolicatorGetSymbolOwnerWithAddressAtTime)(CSTypeRef, uint64_t addr, uint64_t time);
static const char *(*CSSymbolGetName)(CSTypeRef);
static CSRange     (*CSSymbolGetRange)(CSTypeRef);
static const char *(*CSSymbolOwnerGetName)(CSTypeRef);
static bool        (*CSIsNull)(CSTypeRef);

static bool cs_load(void)
{
    void *h = dlopen("/System/Library/PrivateFrameworks/CoreSymbolication.framework/CoreSymbolication", RTLD_LAZY);
    if (!h) return false;
    CSSymbolicatorCreateWithPid = dlsym(h, "CSSymbolicatorCreateWithPid");
    CSSymbolicatorGetSymbolWithAddressAtTime = dlsym(h, "CSSymbolicatorGetSymbolWithAddressAtTime");
    CSSymbolicatorGetSymbolOwnerWithAddressAtTime = dlsym(h, "CSSymbolicatorGetSymbolOwnerWithAddressAtTime");
    CSSymbolGetName = dlsym(h, "CSSymbolGetName");
    CSSymbolGetRange = dlsym(h, "CSSymbolGetRange");
    CSSymbolOwnerGetName = dlsym(h, "CSSymbolOwnerGetName");
    CSIsNull = dlsym(h, "CSIsNull");
    return CSSymbolicatorCreateWithPid && CSSymbolicatorGetSymbolWithAddressAtTime &&
           CSSymbolicatorGetSymbolOwnerWithAddressAtTime && CSSymbolGetName && CSSymbolGetRange &&
           CSSymbolOwnerGetName && CSIsNull;
}

static bool      g_have_cs;
static CSTypeRef g_symbolicator;

typedef struct {
    uint64_t    start; /* function start, or the address itself when unknown */
    const char *name;
    const char *module;
} Symbol;

static Symbol symbolicate(uint64_t addr)
{
    Symbol s = { addr, NULL, NULL };
    if (!g_have_cs || CSIsNull(g_symbolicator)) return s;
    CSTypeRef owner = CSSymbolicatorGetSymbolOwnerWithAddressAtTime(g_symbolicator, addr, kCSNow);
    if (!CSIsNull(owner)) s.module = CSSymbolOwnerGetName(owner);
    CSTypeRef sym = CSSymbolicatorGetSymbolWithAddressAtTime(g_symbolicator, addr, kCSNow);
    if (!CSIsNull(sym)) {
        s.name = CSSymbolGetName(sym);
        s.start = CSSymbolGetRange(sym).location;
    }
    return s;
}

/* ------------------------------------------------------- capture state */

#define MAX_STACK_FRAMES 264 /* MAX_UCALLSTACK_FRAMES is 256 */
#define THREAD_SLOTS     1024 /* power of two */
#define MAX_WAKERS       4

typedef struct {
    uint64_t tid; /* 0: empty slot */
    uint64_t samples;
    uint64_t on_cpu_since; /* trace timestamp, 0 when off CPU */
    uint64_t on_cpu_ticks;
    uint64_t switches_out;
    uint64_t preempted;
    uint64_t wakeups;
    struct { uint64_t tid, count; } wakers[MAX_WAKERS];
    uint64_t wait_samples;
    uint64_t waited_ticks; /* summed over the waits the kernel reported */
    uint64_t last_wait_ticks;
    uint32_t pending_action; /* action of the stack being logged */
    /* user stack being reassembled from a header and its data events */
    uint32_t pending_total;
    uint32_t pending_user;
    uint32_t pending_got;
    uint64_t pending_time;
    uint64_t pending[MAX_STACK_FRAMES];
} Thread;

typedef struct {
    uint64_t time; /* trace timestamp */
    uint64_t tid;
    uint64_t first_frame; /* index into the frame arena */
    uint32_t frame_count;
    bool     is_wait;    /* taken as the thread came back from a wait */
    uint64_t wait_ticks; /* how long that wait was */
    uint64_t lr;         /* the fixup value xnu appends: the link register */
} Sample;

static Thread   g_threads[THREAD_SLOTS];
static int      g_thread_count;
static Arena    g_sample_arena, g_frame_arena;
static uint64_t g_sample_count, g_frame_count;
static bool     g_arena_exhausted;
static uint64_t g_truncated_stacks, g_stack_errors, g_incomplete_stacks;
static uint64_t g_cpu_samples, g_wait_samples, g_lost_event_records;

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static Thread *thread_find(uint64_t tid, bool create)
{
    uint64_t h = tid * 0x9e3779b97f4a7c15ull;
    for (unsigned i = 0; i < THREAD_SLOTS; i++) {
        Thread *t = &g_threads[(h + i) & (THREAD_SLOTS - 1)];
        if (t->tid == tid) return t;
        if (t->tid == 0) {
            if (!create || g_thread_count >= THREAD_SLOTS / 2) return NULL;
            t->tid = tid;
            g_thread_count++;
            return t;
        }
    }
    return NULL;
}

/* Ask the task for its threads. Needs the task port, which root gets for
 * ordinary processes but not for hardened or platform binaries; without it the
 * thread set still fills in from samples and thread-creation events. */
static void refresh_threads(task_t task)
{
    if (task == MACH_PORT_NULL) return;
    thread_act_array_t list;
    mach_msg_type_number_t count;
    if (task_threads(task, &list, &count) != KERN_SUCCESS) return;
    for (mach_msg_type_number_t i = 0; i < count; i++) {
        thread_identifier_info_data_t info;
        mach_msg_type_number_t n = THREAD_IDENTIFIER_INFO_COUNT;
        if (thread_info(list[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&info, &n) == KERN_SUCCESS)
            thread_find(info.thread_id, true);
        mach_port_deallocate(mach_task_self(), list[i]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)list, count * sizeof *list);
}

static void finish_stack(Thread *t)
{
    /* The last user frame is the fixup value xnu appends (the link register on
     * arm64). It is only a real caller when the leaf has no frame yet, so it
     * is kept beside the stack and not in it. */
    uint32_t n = t->pending_user > 0 ? t->pending_user - 1 : 0;
    uint64_t lr = t->pending_user > 0 ? t->pending[n] & 0x00007fffffffffffull : 0;
    while (n > 0 && t->pending[n - 1] == 0) n--; /* the walk ends on a null return address */
    bool is_wait = t->pending_action == ACTION_WAIT;
    t->pending_total = 0;
    t->pending_action = 0;
    if (n == 0) return;

    Sample *s = arena_push(&g_sample_arena, sizeof *s);
    uint64_t *frames = arena_push(&g_frame_arena, n * sizeof *frames);
    if (!s || !frames) {
        g_arena_exhausted = true;
        return;
    }
    for (uint32_t i = 0; i < n; i++)
        frames[i] = t->pending[i] & 0x00007fffffffffffull; /* drop pointer-auth bits */
    *s = (Sample){ t->pending_time, t->tid, g_frame_count, n, is_wait, is_wait ? t->last_wait_ticks : 0, lr };
    g_frame_count += n;
    g_sample_count++;
    if (is_wait) {
        g_wait_samples++;
        t->wait_samples++;
    } else {
        g_cpu_samples++;
        t->samples++;
    }
}

static void handle_event(const kd_buf *ev, pid_t pid)
{
    switch (ev->debugid & KDBG_EVENTID_MASK) {
    case EV_LOST_EVENTS:
        g_lost_event_records++;
        break;
    case EV_GEN_EVENT: {
        /* start of a sample: what was sampled, action id */
        if (!(ev->debugid & DBG_FUNC_START)) break;
        Thread *t = thread_find(ev->arg5, false);
        if (t) t->pending_action = (uint32_t)ev->arg2;
        break;
    }
    case EV_LZ_WAITSAMPLE: {
        /* wait time, runnable time, running time; logged by the thread that
         * waited, as it comes back on CPU, for every process */
        Thread *t = thread_find(ev->arg5, false);
        if (!t) break;
        t->last_wait_ticks = ev->arg1;
        t->waited_ticks += ev->arg1;
        break;
    }
    case EV_CS_UHDR: {
        /* flags, user frames (fixup included), async index, async frames */
        Thread *t = thread_find(ev->arg5, true);
        if (!t) break;
        if (t->pending_total) g_incomplete_stacks++;
        if (ev->arg1 & (1u << 4)) g_truncated_stacks++; /* CALLSTACK_TRUNCATED */
        t->pending_user = (uint32_t)ev->arg2;
        t->pending_total = (uint32_t)(ev->arg2 + ev->arg4);
        if (t->pending_total > MAX_STACK_FRAMES) t->pending_total = MAX_STACK_FRAMES;
        if (t->pending_user > t->pending_total) t->pending_user = t->pending_total;
        t->pending_got = 0;
        t->pending_time = ev->timestamp;
        break;
    }
    case EV_CS_UDATA: {
        Thread *t = thread_find(ev->arg5, false);
        if (!t || !t->pending_total) break;
        uintptr_t args[4] = { ev->arg1, ev->arg2, ev->arg3, ev->arg4 };
        for (int i = 0; i < 4 && t->pending_got < t->pending_total; i++)
            t->pending[t->pending_got++] = args[i];
        if (t->pending_got == t->pending_total) finish_stack(t);
        break;
    }
    case EV_CS_ERROR:
        g_stack_errors++;
        break;
    case EV_NEWTHREAD:
        /* new thread id, its pid */
        if ((pid_t)ev->arg2 == pid) thread_find(ev->arg1, true);
        break;
    case EV_SCHED:
    case EV_STACK_HANDOFF: {
        /* reason, incoming thread id, outgoing priority, incoming priority;
         * the event is logged by the outgoing thread */
        Thread *out = thread_find(ev->arg5, false);
        Thread *in = thread_find(ev->arg2, false);
        if (out) {
            if (out->on_cpu_since) out->on_cpu_ticks += ev->timestamp - out->on_cpu_since;
            out->on_cpu_since = 0;
            out->switches_out++;
            if (ev->arg1 & 0x7) out->preempted++; /* AST_PREEMPT | AST_QUANTUM | AST_URGENT */
        }
        if (in) in->on_cpu_since = ev->timestamp;
        break;
    }
    case EV_MAKE_RUNNABLE: {
        /* woken thread id, its priority, wait result; logged by the waker */
        Thread *t = thread_find(ev->arg1, false);
        if (!t) break;
        t->wakeups++;
        int slot = -1;
        for (int i = 0; i < MAX_WAKERS; i++) {
            if (t->wakers[i].tid == ev->arg5) { slot = i; break; }
            if (slot < 0 && t->wakers[i].count == 0) slot = i;
        }
        if (slot >= 0) {
            t->wakers[slot].tid = ev->arg5;
            t->wakers[slot].count++;
        }
        break;
    }
    }
}

/* ------------------------------------------------------- event histogram */

#define HIST_SLOTS 4096
static struct { uint32_t id; uint64_t count; } g_hist[HIST_SLOTS];

static void hist_add(uint32_t id)
{
    id &= KDBG_EVENTID_MASK;
    for (unsigned i = 0; i < HIST_SLOTS; i++) {
        unsigned s = (id * 2654435761u + i) % HIST_SLOTS;
        if (g_hist[s].count == 0 || g_hist[s].id == id) {
            g_hist[s].id = id;
            g_hist[s].count++;
            return;
        }
    }
}

/* --------------------------------------------------------------- report */

typedef struct {
    Symbol   sym;
    uint64_t count;
} FuncCount;

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static int cmp_func_desc(const void *a, const void *b)
{
    const FuncCount *x = a, *y = b;
    return x->count < y->count ? 1 : x->count > y->count ? -1 : 0;
}

static int cmp_thread_desc(const void *a, const void *b)
{
    const Thread *x = *(Thread *const *)a, *y = *(Thread *const *)b;
    return x->on_cpu_ticks < y->on_cpu_ticks ? 1 : x->on_cpu_ticks > y->on_cpu_ticks ? -1 : 0;
}

static void print_frame(uint64_t addr)
{
    Symbol s = symbolicate(addr);
    if (s.name)
        printf("    %-40s  %s + %llu\n", s.name, s.module ? s.module : "?", (unsigned long long)(addr - s.start));
    else
        printf("    0x%-38llx  %s\n", (unsigned long long)addr, s.module ? s.module : "?");
}

static void print_stack(const Sample *s, const uint64_t *frames)
{
    for (uint32_t i = 0; i < s->frame_count; i++) print_frame(frames[s->first_frame + i]);
    printf("  link register:\n");
    print_frame(s->lr);
}

typedef struct {
    uint64_t hash;
    uint64_t sample; /* index of one sample with this stack */
    uint64_t count;
    uint64_t ticks;
} WaitSite;

static int cmp_wait_hash(const void *a, const void *b)
{
    const WaitSite *x = a, *y = b;
    return x->hash < y->hash ? -1 : x->hash > y->hash;
}

static int cmp_wait_ticks_desc(const void *a, const void *b)
{
    const WaitSite *x = a, *y = b;
    return x->ticks < y->ticks ? 1 : x->ticks > y->ticks ? -1 : 0;
}

static void report(double seconds, double ticks_to_ns, unsigned hz, bool pet)
{
    const Sample *samples = (const Sample *)g_sample_arena.base;
    const uint64_t *frames = (const uint64_t *)g_frame_arena.base;

    printf("\n== user stacks ==\n");
    printf("on-cpu samples: %llu in %.2f s (%.0f/s); wait stacks: %llu; average depth %.1f\n",
           (unsigned long long)g_cpu_samples, seconds, g_cpu_samples / seconds, (unsigned long long)g_wait_samples,
           g_sample_count ? (double)g_frame_count / g_sample_count : 0.0);
    printf("truncated: %llu, errors: %llu, headers without all their data: %llu\n",
           (unsigned long long)g_truncated_stacks, (unsigned long long)g_stack_errors,
           (unsigned long long)g_incomplete_stacks);
    printf("lost-event records from the kernel: %llu\n", (unsigned long long)g_lost_event_records);
    printf("arena use: samples %zu KB, frames %zu KB (reserve %zu GB each)\n",
           g_sample_arena.used >> 10, g_frame_arena.used >> 10, g_sample_arena.reserved >> 30);

    if (g_cpu_samples) {
        /* self time: count leaf addresses, then merge them by function */
        uint64_t *leaves = malloc(g_cpu_samples * sizeof *leaves);
        uint64_t leaf_count = 0;
        for (uint64_t i = 0; i < g_sample_count; i++)
            if (!samples[i].is_wait) leaves[leaf_count++] = frames[samples[i].first_frame];
        qsort(leaves, leaf_count, sizeof *leaves, cmp_u64);

        enum { MAX_FUNCS = 8192 };
        FuncCount *funcs = calloc(MAX_FUNCS, sizeof *funcs);
        int func_count = 0;
        for (uint64_t i = 0; i < leaf_count;) {
            uint64_t j = i;
            while (j < leaf_count && leaves[j] == leaves[i]) j++;
            Symbol s = symbolicate(leaves[i]);
            int f = 0;
            while (f < func_count && funcs[f].sym.start != s.start) f++;
            if (f == func_count && func_count < MAX_FUNCS) funcs[func_count++].sym = s;
            if (f < func_count) funcs[f].count += j - i;
            i = j;
        }
        qsort(funcs, (size_t)func_count, sizeof *funcs, cmp_func_desc);

        printf("\ntop functions by self samples (on-cpu only):\n");
        for (int f = 0; f < func_count && f < 20; f++) {
            char addr[32];
            snprintf(addr, sizeof addr, "0x%llx", (unsigned long long)funcs[f].sym.start);
            printf("  %6.2f%%  %7llu  %-40s  %s\n", 100.0 * funcs[f].count / leaf_count,
                   (unsigned long long)funcs[f].count, funcs[f].sym.name ? funcs[f].sym.name : addr,
                   funcs[f].sym.module ? funcs[f].sym.module : "?");
        }
        free(funcs);
        free(leaves);

        /* Does the frame-pointer walk lose the caller of a leaf function? When
         * the leaf has not pushed a frame, its caller is only in the link
         * register, and the walk's second frame is really the caller's caller. */
        uint64_t lr_is_second = 0, lr_in_leaf = 0, lr_elsewhere = 0, example = UINT64_MAX;
        for (uint64_t i = 0; i < g_sample_count; i++) {
            const Sample *s = &samples[i];
            if (s->is_wait || s->frame_count < 2) continue;
            const uint64_t *f = &frames[s->first_frame];
            if (s->lr == f[1]) {
                lr_is_second++;
            } else if (symbolicate(s->lr).start == symbolicate(f[0]).start) {
                lr_in_leaf++;
            } else {
                lr_elsewhere++;
                if (example == UINT64_MAX || i == g_sample_count / 2) example = i;
            }
        }
        printf("\n== leaf callers (on-cpu samples) ==\n");
        printf("link register is the walk's second frame:      %llu\n", (unsigned long long)lr_is_second);
        printf("link register points into the leaf function:   %llu\n", (unsigned long long)lr_in_leaf);
        printf("link register points somewhere else:           %llu  (walk may be missing the leaf's caller)\n",
               (unsigned long long)lr_elsewhere);
        if (example != UINT64_MAX) {
            printf("example of the last kind, thread %llu, leaf first:\n", (unsigned long long)samples[example].tid);
            print_stack(&samples[example], frames);
        }
    }

    if (g_wait_samples) {
        /* group wait stacks that are frame-for-frame identical */
        WaitSite *sites = malloc(g_wait_samples * sizeof *sites);
        uint64_t n = 0;
        for (uint64_t i = 0; i < g_sample_count; i++) {
            const Sample *s = &samples[i];
            if (!s->is_wait) continue;
            uint64_t h = 1469598103934665603ull;
            for (uint32_t f = 0; f < s->frame_count; f++) h = (h ^ frames[s->first_frame + f]) * 1099511628211ull;
            sites[n++] = (WaitSite){ h, i, 1, s->wait_ticks };
        }
        qsort(sites, n, sizeof *sites, cmp_wait_hash);
        uint64_t groups = 0;
        for (uint64_t i = 0; i < n; i++) {
            if (groups && sites[groups - 1].hash == sites[i].hash) {
                sites[groups - 1].count++;
                sites[groups - 1].ticks += sites[i].ticks;
            } else {
                sites[groups++] = sites[i];
            }
        }
        qsort(sites, groups, sizeof *sites, cmp_wait_ticks_desc);

        printf("\n== where threads waited (%llu distinct stacks) ==\n", (unsigned long long)groups);
        for (uint64_t g = 0; g < groups && g < 6; g++) {
            const Sample *s = &samples[sites[g].sample];
            printf("\n%.1f ms waited over %llu waits, e.g. thread %llu, leaf first:\n",
                   sites[g].ticks * ticks_to_ns / 1e6, (unsigned long long)sites[g].count, (unsigned long long)s->tid);
            for (uint32_t i = 0; i < s->frame_count; i++) print_frame(frames[s->first_frame + i]);
        }
        free(sites);
    }

    printf("\n== threads (from scheduler events) ==\n");
    Thread *order[THREAD_SLOTS];
    int n = 0;
    uint64_t total_ticks = 0;
    for (int i = 0; i < THREAD_SLOTS; i++) {
        if (!g_threads[i].tid) continue;
        order[n++] = &g_threads[i];
        total_ticks += g_threads[i].on_cpu_ticks;
    }
    qsort(order, (size_t)n, sizeof *order, cmp_thread_desc);
    printf("%10s %10s %8s %9s %10s %8s %11s %10s  %s\n", "thread", "on-cpu ms", "samples", "switches", "preempted",
           "wakeups", "wait stacks", "waited ms", "woken most by");
    for (int i = 0; i < n; i++) {
        const Thread *t = order[i];
        int best = 0;
        for (int w = 1; w < MAX_WAKERS; w++)
            if (t->wakers[w].count > t->wakers[best].count) best = w;
        printf("%10llu %10.2f %8llu %9llu %10llu %8llu %11llu %10.2f  ", (unsigned long long)t->tid,
               t->on_cpu_ticks * ticks_to_ns / 1e6, (unsigned long long)t->samples,
               (unsigned long long)t->switches_out, (unsigned long long)t->preempted,
               (unsigned long long)t->wakeups, (unsigned long long)t->wait_samples,
               t->waited_ticks * ticks_to_ns / 1e6);
        if (t->wakers[best].count)
            printf("thread %llu (%llu)%s\n", (unsigned long long)t->wakers[best].tid,
                   (unsigned long long)t->wakers[best].count, thread_find(t->wakers[best].tid, false) ? "" : ", other process");
        else
            printf("-\n");
    }
    double cpu_seconds = total_ticks * ticks_to_ns / 1e9;
    printf("total on-cpu time %.3f s", cpu_seconds);
    if (!pet)
        printf("; at %u Hz that predicts about %.0f samples, got %llu", hz, cpu_seconds * hz,
               (unsigned long long)g_cpu_samples);
    printf("\n");
}

/* ----------------------------------------------------------------- main */

/* Fork the target as the invoking user, held until tracing is running. */
static pid_t launch(char **argv, int *release_fd)
{
    int fds[2];
    if (pipe(fds) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        close(fds[1]);
        const char *uid = getenv("SUDO_UID"), *gid = getenv("SUDO_GID");
        if (gid && setgid((gid_t)atoi(gid)) != 0) _exit(126);
        if (uid && setuid((uid_t)atoi(uid)) != 0) _exit(126);
        char go;
        if (read(fds[0], &go, 1) != 1) _exit(126);
        close(fds[0]);
        execvp(argv[0], argv);
        fprintf(stderr, "exec %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    close(fds[0]);
    *release_fd = fds[1];
    return pid;
}

static void usage(void)
{
    fprintf(stderr, "usage: sudo kperf_spike [-s seconds] [-r hz] [-w usec] [-W] [-p] [-v] [-o file] <pid>\n"
                    "       sudo kperf_spike [-s seconds] [-r hz] [-w usec] [-W] [-p] [-v] [-o file] -- <program> [args...]\n");
    exit(2);
}

#define STEP(call)                                                        \
    do {                                                                  \
        int step_ret = (call);                                            \
        if (step_ret != 0) {                                              \
            fprintf(stderr, "FAILED: %s -> %d (errno %d: %s)\n", #call,   \
                    step_ret, errno, strerror(errno));                    \
            goto teardown;                                                \
        }                                                                 \
    } while (0)

int main(int argc, char **argv)
{
    double seconds = 5;
    unsigned hz = 1000;
    bool pet = false, verbose = false, wait_stacks = true;
    const char *out_path = NULL;
    FILE *out = NULL;
    bool out_failed = false;
    uint64_t out_records = 0;
    unsigned long long wait_usec = 0;
    int opt;
    while ((opt = getopt(argc, argv, "s:r:w:Wpvo:")) != -1) {
        switch (opt) {
        case 's': seconds = atof(optarg); break;
        case 'r': hz = (unsigned)atoi(optarg); break;
        case 'w': wait_usec = strtoull(optarg, NULL, 10); break;
        case 'W': wait_stacks = false; break;
        case 'p': pet = true; break;
        case 'v': verbose = true; break;
        case 'o': out_path = optarg; break;
        default: usage();
        }
    }
    bool launching = optind > 1 && strcmp(argv[optind - 1], "--") == 0;
    if (optind >= argc || seconds <= 0 || hz == 0) usage();

    if (geteuid() != 0) {
        fprintf(stderr, "kperf and kdebug need root: run this with sudo\n");
        return 1;
    }
    if (!kperf_load()) return 1;
    g_have_cs = cs_load();
    if (!g_have_cs) fprintf(stderr, "CoreSymbolication unavailable: addresses will not be named\n");

    size_t reserve = (size_t)16 << 30;
    if (!arena_init(&g_sample_arena, reserve) || !arena_init(&g_frame_arena, reserve)) {
        perror("reserving arenas");
        return 1;
    }

    pid_t pid;
    int release_fd = -1;
    if (launching) {
        pid = launch(&argv[optind], &release_fd);
        if (pid < 0) {
            perror("launch");
            return 1;
        }
    } else {
        pid = (pid_t)atoi(argv[optind]);
        if (pid <= 0 || kill(pid, 0) != 0) {
            fprintf(stderr, "no process with pid %s\n", argv[optind]);
            return 1;
        }
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    double ticks_to_ns = (double)tb.numer / tb.denom;

    if (out_path) {
        out = fopen(out_path, "wb");
        if (!out) {
            perror(out_path);
            return 1;
        }
        const char *su = getenv("SUDO_UID"), *sg = getenv("SUDO_GID");
        if (su && sg && fchown(fileno(out), (uid_t)strtoul(su, NULL, 10), (gid_t)strtoul(sg, NULL, 10)) != 0)
            perror("fchown");
        uint8_t hdr[48] = { 'K', 'D', 'R', 'A', 'W', 'S', 'P', '1' };
        uint32_t f[10] = { 1, sizeof hdr, sizeof(kd_buf), tb.numer, tb.denom, (uint32_t)pid, hz, ACTION_TIMER,
                           ACTION_WAIT, 0 };
        for (int i = 0; i < 10; i++)
            for (int b = 0; b < 4; b++) hdr[8 + i * 4 + b] = (uint8_t)(f[i] >> (8 * b));
        if (fwrite(hdr, sizeof hdr, 1, out) != 1) {
            perror(out_path);
            fclose(out);
            return 1;
        }
    }

    task_t task = MACH_PORT_NULL;
    kern_return_t kr = task_for_pid(mach_task_self(), pid, &task);
    printf("target pid %d, task port: %s\n", pid, kr == KERN_SUCCESS ? "ok" : mach_error_string(kr));

    kbufinfo_t before = { 0 };
    if (kd_bufinfo(&before) == 0 && before.nkdbufs > 0)
        printf("kdebug already had a session (%d events of buffer, logging %s): taking it over\n", before.nkdbufs,
               before.nolog ? "off" : "on");

    int status = 1;
    size_t read_capacity = 1 << 16;
    kd_buf *events = malloc(read_capacity * sizeof *events);
    uint8_t *typefilter = calloc(1, TYPEFILTER_BYTES);
    uint64_t total_events = 0, reads = 0, biggest_read = 0;
    bool exited = false, warned_reserve = false;
    double elapsed = 0;
    kbufinfo_t info = { 0 };

    STEP(kd_ctl(KERN_KDREMOVE, 0));
    STEP(kperf_reset());
    STEP(kperf_action_count_set(2));
    STEP(kperf_action_samplers_set(ACTION_TIMER, KPERF_SAMPLER_USTACK));
    STEP(kperf_action_filter_set_by_pid(ACTION_TIMER, pid));
    STEP(kperf_action_samplers_set(ACTION_WAIT, KPERF_SAMPLER_USTACK));
    STEP(kperf_action_filter_set_by_pid(ACTION_WAIT, pid));
    STEP(kperf_timer_count_set(1));
    STEP(kperf_timer_period_set(0, kperf_ns_to_ticks(1000000000ull / hz)));
    STEP(kperf_timer_action_set(0, ACTION_TIMER));
    if (pet) STEP(kperf_timer_pet_set(0));
    if (wait_stacks) {
        /* Not fatal: on-cpu sampling is still worth having without it. */
        int a = kperf_lazy_wait_time_threshold_set(kperf_ns_to_ticks(wait_usec * 1000));
        int b = kperf_lazy_wait_action_set(ACTION_WAIT);
        if (a != 0 || b != 0) {
            printf("wait stacks refused (threshold -> %d, action -> %d, errno %d: %s)\n", a, b, errno, strerror(errno));
            wait_stacks = false;
        }
    }

    STEP(kd_ctl(KERN_KDSETBUF, 1 << 20));
    STEP(kd_ctl(KERN_KDSETUP, 0));
    typefilter_allow(typefilter, DBG_MACH, DBG_MACH_SCHED);
    typefilter_allow(typefilter, DBG_MACH, 0x05); /* DBG_MACH_EXCP_INTR: interrupt START/END brackets */
    typefilter_allow(typefilter, 31, 5);          /* DBG_DYLD, DBG_DYLD_UUID: image map/unmap events */
    typefilter_allow(typefilter, DBG_TRACE, DBG_TRACE_DATA);
    typefilter_allow(typefilter, DBG_TRACE, 1);   /* DBG_TRACE_STRING: thread and path strings */
    typefilter_allow(typefilter, DBG_TRACE, 2);   /* DBG_TRACE_INFO */
    typefilter_allow(typefilter, 4, 1);           /* DBG_BSD, DBG_BSD_PROC: exec and exit */
    typefilter_allow(typefilter, DBG_PERF, PERF_GENERIC);
    typefilter_allow(typefilter, DBG_PERF, PERF_CALLSTACK);
    typefilter_allow(typefilter, DBG_PERF, PERF_LAZY);
    if (kd_set_typefilter(typefilter) != 0)
        printf("typefilter rejected (%s): reading every event class instead\n", strerror(errno));
    STEP(kd_ctl(KERN_KDENABLE, 1));
    STEP(kperf_sample_set(1));

    kd_bufinfo(&info);
    printf("tracing: %u Hz%s, %.1f s, kernel buffer %d events", hz, pet ? " (PET)" : "", seconds, info.nkdbufs);
    if (wait_stacks) printf(", wait stacks for waits over %llu us", wait_usec);
    printf("\n");

    refresh_threads(task);
    if (launching) {
        if (write(release_fd, "g", 1) != 1) perror("releasing target");
        close(release_fd);
    }

    uint64_t start = mach_absolute_time();
    uint64_t deadline = start + (uint64_t)(seconds * 1e9 / ticks_to_ns);
    uint64_t next_refresh = 0;
    for (;;) {
        uint64_t now = mach_absolute_time();
        bool last = g_stop || exited || now >= deadline || g_arena_exhausted;

        if (now >= next_refresh) {
            refresh_threads(task);
            next_refresh = now + (uint64_t)(100e6 / ticks_to_ns);
            /* Created once the target has loaded its images, and kept after it
             * exits so the report can still name functions. */
            if (g_have_cs && g_sample_count && CSIsNull(g_symbolicator))
                g_symbolicator = CSSymbolicatorCreateWithPid(pid);
        }

        long count = kd_read(events, read_capacity);
        if (count < 0) {
            perror("KERN_KDREADTR");
            break;
        }
        if (out && count > 0 && fwrite(events, sizeof *events, (size_t)count, out) != (size_t)count) {
            perror(out_path);
            fclose(out);
            out = NULL;
            out_failed = true;
        }
        if (out) out_records += (uint64_t)count;
        for (long i = 0; i < count; i++) {
            if (verbose) hist_add(events[i].debugid);
            handle_event(&events[i], pid);
        }
        total_events += (uint64_t)count;
        reads++;
        if ((uint64_t)count > biggest_read) biggest_read = (uint64_t)count;

        if (!warned_reserve && (arena_nearly_full(&g_sample_arena) || arena_nearly_full(&g_frame_arena))) {
            printf("an arena is past 75%% of its reserve\n");
            warned_reserve = true;
        }
        if (last && (size_t)count < read_capacity) break;

        if (launching && waitpid(pid, NULL, WNOHANG) == pid) exited = true;
        else if (!launching && kill(pid, 0) != 0) exited = true;
        if ((size_t)count < read_capacity / 2) usleep(10000);
    }
    elapsed = (mach_absolute_time() - start) * ticks_to_ns / 1e9;
    status = 0;

    printf("stopped after %.2f s: %s\n", elapsed,
           g_arena_exhausted ? "arena reserve exhausted" : exited ? "target exited" : g_stop ? "interrupted" : "time up");
    printf("%llu events in %llu reads (largest %llu of %zu)\n", (unsigned long long)total_events,
           (unsigned long long)reads, (unsigned long long)biggest_read, read_capacity);

teardown:
    if (out && fclose(out) != 0) {
        perror(out_path);
        out_failed = true;
    }
    if (out_path && !out_failed) fprintf(stderr, "%s: %llu records written\n", out_path, (unsigned long long)out_records);
    kperf_sample_set(0);
    kd_ctl(KERN_KDENABLE, 0);
    kperf_reset();
    kd_ctl(KERN_KDREMOVE, 0);
    if (release_fd >= 0 && status != 0) close(release_fd); /* the held child sees EOF and exits */
    if (status != 0) return status;

    if (g_have_cs && !exited) g_symbolicator = CSSymbolicatorCreateWithPid(pid); /* pick up late dlopens */
    if (verbose) {
        printf("\n== event ids ==\n");
        for (unsigned i = 0; i < HIST_SLOTS; i++)
            if (g_hist[i].count)
                printf("  0x%08x  class %3u sub %3u code %5u  %llu\n", g_hist[i].id, g_hist[i].id >> 24,
                       (g_hist[i].id >> 16) & 0xff, (g_hist[i].id >> 2) & 0x3fff, (unsigned long long)g_hist[i].count);
    }
    report(elapsed, ticks_to_ns, hz, pet);
    if (out_failed) fprintf(stderr, "%s: record file is incomplete\n", out_path);

    if (launching && !exited) {
        kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
    }
    return out_failed ? 1 : 0;
}
