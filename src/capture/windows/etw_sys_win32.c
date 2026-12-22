/* The real EtwSys (etw_sys.h): advapi32's ETW calls as tools/spike/etw_spike.c
 * makes them (seen to work on Windows 11 build 26300), the clocks,
 * the NT device table and the crash guard. Every structure is from the SDK's
 * evntrace.h and evntcons.h; none of it leaves this file. */
#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <rpc.h>
#include <evntcons.h>
#include <evntrace.h>

#include <stdlib.h>
#include <string.h>

#include "base/os_time.h"
#include "capture/windows/etw_sys.h"

/* etw_types.h keeps its own copies of these, so the decoder builds without
 * windows.h; they must be the SDK's. */
typedef char check_flag_process[ETW_FLAG_PROCESS == EVENT_TRACE_FLAG_PROCESS ? 1 : -1];
typedef char check_flag_thread[ETW_FLAG_THREAD == EVENT_TRACE_FLAG_THREAD ? 1 : -1];
typedef char check_flag_image[ETW_FLAG_IMAGE_LOAD == EVENT_TRACE_FLAG_IMAGE_LOAD ? 1 : -1];
typedef char check_flag_cswitch[ETW_FLAG_CSWITCH == EVENT_TRACE_FLAG_CSWITCH ? 1 : -1];
typedef char check_flag_dispatcher[ETW_FLAG_DISPATCHER == EVENT_TRACE_FLAG_DISPATCHER ? 1 : -1];
typedef char check_flag_profile[ETW_FLAG_PROFILE == EVENT_TRACE_FLAG_PROFILE ? 1 : -1];
typedef char check_hdr_classic[ETW_HDR_FLAG_CLASSIC_HEADER == EVENT_HEADER_FLAG_CLASSIC_HEADER ? 1 : -1];
typedef char check_hdr_procidx[ETW_HDR_FLAG_PROCESSOR_INDEX == EVENT_HEADER_FLAG_PROCESSOR_INDEX ? 1 : -1];
typedef char check_err_access[ETW_ERR_ACCESS_DENIED == ERROR_ACCESS_DENIED ? 1 : -1];
typedef char check_err_exists[ETW_ERR_ALREADY_EXISTS == ERROR_ALREADY_EXISTS ? 1 : -1];
typedef char check_err_cancelled[ETW_ERR_CANCELLED == ERROR_CANCELLED ? 1 : -1];
typedef char check_err_resources[ETW_ERR_NO_SYSTEM_RESOURCES == ERROR_NO_SYSTEM_RESOURCES ? 1 : -1];
typedef char check_err_not_found[ETW_ERR_NOT_FOUND == ERROR_WMI_INSTANCE_NOT_FOUND ? 1 : -1];
typedef char check_err_privilege[ETW_ERR_PRIVILEGE_NOT_HELD == ERROR_PRIVILEGE_NOT_HELD ? 1 : -1];
typedef char check_err_more_data[ETW_ERR_MORE_DATA == ERROR_MORE_DATA ? 1 : -1];
typedef char check_group_masks[ETW_GROUP_MASKS * 4 == 32 ? 1 : -1]; /* PERFINFO_GROUPMASK: 8 ULONGs */

#define NAME_WCHARS 1024 /* room for a session's name, and its log file name in a query */

typedef struct {
    EVENT_TRACE_PROPERTIES p;
    wchar_t                name[NAME_WCHARS];
    wchar_t                file[NAME_WCHARS];
} Props;

static void props_init(Props *sp)
{
    memset(sp, 0, sizeof *sp);
    sp->p.Wnode.BufferSize = sizeof *sp;
    sp->p.LoggerNameOffset = offsetof(Props, name);
    sp->p.LogFileNameOffset = offsetof(Props, file);
}

static bool to_wide(const char *s, wchar_t *out, int cap)
{
    return MultiByteToWideChar(CP_UTF8, 0, s, -1, out, cap) > 0;
}

static void counters_of(const EVENT_TRACE_PROPERTIES *p, EtwCounters *out)
{
    if (!out) return;
    out->events_lost = p->EventsLost;
    out->rt_buffers_lost = p->RealTimeBuffersLost;
    out->log_buffers_lost = p->LogBuffersLost;
    out->buffers = p->NumberOfBuffers;
    out->free_buffers = p->FreeBuffers;
    out->buffer_kb = p->BufferSize;
    out->max_buffers = p->MaximumBuffers;
    out->flush_s = p->FlushTimer;
}

