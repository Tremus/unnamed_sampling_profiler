#ifndef CAPTURE_MACOS_KD_TYPES_H
#define CAPTURE_MACOS_KD_TYPES_H

#include <stddef.h>
#include <stdint.h>

/* kdebug and kperf layouts and ids used by the macOS backend. All of this is
 * private to Apple and may change with any release (plan 5.3); every value is
 * the one tools/spike/kperf_spike.c was seen to work with on macOS 27.0.1, or
 * comes from the R1/R2 reports (docs/research/kdebug-*.md). Nothing outside
 * src/capture/macos/ may include this file. Plain C, no system headers, so the
 * decoder and the session logic run in unprivileged tests on any platform. */

/* bsd/sys/kdebug_private.h, kd_buf, 64-bit layout (uintptr_t is 64-bit on
 * every macOS the backend accepts). */
typedef struct {
    uint64_t timestamp; /* mach_absolute_time ticks */
    uint64_t arg1, arg2, arg3, arg4;
    uint64_t arg5;      /* thread id of the thread that logged the event */
    uint32_t debugid;
    uint32_t cpuid;
    uint64_t unused;
} KdBuf;

typedef char kd_assert_kdbuf_size[sizeof(KdBuf) == 64 ? 1 : -1];

/* bsd/sys/kdebug_private.h, kbufinfo_t (KERN_KDGETBUF). bufid is the pid that
 * owns ktrace, -1 when none (bsd/kern/kdebug.c, KERN_KDGETBUF case, from
 * ktrace_get_owning_pid; read from source, unverified on 27.x: the selfcheck
 * prints it next to the helper's own pid). */
typedef struct {
    int      nkdbufs;    /* events of trace buffer; 0 when none is set up */
    int      nolog;      /* 1 when logging is off */
    unsigned flags;
    int      nkdthreads; /* entries in the thread map (KERN_KDTHRMAP) */
    int      bufid;
} KdBufInfo;

#define KDBG_EVENTID(cls, sub, code) \
    (((uint32_t)(cls) << 24) | ((uint32_t)(sub) << 16) | ((uint32_t)(code) << 2))
#define KDBG_EVENTID_MASK 0xfffffffcu
#define KDBG_CLASS(id)    ((uint32_t)(id) >> 24)
#define KDBG_SUBCLASS(id) (((uint32_t)(id) >> 16) & 0xffu)
#define DBG_FUNC_START    1u
#define DBG_FUNC_END      2u

/* bsd/sys/kdebug.h classes and subclasses */
#define DBG_MACH            1
#define DBG_BSD             4
#define DBG_TRACE           7
#define DBG_DYLD            31
#define DBG_PERF            37
#define DBG_MACH_EXCP_INTR  0x05 /* interrupt START/END brackets (R2) */
#define DBG_MACH_SCHED      0x40
#define DBG_BSD_PROC        0x01 /* fork, exec, exit (R1) */
#define DBG_TRACE_DATA      0
#define DBG_TRACE_STRING    1
#define DBG_TRACE_INFO      2
#define DBG_DYLD_UUID       5    /* image map/unmap (R2) */
/* osfmk/kperf/buffer.h */
#define PERF_GENERIC        0
#define PERF_CALLSTACK      2
#define PERF_LAZY           9

/* Ids the spike decodes (osfmk/kperf/buffer.h, bsd/sys/kdebug.h). T1e owns
 * their meaning; the session layer only counts some of them in the selfcheck. */
#define KD_EV_SCHED         KDBG_EVENTID(DBG_MACH, DBG_MACH_SCHED, 0x0)
#define KD_EV_STACK_HANDOFF KDBG_EVENTID(DBG_MACH, DBG_MACH_SCHED, 0x2)
#define KD_EV_MAKE_RUNNABLE KDBG_EVENTID(DBG_MACH, DBG_MACH_SCHED, 0x6)
#define KD_EV_INTR          KDBG_EVENTID(DBG_MACH, DBG_MACH_EXCP_INTR, 0x0) /* START/END per CPU (R2) */
#define KD_EV_NEWTHREAD     KDBG_EVENTID(DBG_TRACE, DBG_TRACE_DATA, 1)
#define KD_EV_LOST_EVENTS   KDBG_EVENTID(DBG_TRACE, DBG_TRACE_INFO, 2) /* 0x07020008, R1 */
#define KD_EV_GEN_EVENT     KDBG_EVENTID(DBG_PERF, PERF_GENERIC, 0)
#define KD_EV_LZ_WAITSAMPLE KDBG_EVENTID(DBG_PERF, PERF_LAZY, 1)
#define KD_EV_CS_UDATA      KDBG_EVENTID(DBG_PERF, PERF_CALLSTACK, 4)
#define KD_EV_CS_UHDR       KDBG_EVENTID(DBG_PERF, PERF_CALLSTACK, 6)
#define KD_EV_CS_ERROR      KDBG_EVENTID(DBG_PERF, PERF_CALLSTACK, 7)
/* bsd/sys/kdebug.h TRACE_DATA_EXEC, TRACE_DATA_THREAD_TERMINATE (R1 report):
 * EXEC arg1 = pid, arg5 = the new main thread; TERMINATE arg1 = dying tid
 * (its arg5 is the next thread on that CPU, never use it). */
