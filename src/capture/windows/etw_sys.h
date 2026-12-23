#ifndef CAPTURE_WINDOWS_ETW_SYS_H
#define CAPTURE_WINDOWS_ETW_SYS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "capture/windows/etw_types.h"

/* The system layer under the Windows backend: every ETW call (StartTraceW,
 * ControlTraceW, QueryAllTracesW, TraceSetInformation, TraceQueryInformation,
 * OpenTraceW, ProcessTrace, CloseTrace), the clock and the few machine facts
 * the session and decoder need. The real one (etw_sys_win32.c) wraps advapi32
 * and builds EVENT_TRACE_PROPERTIES, CLASSIC_EVENT_ID and EVENT_TRACE_LOGFILEW
 * itself; tests inject a fake that records calls, fails on demand and replays
 * recordings (tests/capture/windows/etw_raw.h) through consumer_run, so the session logic and setup
 * order are tested unelevated. Its types are plain C, no windows.h, as
 * kd_sys.h on macOS.
 *
 * Launch, attach and the belongs check are not here: they are win_proc.c
 * tested for real unelevated.
 *
 * Every uint32_t-returning call returns 0 on success, otherwise a Win32 error
 * code; the ones the session acts on: */
#define ETW_OK                     0u
#define ETW_ERR_ACCESS_DENIED      5u    /* not elevated, or no SeSystemProfilePrivilege */
#define ETW_ERR_NOT_SUPPORTED      50u
#define ETW_ERR_INVALID_PARAMETER  87u
#define ETW_ERR_MORE_DATA          234u
#define ETW_ERR_ALREADY_EXISTS     183u  /* a session of that name runs */
#define ETW_ERR_CANCELLED          1223u /* ProcessTrace after CloseTrace */
#define ETW_ERR_NO_SYSTEM_RESOURCES 1450u /* no free logger slot (8 system loggers
                                            at most): BACKEND_ERR_IN_USE; the
                                            exact code for a full system logger
                                            table is unverified */
#define ETW_ERR_NOT_FOUND          4201u /* ERROR_WMI_INSTANCE_NOT_FOUND: no such session */
#define ETW_ERR_PRIVILEGE_NOT_HELD 1314u /* setting the profile interval unelevated
                                            (reading it works) */

#define ETW_SESSION_NAME_MAX 64u    /* bytes incl. NUL; names are ASCII */
#define ETW_SESSION_PREFIX   "profiler-" /* "profiler-<helper pid>-<n>" */

/* The session as the backend sets it: system logger mode
 * (EVENT_TRACE_SYSTEM_LOGGER_MODE | EVENT_TRACE_REAL_TIME_MODE), the QPC
 * clock (Wnode.ClientContext 1), a fresh Wnode.Guid. Spike values: buffers of
 * 1024 KB, min 2 * ncpu + 16, max min + 256, flush every 1 s. */
typedef struct EtwSessionSpec {
    char     name[ETW_SESSION_NAME_MAX];
    uint32_t enable_flags;   /* ETW_FLAG_* (ETW_FLAGS_CAPTURE) */
    uint32_t buffer_kb;
    uint32_t min_buffers, max_buffers;
    uint32_t flush_s;        /* FlushTimer: the live latency */
} EtwSessionSpec;

/* A session's counters (EVENT_TRACE_PROPERTIES after ControlTraceW QUERY or
 * STOP). An increase of events_lost or rt_buffers_lost between two polls is
 * one EVENT_LOST (LOST_IN_KERNEL | LOST_COUNT_KNOWN) with the increase. */
typedef struct EtwCounters {
    uint64_t events_lost;      /* EventsLost */
    uint64_t rt_buffers_lost;  /* RealTimeBuffersLost */
    uint64_t log_buffers_lost; /* LogBuffersLost */
    uint32_t buffers;          /* NumberOfBuffers */
    uint32_t free_buffers;     /* FreeBuffers */
    uint32_t buffer_kb;        /* BufferSize (KB) */
    uint32_t max_buffers;      /* MaximumBuffers */
    uint32_t flush_s;          /* FlushTimer */
} EtwCounters;

/* An event whose stack is walked (TraceStackTracingInfo, a CLASSIC_EVENT_ID
 * of the provider's GUID and the opcode as Type). */
typedef struct EtwStackEvent {
    uint16_t provider;  /* ETW_PROV_* */
    uint8_t  opcode;
    uint8_t  reserved;
} EtwStackEvent;

/* TraceSystemTraceEnableFlagsInfo: PERFINFO_GROUPMASK, 8 masks; masks[0]
 * holds the ETW_FLAG_* bits. Pause clears ETW_FLAG_PROFILE there (and the
 * stack walks through set_stacks), resume sets it back (tested against the fake and
 * live). */
#define ETW_GROUP_MASKS 8u

/* NT device to DOS drive table (QueryDosDeviceW for A: to Z:), for the
 * decoder to turn \Device\HarddiskVolume3\x into C:\x. UTF-8. A path under
 * no prefix is sent as it came. */
#define ETW_DEVICE_MAX     26u
#define ETW_DEVICE_NT_MAX  128u
typedef struct EtwDeviceMap {
    uint32_t n;
    struct {
        char     nt[ETW_DEVICE_NT_MAX]; /* "\Device\HarddiskVolume3", no NUL counted */
        uint32_t nt_len;
        char     dos[4];                /* "C:" */
        uint32_t dos_len;
    } dev[ETW_DEVICE_MAX];
} EtwDeviceMap;