/* The profile interval needs SeSystemProfilePrivilege, held but not enabled
 * in an elevated token. */
static void enable_profile_privilege(void)
{
    static LONG done;
    if (InterlockedExchange(&done, 1)) return;
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return;
    TOKEN_PRIVILEGES tp;
    memset(&tp, 0, sizeof tp);
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (LookupPrivilegeValueW(NULL, L"SeSystemProfilePrivilege", &tp.Privileges[0].Luid))
        AdjustTokenPrivileges(token, FALSE, &tp, sizeof tp, NULL, NULL);
    CloseHandle(token);
}

/* ------------------------------------------------------------ session */

static uint32_t sys_start(void *ctx, const EtwSessionSpec *spec, uint64_t *session)
{
    (void)ctx;
    static Props sp; /* 4 KB; one helper thread */
    props_init(&sp);
    wchar_t name[ETW_SESSION_NAME_MAX];
    if (!to_wide(spec->name, name, ETW_SESSION_NAME_MAX)) return ERROR_INVALID_PARAMETER;
    sp.p.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    sp.p.Wnode.ClientContext = 1; /* QPC */
    if (UuidCreate(&sp.p.Wnode.Guid) != RPC_S_OK) return ERROR_INVALID_PARAMETER;
    sp.p.LogFileMode = EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_SYSTEM_LOGGER_MODE;
    sp.p.LogFileNameOffset = 0;
    sp.p.EnableFlags = spec->enable_flags;
    sp.p.BufferSize = spec->buffer_kb;
    sp.p.MinimumBuffers = spec->min_buffers;
    sp.p.MaximumBuffers = spec->max_buffers;
    sp.p.FlushTimer = spec->flush_s;
    TRACEHANDLE h = 0;
    ULONG e = StartTraceW(&h, name, &sp.p);
    if (e == ERROR_SUCCESS) *session = (uint64_t)h;
    return e;
}

static uint32_t sys_stop(void *ctx, const char *name, EtwCounters *out)
{
    (void)ctx;
    static Props sp;
    props_init(&sp);
    wchar_t w[ETW_SESSION_NAME_MAX];
    if (!to_wide(name, w, ETW_SESSION_NAME_MAX)) return ERROR_INVALID_PARAMETER;
    ULONG e = ControlTraceW(0, w, &sp.p, EVENT_TRACE_CONTROL_STOP);
    if (e == ERROR_SUCCESS) counters_of(&sp.p, out);
    return e;
}

static uint32_t sys_query(void *ctx, uint64_t session, EtwCounters *out)
{
    (void)ctx;
    static Props sp;
    props_init(&sp);
    ULONG e = ControlTraceW((TRACEHANDLE)session, NULL, &sp.p, EVENT_TRACE_CONTROL_QUERY);
    if (e == ERROR_SUCCESS) counters_of(&sp.p, out);
    return e;
}

#define LIST_MAX 64 /* QueryAllTracesW's own limit */

static uint32_t sys_list_sessions(void *ctx, void (*fn)(void *arg, const char *name), void *arg)
{
    (void)ctx;
    Props *all = calloc(LIST_MAX, sizeof *all); /* 260 KB, once per start */
    PEVENT_TRACE_PROPERTIES ptrs[LIST_MAX];
    if (!all) return ERROR_NOT_ENOUGH_MEMORY;
    for (int i = 0; i < LIST_MAX; i++) {
        props_init(&all[i]);
        ptrs[i] = &all[i].p;
    }
    ULONG n = 0;
    ULONG e = QueryAllTracesW(ptrs, LIST_MAX, &n);
    if (e == ERROR_SUCCESS || e == ERROR_MORE_DATA) {
        for (ULONG i = 0; i < n && i < LIST_MAX; i++) {
            char name[ETW_SESSION_NAME_MAX * 4];
            const wchar_t *w = (const wchar_t *)((const char *)&all[i] + all[i].p.LoggerNameOffset);
            all[i].name[NAME_WCHARS - 1] = 0;
            if (WideCharToMultiByte(CP_UTF8, 0, w, -1, name, (int)sizeof name, NULL, NULL) > 0) fn(arg, name);
        }
        e = ERROR_SUCCESS;
    }
    free(all);
    return e;
}