#define KD_EV_EXEC          KDBG_EVENTID(DBG_TRACE, DBG_TRACE_DATA, 2)
#define KD_EV_THREAD_TERM   KDBG_EVENTID(DBG_TRACE, DBG_TRACE_DATA, 3)
/* T1f, R1 report: TRACE_STRING_THREADNAME (osfmk/kern/thread.c via
 * bsd/kern/kdebug.c kernel_debug_string_simple): 32 name bytes in arg1-4,
 * arg5 = the named thread, DBG_FUNC_START on the first record, DBG_FUNC_END on
 * the last; a thread names only itself. BSD_PROC_EXIT (bsd/kern/kern_exit.c
 * proc_exit): arg1 pid, arg2 wait status, START and END, logged by the
 * process's last thread (DBG_BSD is NOT kernel-only: any process can log it).
 * MACH_IDLE (osfmk/kern/sched_prim.c processor_idle): logged by a CPU's idle
 * thread, so its arg5 is that idle thread. DBG_TRACE is the only class user
 * space cannot log (bsd/kern/kdebug.c _kernel_only_event). */
#define KD_EV_THREADNAME    KDBG_EVENTID(DBG_TRACE, DBG_TRACE_STRING, 4) /* 0x07010010 */
/* TRACE_STRING_EXEC: like TRACE_DATA_EXEC logged with an explicit arg5 = the
 * new image's thread (bsd/kern/kern_exec.c exec_mach_imgact, _IST1), by the
 * thread that execs; the only two records that do so (T1f). */
#define KD_EV_STRING_EXEC   KDBG_EVENTID(DBG_TRACE, DBG_TRACE_STRING, 2) /* 0x07010008 */
#define KD_EV_PROC_EXIT     KDBG_EVENTID(DBG_BSD, DBG_BSD_PROC, 1)       /* 0x04010004 */
#define KD_EV_MACH_IDLE     KDBG_EVENTID(DBG_MACH, DBG_MACH_SCHED, 0x9)  /* 0x01400024 */
/* bsd/sys/kdebug_private.h kd_threadmap (KERN_KDTHRMAP): the threads that
 * existed at KERN_KDENABLE. valid is the pid, 1 for kernel_task's threads
 * (bsd/kern/kdebug.c _resolve_kernel_task: command "kernel_task"). */
typedef struct {
    uint64_t thread;
    int32_t  valid;
    char     command[20];
} KdThreadMap;

typedef char kd_assert_threadmap_size[sizeof(KdThreadMap) == 32 ? 1 : -1];

/* osfmk/kperf/callstack.h CALLSTACK_TRUNCATED, in arg1 of KD_EV_CS_UHDR. */
#define KD_CALLSTACK_TRUNCATED (1u << 4)
/* osfmk/kern/ast.h AST_PREEMPT | AST_QUANTUM | AST_URGENT: in arg1 (the
 * outgoing thread's reason) of KD_EV_SCHED / _STACK_HANDOFF, logged by
 * thread_invoke in osfmk/kern/sched_prim.c, a switch of a thread that is
 * still runnable. */
#define KD_SCHED_PREEMPTED     0x7u
/* Pointer-auth bits stripped from user addresses, as the spike does. */
#define KD_USER_ADDR_MASK      0x00007fffffffffffull

/* kperf actions and samplers as the spike sets them up. The action id is
 * arg2 of the PERF_GENERIC start event that opens each sample (plan 5.2). */
#define KPERF_SAMPLER_USTACK (1u << 3) /* osfmk/kperf/action.h SAMPLER_USTACK */
#define KD_ACTION_TIMER      1u        /* on-CPU timer samples */
#define KD_ACTION_WAIT       2u        /* lazy wait samples */
#define KD_ACTION_COUNT      2u        /* asked first; a larger current count is kept (T5g) */
#define KD_ACTION_COUNT_MAX  32u       /* the kernel's maximum on 27.0.1 (R7: 32 accepted, 33 EINVAL) */
#define KD_TIMER_ID          0u

/* bsd/kern/kdebug.c: the typefilter is one bit per (class, subclass). */
#define KD_TYPEFILTER_BYTES  (256 * 256 / 8)

/* mach ticks to ns with the timebase, without overflowing for any uptime. */
static inline uint64_t kd_ticks_to_ns(uint64_t ticks, uint32_t numer, uint32_t denom)
{
    if (numer == denom || denom == 0) return ticks;
    return ticks / denom * numer + ticks % denom * numer / denom;
}

#endif