/* What the crash guard undoes: stop the session by name, set the profile
 * interval back. Copied by guard(); the handlers read only the copy. */
typedef struct EtwGuardState {
    char     session[ETW_SESSION_NAME_MAX];
    uint32_t old_interval;     /* 100 ns units */
    bool     interval_changed; /* restore old_interval */
} EtwGuardState;

/* Called by consumer_run on the consumer thread for every record, in
 * delivery order. rec is valid during the call only. */
typedef void (*EtwRecordFn)(void *arg, const EtwRecord *rec);

typedef struct EtwSys {
    void *ctx;

    /* --- session */
    /* StartTraceW. *session is the TRACEHANDLE. */
    uint32_t (*start)(void *ctx, const EtwSessionSpec *spec, uint64_t *session);
    /* ControlTraceW(STOP) by name (works for a session another process
     * started). out may be NULL. ETW_ERR_NOT_FOUND when none runs. */
    uint32_t (*stop)(void *ctx, const char *name, EtwCounters *out);
    /* ControlTraceW(QUERY) on our session, every poll. */
    uint32_t (*query)(void *ctx, uint64_t session, EtwCounters *out);
    /* QueryAllTracesW: fn once per running session name (UTF-8). For the
     * stale-session rule: a "profiler-<pid>-<n>" whose pid is not alive is
     * stopped at start. */
    uint32_t (*list_sessions)(void *ctx, void (*fn)(void *arg, const char *name), void *arg);
    /* TraceSetInformation(TraceStackTracingInfo); n 0 turns stack walks off. */
    uint32_t (*set_stacks)(void *ctx, uint64_t session, const EtwStackEvent *ev, uint32_t n);
    /* TraceQueryInformation / TraceSetInformation(TraceSystemTraceEnableFlagsInfo). */
    uint32_t (*get_groups)(void *ctx, uint64_t session, uint32_t masks[ETW_GROUP_MASKS]);
    uint32_t (*set_groups)(void *ctx, uint64_t session, const uint32_t masks[ETW_GROUP_MASKS]);
    /* TraceQueryInformation / TraceSetInformation(TraceSampledProfileIntervalInfo)
     * with session handle 0, Source 0: machine-wide, 100 ns units. The read
     * back is logged, never taken as the rate in effect (above 8192 Hz it
     * reads back what was asked while the kernel delivers ~8190 Hz). */
    uint32_t (*interval_get)(void *ctx, uint32_t *interval);
    uint32_t (*interval_set)(void *ctx, uint32_t interval);

    /* --- consumer */
    /* OpenTraceW on the session name, PROCESS_TRACE_MODE_REAL_TIME |
     * _EVENT_RECORD | _RAW_TIMESTAMP, records to fn(arg). */
    uint32_t (*consumer_open)(void *ctx, const char *name, EtwRecordFn fn, void *arg, uint64_t *consumer);
    /* ProcessTrace: blocks on the calling thread (the backend's consumer
     * thread), delivering records to fn, until the session stops (0) or
     * consumer_close is called (ETW_ERR_CANCELLED). A fake replays a file or
     * a list of records and returns. */
    uint32_t (*consumer_run)(void *ctx, uint64_t consumer);
    /* CloseTrace. Any thread; consumer_run returns soon after. */
    void     (*consumer_close)(void *ctx, uint64_t consumer);

    /* --- clock and machine */
    uint64_t (*qpc)(void *ctx);        /* QueryPerformanceCounter: the stream's clock */
    uint64_t (*qpc_freq)(void *ctx);   /* QueryPerformanceFrequency */
    uint64_t (*wall_ns)(void *ctx);    /* GetSystemTimePreciseAsFileTime, ns since 1970 UTC */
    uint64_t (*mono_ns)(void *ctx);    /* os_mono_ns: the decoder's quiet-stream clock */
    uint32_t (*ncpu)(void *ctx);       /* GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) */
    uint32_t (*self_pid)(void *ctx);
    bool     (*pid_alive)(void *ctx, uint32_t pid); /* OpenProcess + GetExitCodeProcess */
    void     (*sleep_ms)(void *ctx, uint32_t ms);
    /* QueryDosDeviceW for every drive letter. May be NULL: paths stay NT. */
    uint32_t (*devices)(void *ctx, EtwDeviceMap *out);

    /* While armed (state non-NULL), a console close, logoff or shutdown
     * (SetConsoleCtrlHandler) and an unhandled exception
     * (SetUnhandledExceptionFilter) stop the session and restore the
     * interval from the copy of state, once. Armed before the first
     * configuring call, updated when the interval is first changed, disarmed
     * (NULL) after teardown. Ctrl-C and Ctrl-Break are left to the helper
     * which stops the capture normally. */
    void     (*guard)(void *ctx, const EtwGuardState *state);

    /* ControlTraceW(EVENT_TRACE_CONTROL_UPDATE) by name with new EnableFlags
     * (the rest as a QUERY of the session returns it): the session's pause and resume (it stops
     * SampledProfile, clearing PROFILE in the group masks does not). May be
     * NULL: pause then falls back to the group masks. */
    uint32_t (*update_flags)(void *ctx, const char *name, uint32_t enable_flags);
} EtwSys;


/* The real layer (etw_sys_win32.c, Windows only). */
const EtwSys *etw_sys_win32(void);

#endif