static uint32_t sys_set_stacks(void *ctx, uint64_t session, const EtwStackEvent *ev, uint32_t n)
{
    (void)ctx;
    CLASSIC_EVENT_ID ids[8];
    if (n > 8) return ERROR_INVALID_PARAMETER;
    memset(ids, 0, sizeof ids);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *g = etw_provider_guid(ev[i].provider);
        if (!g) return ERROR_INVALID_PARAMETER;
        memcpy(&ids[i].EventGuid, g, sizeof ids[i].EventGuid);
        ids[i].Type = ev[i].opcode;
    }
    /* n 0: an empty list turns stack walks off (unverified). */
    return TraceSetInformation((TRACEHANDLE)session, TraceStackTracingInfo, n ? ids : NULL,
                               (ULONG)(n * sizeof ids[0]));
}

static uint32_t sys_get_groups(void *ctx, uint64_t session, uint32_t masks[ETW_GROUP_MASKS])
{
    (void)ctx;
    ULONG m[ETW_GROUP_MASKS], got = 0;
    memset(m, 0, sizeof m);
    ULONG e = TraceQueryInformation((TRACEHANDLE)session, TraceSystemTraceEnableFlagsInfo, m, sizeof m, &got);
    if (e == ERROR_SUCCESS)
        for (uint32_t i = 0; i < ETW_GROUP_MASKS; i++) masks[i] = m[i];
    return e;
}

static uint32_t sys_set_groups(void *ctx, uint64_t session, const uint32_t masks[ETW_GROUP_MASKS])
{
    (void)ctx;
    ULONG m[ETW_GROUP_MASKS];
    for (uint32_t i = 0; i < ETW_GROUP_MASKS; i++) m[i] = masks[i];
    return TraceSetInformation((TRACEHANDLE)session, TraceSystemTraceEnableFlagsInfo, m, sizeof m);
}

/* Machine-wide: session handle 0, Source 0 (the timer), as PerfView and
 * xperf -setprofint do. */
static uint32_t sys_interval_get(void *ctx, uint32_t *interval)
{
    (void)ctx;
    enable_profile_privilege();
    TRACE_PROFILE_INTERVAL tpi;
    memset(&tpi, 0, sizeof tpi);
    ULONG got = 0;
    ULONG e = TraceQueryInformation(0, TraceSampledProfileIntervalInfo, &tpi, sizeof tpi, &got);
    if (e == ERROR_SUCCESS) *interval = tpi.Interval;
    return e;
}

static uint32_t sys_interval_set(void *ctx, uint32_t interval)
{
    (void)ctx;
    enable_profile_privilege();
    TRACE_PROFILE_INTERVAL tpi;
    memset(&tpi, 0, sizeof tpi);
    tpi.Interval = interval;
    return TraceSetInformation(0, TraceSampledProfileIntervalInfo, &tpi, sizeof tpi);
}

/* ------------------------------------------------------------ consumer */

/* The callback's target, reached through EVENT_RECORD.UserContext. Slots are
 * reused round robin and never freed: a capture's ProcessTrace has long
 * returned before CONSUMER_SLOTS later captures could reuse its slot. */
#define CONSUMER_SLOTS 16
typedef struct {
    EtwRecordFn fn;
    void       *arg;
} ConsumerSlot;
static ConsumerSlot g_slots[CONSUMER_SLOTS];
static uint32_t     g_slot_next;

static VOID WINAPI on_event(PEVENT_RECORD ev)
{
    const ConsumerSlot *slot = ev->UserContext;
    if (!slot || !slot->fn) return;
    const EVENT_HEADER *h = &ev->EventHeader;
    EtwRecord r;
    r.ts = (uint64_t)h->TimeStamp.QuadPart;
    r.pid = h->ProcessId;
    r.tid = h->ThreadId;
    r.provider = etw_provider_of((const uint8_t *)&h->ProviderId);
    r.opcode = h->EventDescriptor.Opcode;
    r.version = h->EventDescriptor.Version;
    r.header_flags = h->Flags;
    r.cpu = (h->Flags & EVENT_HEADER_FLAG_PROCESSOR_INDEX) ? ev->BufferContext.ProcessorIndex
                                                           : ev->BufferContext.ProcessorNumber;
    r.user_len = ev->UserDataLength;
    r.reserved = 0;
    r.user = ev->UserData;
    slot->fn(slot->arg, &r);
}

static uint32_t sys_consumer_open(void *ctx, const char *name, EtwRecordFn fn, void *arg, uint64_t *consumer)
{
    (void)ctx;
    wchar_t w[ETW_SESSION_NAME_MAX];
    if (!to_wide(name, w, ETW_SESSION_NAME_MAX)) return ERROR_INVALID_PARAMETER;
    ConsumerSlot *slot = &g_slots[g_slot_next++ % CONSUMER_SLOTS];
    slot->fn = fn;
    slot->arg = arg;
    EVENT_TRACE_LOGFILEW log;
    memset(&log, 0, sizeof log);
    log.LoggerName = w;
    log.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD |
                           PROCESS_TRACE_MODE_RAW_TIMESTAMP;
    log.EventRecordCallback = on_event;
    log.Context = slot;
    TRACEHANDLE h = OpenTraceW(&log);
    if (h == INVALID_PROCESSTRACE_HANDLE) {
        DWORD e = GetLastError();
        return e ? e : ERROR_INVALID_PARAMETER;
    }
    *consumer = (uint64_t)h;
    return 0;
}

static uint32_t sys_consumer_run(void *ctx, uint64_t consumer)
{
    (void)ctx;
    TRACEHANDLE h = (TRACEHANDLE)consumer;
    return ProcessTrace(&h, 1, NULL, NULL);
}

static void sys_consumer_close(void *ctx, uint64_t consumer)
{
    (void)ctx;
    CloseTrace((TRACEHANDLE)consumer);
}

/* ------------------------------------------------------------ clock, machine */

static uint64_t sys_qpc(void *ctx)
{
    (void)ctx;
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return (uint64_t)v.QuadPart;
}

static uint64_t sys_qpc_freq(void *ctx)
{
    (void)ctx;
    LARGE_INTEGER v;
    QueryPerformanceFrequency(&v);
    return (uint64_t)v.QuadPart;
}

static uint64_t sys_wall_ns(void *ctx) { (void)ctx; return os_wall_ns(); }
static uint64_t sys_mono_ns(void *ctx) { (void)ctx; return os_mono_ns(); }
static uint32_t sys_ncpu(void *ctx) { (void)ctx; return GetActiveProcessorCount(ALL_PROCESSOR_GROUPS); }
static uint32_t sys_self_pid(void *ctx) { (void)ctx; return GetCurrentProcessId(); }
static void     sys_sleep_ms(void *ctx, uint32_t ms) { (void)ctx; Sleep(ms); }

/* Alive unless it is known to be gone: a process we may not open exists. */
static bool sys_pid_alive(void *ctx, uint32_t pid)
{
    (void)ctx;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!h) {
        h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!h) return GetLastError() != ERROR_INVALID_PARAMETER;
        DWORD code = 0;
        bool alive = !GetExitCodeProcess(h, &code) || code == STILL_ACTIVE;
        CloseHandle(h);
        return alive;
    }
    bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return alive;
}

static uint32_t sys_devices(void *ctx, EtwDeviceMap *out)
{
    (void)ctx;
    memset(out, 0, sizeof *out);
    for (wchar_t d = L'A'; d <= L'Z'; d++) {
        wchar_t drive[3] = { d, L':', 0 };
        wchar_t target[ETW_DEVICE_NT_MAX * 2];
        if (!QueryDosDeviceW(drive, target, (DWORD)(sizeof target / sizeof target[0]))) continue;
        char nt[ETW_DEVICE_NT_MAX];
        int n = WideCharToMultiByte(CP_UTF8, 0, target, -1, nt, (int)sizeof nt, NULL, NULL);
        if (n <= 1) continue;
        uint32_t i = out->n++;
        memcpy(out->dev[i].nt, nt, (size_t)n);
        out->dev[i].nt_len = (uint32_t)(n - 1);
        out->dev[i].dos[0] = (char)d;
        out->dev[i].dos[1] = ':';
        out->dev[i].dos_len = 2;
    }
    return 0;
}

/* ------------------------------------------------------------ guard */

/* The session and the interval outlive the helper: a helper that dies with
 * them set would leave the machine tracing at our rate. While armed, a console
 * close, logoff or shutdown, an unhandled exception and exit() stop the
 * session and put the interval back, once. Ctrl-C and Ctrl-Break are the
 * helper's: it stops the capture normally. TerminateProcess cannot be
 * caught: the next start stops the dead helper's session (stale rule), but
 * the interval stays at our rate until a reboot or a manual reset (nothing
 * records the old value once the helper is gone; a later capture restores
 * only what it read, which is our rate).
 * The state is copied into one of two slots and published by pointer, so a
 * handler on another thread reads a whole copy. */
static EtwGuardState    g_guard_copy[2];
static EtwGuardState *volatile g_guard_state;
static volatile LONG    g_guard_armed;
static LPTOP_LEVEL_EXCEPTION_FILTER g_prev_filter;

static void guard_restore(void)
{
    if (InterlockedExchange(&g_guard_armed, 0) == 0) return;
    const EtwGuardState *st = g_guard_state;
    if (!st) return;
    if (st->session[0]) {
        static Props sp;
        props_init(&sp);
        wchar_t w[ETW_SESSION_NAME_MAX];
        if (to_wide(st->session, w, ETW_SESSION_NAME_MAX)) ControlTraceW(0, w, &sp.p, EVENT_TRACE_CONTROL_STOP);
    }
    if (st->interval_changed) sys_interval_set(NULL, st->old_interval);
}

static BOOL WINAPI on_console(DWORD type)
{
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) return FALSE; /* the helper's */
    guard_restore(); /* close, logoff, shutdown: the process ends after this */
    return FALSE;
}

static LONG WINAPI on_crash(EXCEPTION_POINTERS *info)
{
    guard_restore();
    return g_prev_filter ? g_prev_filter(info) : EXCEPTION_CONTINUE_SEARCH;
}

static void sys_guard(void *ctx, const EtwGuardState *state)
{
    (void)ctx;
    static bool installed;
    static uint32_t next;
    if (!state) {
        InterlockedExchange(&g_guard_armed, 0);
        return;
    }
    if (!installed) {
        installed = true;
        SetConsoleCtrlHandler(on_console, TRUE);
        g_prev_filter = SetUnhandledExceptionFilter(on_crash);
        atexit(guard_restore);
    }
    EtwGuardState *slot = &g_guard_copy[next++ & 1];
    *slot = *state;
    slot->session[ETW_SESSION_NAME_MAX - 1] = 0;
    g_guard_state = slot;
    MemoryBarrier();
    InterlockedExchange(&g_guard_armed, 1);
}

/* ------------------------------------------------------------ update (pause) */

/* The session's own properties (QUERY by name), only EnableFlags changed, sent
 * back with UPDATE: a zeroed EVENT_TRACE_PROPERTIES would ask for buffers of
 * size 0 and a FlushTimer of our choosing. */
static uint32_t sys_update_flags(void *ctx, const char *name, uint32_t enable_flags)
{
    (void)ctx;
    static Props sp;
    props_init(&sp);
    wchar_t w[ETW_SESSION_NAME_MAX];
    if (!to_wide(name, w, ETW_SESSION_NAME_MAX)) return ERROR_INVALID_PARAMETER;
    ULONG e = ControlTraceW(0, w, &sp.p, EVENT_TRACE_CONTROL_QUERY);
    if (e != ERROR_SUCCESS) return e;
    /* Buffers and FlushTimer as queried; the mode and the log file as the
     * call seen to work: a non-zero LogFileNameOffset asks UPDATE to
     * switch log files, and mode bits the kernel added may be refused. */
    sp.p.LogFileNameOffset = 0;
    sp.p.LogFileMode = EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_SYSTEM_LOGGER_MODE;
    sp.p.EnableFlags = enable_flags;
    return ControlTraceW(0, w, &sp.p, EVENT_TRACE_CONTROL_UPDATE);
}

/* ------------------------------------------------------------ the table */


static const EtwSys g_sys = {
    NULL,
    sys_start,
    sys_stop,
    sys_query,
    sys_list_sessions,
    sys_set_stacks,
    sys_get_groups,
    sys_set_groups,
    sys_interval_get,
    sys_interval_set,
    sys_consumer_open,
    sys_consumer_run,
    sys_consumer_close,
    sys_qpc,
    sys_qpc_freq,
    sys_wall_ns,
    sys_mono_ns,
    sys_ncpu,
    sys_self_pid,
    sys_pid_alive,
    sys_sleep_ms,
    sys_devices,
    sys_guard,
    sys_update_flags,
};

const EtwSys *etw_sys_win32(void)
{
    return &g_sys;
}
