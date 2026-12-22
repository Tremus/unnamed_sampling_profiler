/*
 * etw_spike.c - throwaway spike: what does an ETW system logger session give us
 * on this Windows build? Samples, context switches, wake-ups, stacks, images,
 * the profile rate we really get, event order across CPUs and event loss.
 * The Windows counterpart of kperf_spike.c.
 *
 * Build:  cmake --build build --target etw_spike   (clang-cl, Ninja; links advapi32, rpcrt4)
 * Run, from an elevated command prompt:
 *         build\etw_spike [-s seconds] [-r hz] [-W] [-P] [-o file] [-- <program> [args...]]
 *
 *   -s  capture duration in seconds (default 5); also ends when the program exits
 *   -r  profile rate in Hz (default 1000), set machine-wide as an interval in 100 ns units
 *       and read back; the old interval is put back on exit, Ctrl-C, console close or a crash
 *   -W  no stack walks on CSwitch (SampledProfile keeps its stacks)
 *   -P  EVENT_TRACE_NO_PER_PROCESSOR_BUFFERING: one buffer for all CPUs
 *   -o  write every event record the consumer receives, unfiltered, to <file>
 *   --  launch <program> suspended (plain CreateProcess, so elevated like this tool) once
 *       events flow, then resume it. Without it the capture is system-wide for -s seconds.
 *
 * -o file format (all integers little-endian, x64):
 *   offset size field
 *        0    8 magic         "ETWRAWS1" (bytes 45 54 57 52 41 57 53 31)
 *        8    4 version       1
 *       12    4 header_size   64; frames start at this offset
 *       16    8 qpc_freq      QueryPerformanceFrequency; event TimeStamps are raw QPC ticks
 *       24    4 target_pid    launched program's pid, 0 when none
 *       28    4 requested_hz  from -r
 *       32    4 interval_old  profile interval before the run, 100 ns units
 *       36    4 interval_set  profile interval read back after setting it, 100 ns units
 *       40    4 enable_flags  EVENT_TRACE_PROPERTIES.EnableFlags of the session
 *       44    4 options       bit 0: CSwitch stacks on; bit 1: no per-processor buffering
 *       48    8 start_qpc     QPC just before StartTrace
 *       56    4 cpu_count     active processors, all groups
 *       60    4 reserved      0
 *       64    .  frames        one per event record, in delivery order, to end of file
 *   The header is written as a placeholder first and rewritten when the run ends; a file
 *   whose target_pid and interval_set are 0 after a launch was cut short.
 *
 *   frame (every part starts 8-aligned; frame_size is a multiple of 8):
 *        0    4 frame_size    bytes of the whole frame, this field included
 *        4    2 ext_count     extended data items that follow the fixed part
 *        6    2 user_len      EVENT_RECORD.UserDataLength
 *        8   80 EVENT_HEADER  as in evntcons.h (TimeStamp at +16 of it, raw QPC)
 *       88    4 ETW_BUFFER_CONTEXT  as in evntcons.h (ProcessorIndex u16, LoggerId u16)
 *       92    4 reserved      0
 *       96    .  ext_count items: u16 ExtType, u16 DataSize, u32 0, DataSize bytes, pad to 8
 *        .    .  user data, user_len bytes, pad to 8
 *
 * Kernel events arrive with the classic provider GUIDs (EVENT_HEADER_FLAG_CLASSIC_HEADER) and the
 * event type in EventDescriptor.Opcode. GUIDs and opcodes below are from the documented MOF classes
 * (learn.microsoft.com, "Thread_V2 class", "PerfInfo_SampledProfile", "StackWalk_Event",
 * "Image_Load", "Process_V2_TypeGroup1", "RT_LostEvent"). The spike only counts events; it decodes
 * no payload, so no payload layout is assumed here.
 */

#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <rpc.h>
#include <evntcons.h>
#include <evntrace.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define SESSION_NAME L"etw_spike"
#define MAX_CPUS     128 /* order matrix size; higher processor indexes share the last row */
#define TYPE_SLOTS   1024 /* power of two */
#define OUT_BUF_SIZE ((size_t)8 << 20)

typedef char check_event_header_size[sizeof(EVENT_HEADER) == 80 ? 1 : -1];
typedef char check_buffer_context_size[sizeof(ETW_BUFFER_CONTEXT) == 4 ? 1 : -1];

/* ---------------------------------------------------------------- GUIDs */

static const GUID g_guid_process    = { 0x3d6fa8d0, 0xfe05, 0x11d0, { 0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c } };
static const GUID g_guid_thread     = { 0x3d6fa8d1, 0xfe05, 0x11d0, { 0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c } };
static const GUID g_guid_image      = { 0x2cb15d1d, 0x5fc1, 0x11d2, { 0xab, 0xe1, 0x00, 0xa0, 0xc9, 0x11, 0xf5, 0x18 } };
static const GUID g_guid_perfinfo   = { 0xce1dbfb4, 0x137e, 0x4da6, { 0x87, 0xb0, 0x3f, 0x59, 0xaa, 0x10, 0x2c, 0xbc } };
static const GUID g_guid_stackwalk  = { 0xdef2fe46, 0x7bd6, 0x4b80, { 0xbd, 0x94, 0xf5, 0x7f, 0xe2, 0x0d, 0x0c, 0xe3 } };
static const GUID g_guid_eventtrace = { 0x68fdd900, 0x4a3e, 0x11d1, { 0x84, 0xf4, 0x00, 0x00, 0xf8, 0x04, 0x64, 0xe3 } };
static const GUID g_guid_rt_lost    = { 0x6a399ae0, 0x4bc6, 0x4de9, { 0x87, 0x0b, 0x36, 0x57, 0xf8, 0x94, 0x7e, 0x7e } };
static const GUID g_guid_sysconfig  = { 0x01853a65, 0x418f, 0x4f36, { 0xae, 0xfc, 0xdc, 0x0f, 0x1d, 0x2f, 0xd2, 0x35 } };

#define OP_PERFINFO_SAMPLED_PROFILE 46
#define OP_THREAD_CSWITCH           36

static bool guid_eq(const GUID *a, const GUID *b)
{
    return memcmp(a, b, sizeof *a) == 0;
}

static const char *event_name(const GUID *g, unsigned op)
{
    if (guid_eq(g, &g_guid_process)) {
        switch (op) {
        case 1: return "Process/Start";
        case 2: return "Process/End";
        case 3: return "Process/DCStart";
        case 4: return "Process/DCEnd";
        case 39: return "Process/Defunct";
        }
        return "Process/?";
    }
    if (guid_eq(g, &g_guid_thread)) {
        switch (op) {
        case 1: return "Thread/Start";
        case 2: return "Thread/End";
        case 3: return "Thread/DCStart";
        case 4: return "Thread/DCEnd";
        case 36: return "Thread/CSwitch";
        case 50: return "Thread/ReadyThread";
        case 72: return "Thread/SetName";
        }
        return "Thread/?";
    }
    if (guid_eq(g, &g_guid_image)) {
        switch (op) {
        case 2: return "Image/UnLoad";
        case 3: return "Image/DCStart";
        case 4: return "Image/DCEnd";
        case 10: return "Image/Load";
        }
        return "Image/?";
    }
    if (guid_eq(g, &g_guid_perfinfo)) {
        switch (op) {
        case 46: return "PerfInfo/SampledProfile";
        case 50: return "PerfInfo/ISR-MSI";
        case 66: return "PerfInfo/ThreadedDPC";
        case 67: return "PerfInfo/ISR";
        case 68: return "PerfInfo/DPC";
        case 69: return "PerfInfo/TimerDPC";
        }
        return "PerfInfo/?";
    }
    if (guid_eq(g, &g_guid_stackwalk)) return op == 32 ? "StackWalk/Stack" : "StackWalk/?";
    if (guid_eq(g, &g_guid_eventtrace)) return op == 0 ? "EventTrace/Header" : "EventTrace/?";
    if (guid_eq(g, &g_guid_rt_lost)) {
        switch (op) {
        case 32: return "RT_LostEvent/Event";
        case 33: return "RT_LostEvent/Buffer";
        case 34: return "RT_LostEvent/Metadata";
        }
        return "RT_LostEvent/?";
    }
    if (guid_eq(g, &g_guid_sysconfig)) return "SystemConfig/?";
    return NULL;
}

/* ------------------------------------------------------ consumer state */

/* Written by the consumer thread only. The main thread reads the totals for its
 * progress line while it runs (racy but whole 64-bit reads on x64) and the rest
 * after the thread has ended. */
typedef struct {
    GUID     guid;
    uint8_t  opcode;
    uint8_t  version;
    bool     used;
    uint64_t count;
} TypeCount;

typedef struct {
    uint64_t count;
    uint64_t max_back; /* QPC ticks */
} OrderPair;

static TypeCount g_types[TYPE_SLOTS];
static int       g_type_overflow;
static OrderPair g_pairs[MAX_CPUS][MAX_CPUS];  /* [cpu of previous event][cpu of this one] */
static uint64_t  g_cpu_last[MAX_CPUS];
static uint64_t  g_cpu_events[MAX_CPUS];
static uint64_t  g_cpu_back[MAX_CPUS];          /* steps back within one CPU's own events */
static uint64_t  g_cpu_max_back[MAX_CPUS];

static volatile LONG64 g_events;
static uint64_t g_prev_ts, g_max_ts, g_min_ts = UINT64_MAX;
static unsigned g_prev_cpu;
static uint64_t g_out_of_order;   /* earlier than the event delivered just before */
static uint64_t g_behind_max;     /* earlier than the latest timestamp delivered so far */
static uint64_t g_max_behind;     /* the reorder window this delivery order would need, ticks */
static uint64_t g_zero_ts;
static uint64_t g_cpu_clamped;
static uint64_t g_rt_lost[3];     /* RT_LostEvent opcodes 32, 33, 34 */

static HANDLE   g_out = INVALID_HANDLE_VALUE;
static uint8_t *g_out_buf;
static size_t   g_out_used;
static uint64_t g_out_frames, g_out_bytes;
static bool     g_out_failed;

static HANDLE g_first_event; /* signalled by the first record the consumer sees */

static void out_flush(void)
{
    if (g_out == INVALID_HANDLE_VALUE || g_out_failed || g_out_used == 0) {
        g_out_used = 0;
        return;
    }
    DWORD written = 0;
    if (!WriteFile(g_out, g_out_buf, (DWORD)g_out_used, &written, NULL) || written != g_out_used) {
        fprintf(stderr, "writing the record file failed (error %lu)\n", GetLastError());
        g_out_failed = true;
    }
    g_out_bytes += g_out_used;
    g_out_used = 0;
}

static uint8_t *out_reserve(size_t size)
{
    if (size > OUT_BUF_SIZE) return NULL;
    if (g_out_used + size > OUT_BUF_SIZE) out_flush();
    uint8_t *p = g_out_buf + g_out_used;
    g_out_used += size;
    return p;
}

#define PAD8(n) (((n) + 7) & ~(size_t)7)

static void write_frame(const EVENT_RECORD *ev)
{
    size_t size = 96 + PAD8(ev->UserDataLength);
    for (USHORT i = 0; i < ev->ExtendedDataCount; i++) size += 8 + PAD8(ev->ExtendedData[i].DataSize);
    uint8_t *p = out_reserve(size);
    if (!p) {
        g_out_failed = true;
        return;
    }
    memset(p, 0, size);
    uint32_t frame_size = (uint32_t)size;
    uint16_t ext_count = ev->ExtendedDataCount, user_len = ev->UserDataLength;
    memcpy(p + 0, &frame_size, 4);
    memcpy(p + 4, &ext_count, 2);
    memcpy(p + 6, &user_len, 2);
    memcpy(p + 8, &ev->EventHeader, 80);
    memcpy(p + 88, &ev->BufferContext, 4);
    size_t at = 96;
    for (USHORT i = 0; i < ev->ExtendedDataCount; i++) {
        const EVENT_HEADER_EXTENDED_DATA_ITEM *x = &ev->ExtendedData[i];
        uint16_t type = x->ExtType, len = x->DataSize;
        memcpy(p + at, &type, 2);
        memcpy(p + at + 2, &len, 2);
        memcpy(p + at + 8, (const void *)(uintptr_t)x->DataPtr, len);
        at += 8 + PAD8(len);
    }
    if (user_len) memcpy(p + at, ev->UserData, user_len);
    g_out_frames++;
}

static void count_type(const EVENT_RECORD *ev)
{
    const GUID *g = &ev->EventHeader.ProviderId;
    uint8_t op = ev->EventHeader.EventDescriptor.Opcode, ver = ev->EventHeader.EventDescriptor.Version;
    uint32_t h = (g->Data1 ^ (uint32_t)op * 0x9e3779b1u ^ (uint32_t)ver << 8) * 2654435761u;
    for (unsigned i = 0; i < TYPE_SLOTS; i++) {
        TypeCount *t = &g_types[(h + i) & (TYPE_SLOTS - 1)];
        if (!t->used) {
            *t = (TypeCount){ *g, op, ver, true, 0 };
        } else if (t->opcode != op || t->version != ver || !guid_eq(&t->guid, g)) {
            continue;
        }
        t->count++;
        return;
    }
    g_type_overflow++;
}

static void check_order(const EVENT_RECORD *ev)
{
    uint64_t ts = (uint64_t)ev->EventHeader.TimeStamp.QuadPart;
    if (ts == 0) {
        g_zero_ts++;
        return;
    }
    unsigned cpu = (ev->EventHeader.Flags & EVENT_HEADER_FLAG_PROCESSOR_INDEX) ? ev->BufferContext.ProcessorIndex
                                                                               : ev->BufferContext.ProcessorNumber;
    if (cpu >= MAX_CPUS) {
        cpu = MAX_CPUS - 1;
        g_cpu_clamped++;
    }
    if (ts < g_min_ts) g_min_ts = ts;
    if (g_prev_ts && ts < g_prev_ts) {
        OrderPair *p = &g_pairs[g_prev_cpu][cpu];
        p->count++;
        if (g_prev_ts - ts > p->max_back) p->max_back = g_prev_ts - ts;
        g_out_of_order++;
    }
    if (ts < g_max_ts) {
        g_behind_max++;
        if (g_max_ts - ts > g_max_behind) g_max_behind = g_max_ts - ts;
    } else {
        g_max_ts = ts;
    }
    if (g_cpu_last[cpu] && ts < g_cpu_last[cpu]) {
        g_cpu_back[cpu]++;
        if (g_cpu_last[cpu] - ts > g_cpu_max_back[cpu]) g_cpu_max_back[cpu] = g_cpu_last[cpu] - ts;
    }
    g_cpu_last[cpu] = ts;
    g_cpu_events[cpu]++;
    g_prev_ts = ts;
    g_prev_cpu = cpu;
}

static VOID WINAPI on_event(PEVENT_RECORD ev)
{
    if (g_events == 0) SetEvent(g_first_event);
    g_events++;
    count_type(ev);
    check_order(ev);
    if (guid_eq(&ev->EventHeader.ProviderId, &g_guid_rt_lost)) {
        unsigned op = ev->EventHeader.EventDescriptor.Opcode;
        if (op >= 32 && op <= 34) g_rt_lost[op - 32]++;
    }
    if (g_out != INVALID_HANDLE_VALUE) write_frame(ev);
}

static ULONG g_process_trace_status;

static DWORD WINAPI consumer_main(LPVOID arg)
{
    TRACEHANDLE h = *(TRACEHANDLE *)arg;
    g_process_trace_status = ProcessTrace(&h, 1, NULL, NULL);
    return 0;
}

/* ------------------------------------------------ session and interval */

typedef struct {
    EVENT_TRACE_PROPERTIES p;
    wchar_t                name[64];
} SessionProps;

static void props_init(SessionProps *sp)
{
    memset(sp, 0, sizeof *sp);
    sp->p.Wnode.BufferSize = sizeof *sp;
    sp->p.LoggerNameOffset = offsetof(SessionProps, name);
}

/* The profile interval is machine-wide; it is set and queried with session handle 0
 * (as PerfView and xperf -setprofint do) and needs SeSystemProfilePrivilege. */
static ULONG interval_query(ULONG *interval)
{
    TRACE_PROFILE_INTERVAL tpi = { 0 }; /* Source 0: the timer */
    ULONG got = 0;
    ULONG err = TraceQueryInformation(0, TraceSampledProfileIntervalInfo, &tpi, sizeof tpi, &got);
    if (err == ERROR_SUCCESS) *interval = tpi.Interval;
    return err;
}

static ULONG interval_set(ULONG interval)
{
    TRACE_PROFILE_INTERVAL tpi = { 0, interval };
    return TraceSetInformation(0, TraceSampledProfileIntervalInfo, &tpi, sizeof tpi);
}

/* Undone at most once, from whichever of main, the console handler or the crash
 * filter gets there first. */
static ULONG         g_old_interval;
static volatile LONG g_interval_changed;
static volatile LONG g_session_running;

static void restore_interval(void)
{
    if (InterlockedExchange(&g_interval_changed, 0) == 0) return;
    ULONG err = interval_set(g_old_interval);
    if (err != ERROR_SUCCESS)
        fprintf(stderr, "restoring the profile interval to %lu failed (error %lu): set it back by hand\n",
                g_old_interval, err);
}

/* Fills *sp with the session's final counters. False when it was not running. */
static bool stop_session(SessionProps *sp)
{
    if (InterlockedExchange(&g_session_running, 0) == 0) return false;
    props_init(sp);
    ULONG err = ControlTraceW(0, SESSION_NAME, &sp->p, EVENT_TRACE_CONTROL_STOP);
    if (err != ERROR_SUCCESS) fprintf(stderr, "stopping the session failed (error %lu)\n", err);
    return err == ERROR_SUCCESS;
}

static volatile LONG g_stop;

static void emergency_cleanup(void)
{
    static SessionProps sp;
    stop_session(&sp);
    restore_interval();
}

static BOOL WINAPI on_console(DWORD type)
{
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        g_stop = 1;
        return TRUE;
    }
    /* Close, logoff, shutdown: the process ends when this returns. */
    emergency_cleanup();
    return FALSE;
}

static LONG WINAPI on_crash(EXCEPTION_POINTERS *info)
{
    (void)info;
    emergency_cleanup();
    return EXCEPTION_CONTINUE_SEARCH;
}

static bool is_elevated(void)
{
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION e = { 0 };
    DWORD n = 0;
    BOOL ok = GetTokenInformation(token, TokenElevation, &e, sizeof e, &n);
    CloseHandle(token);
    return ok && e.TokenIsElevated;
}

static bool enable_privilege(const wchar_t *name)
{
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return false;
    TOKEN_PRIVILEGES tp;
    memset(&tp, 0, sizeof tp);
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    bool ok = LookupPrivilegeValueW(NULL, name, &tp.Privileges[0].Luid) &&
              AdjustTokenPrivileges(token, FALSE, &tp, sizeof tp, NULL, NULL) &&
              GetLastError() == ERROR_SUCCESS; /* not ERROR_NOT_ALL_ASSIGNED */
    CloseHandle(token);
    return ok;
}

/* ------------------------------------------------------------- launch */

/* Appends one argument quoted by the MSVCRT rules (CommandLineToArgvW gives it back). */
static bool append_arg(wchar_t *dst, size_t cap, size_t *len, const wchar_t *arg)
{
    size_t n = *len;
#define PUT(c)                       \
    do {                             \
        if (n + 1 >= cap) return false; \
        dst[n++] = (c);              \
    } while (0)
    if (n) PUT(L' ');
    if (arg[0] && !wcspbrk(arg, L" \t\n\v\"")) {
        for (const wchar_t *s = arg; *s; s++) PUT(*s);
    } else {
        PUT(L'"');
        for (const wchar_t *s = arg;; s++) {
            size_t slashes = 0;
            while (*s == L'\\') {
                slashes++;
                s++;
            }
            if (*s == 0) {
                for (size_t i = 0; i < slashes * 2; i++) PUT(L'\\');
                break;
            }
            if (*s == L'"') {
                for (size_t i = 0; i < slashes * 2 + 1; i++) PUT(L'\\');
            } else {
                for (size_t i = 0; i < slashes; i++) PUT(L'\\');
            }
            PUT(*s);
        }
        PUT(L'"');
    }
#undef PUT
    dst[n] = 0;
    *len = n;
    return true;
}

/* --------------------------------------------------------------- report */

static int cmp_type_desc(const void *a, const void *b)
{
    const TypeCount *x = *(const TypeCount *const *)a, *y = *(const TypeCount *const *)b;
    return x->count < y->count ? 1 : x->count > y->count ? -1 : 0;
}

typedef struct {
    unsigned  from, to;
    OrderPair p;
} PairRow;

static int cmp_pair_desc(const void *a, const void *b)
{
    const PairRow *x = a, *y = b;
    return x->p.count < y->p.count ? 1 : x->p.count > y->p.count ? -1 : 0;
}

static void report(double seconds, double qpc_to_us, unsigned cpu_count, const SessionProps *final, bool have_final,
                   const SessionProps *polled)
{
    uint64_t total = (uint64_t)g_events;
    printf("\n== events ==\n");
    printf("%llu events in %.2f s (%.0f/s)", (unsigned long long)total, seconds, total / seconds);
    if (g_max_ts > g_min_ts)
        printf("; their timestamps span %.2f s (%.0f/s)", (g_max_ts - g_min_ts) * qpc_to_us / 1e6,
               total / ((g_max_ts - g_min_ts) * qpc_to_us / 1e6));
    printf("\n");

    static TypeCount *order[TYPE_SLOTS];
    int n = 0;
    for (int i = 0; i < TYPE_SLOTS; i++)
        if (g_types[i].used) order[n++] = &g_types[i];
    qsort(order, (size_t)n, sizeof *order, cmp_type_desc);
    printf("%12s %10s  %-26s %6s %3s  %s\n", "count", "per s", "event", "opcode", "ver", "provider");
    for (int i = 0; i < n; i++) {
        const TypeCount *t = order[i];
        const char *name = event_name(&t->guid, t->opcode);
        const GUID *g = &t->guid;
        printf("%12llu %10.0f  %-26s %6u %3u  {%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}\n",
               (unsigned long long)t->count, t->count / seconds, name ? name : "?", t->opcode, t->version,
               g->Data1, g->Data2, g->Data3, g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4],
               g->Data4[5], g->Data4[6], g->Data4[7]);
    }
    if (g_type_overflow) printf("event types past the table: %d events uncounted by type\n", g_type_overflow);

    printf("\n== delivery order (raw QPC timestamps; %.4f us per tick) ==\n", qpc_to_us);
    printf("earlier than the event delivered just before: %llu (%.3f%%)\n", (unsigned long long)g_out_of_order,
           total ? 100.0 * g_out_of_order / total : 0.0);
    printf("earlier than the latest delivered so far:     %llu, largest step back %.1f us"
           " (the reorder window this delivery needs)\n",
           (unsigned long long)g_behind_max, g_max_behind * qpc_to_us);
    if (g_zero_ts) printf("events with timestamp 0 (left out of the order checks): %llu\n", (unsigned long long)g_zero_ts);
    if (g_cpu_clamped)
        printf("events from processor index >= %d (counted as %d): %llu\n", MAX_CPUS, MAX_CPUS - 1,
               (unsigned long long)g_cpu_clamped);

    bool any_self = false;
    for (unsigned c = 0; c < MAX_CPUS; c++) any_self |= g_cpu_back[c] != 0;
    if (any_self) {
        printf("steps back within one CPU's own events:\n");
        for (unsigned c = 0; c < MAX_CPUS; c++)
            if (g_cpu_back[c])
                printf("  cpu %3u: %llu of %llu, largest %.1f us\n", c, (unsigned long long)g_cpu_back[c],
                       (unsigned long long)g_cpu_events[c], g_cpu_max_back[c] * qpc_to_us);
    } else {
        printf("each CPU's own events arrive in timestamp order\n");
    }

    static PairRow rows[MAX_CPUS * MAX_CPUS];
    size_t rn = 0;
    for (unsigned a = 0; a < MAX_CPUS; a++)
        for (unsigned b = 0; b < MAX_CPUS; b++)
            if (g_pairs[a][b].count) rows[rn++] = (PairRow){ a, b, g_pairs[a][b] };
    qsort(rows, rn, sizeof *rows, cmp_pair_desc);
    if (rn) {
        printf("steps back by CPU pair (previous event's CPU -> this event's CPU), %zu pairs, top 24:\n", rn);
        printf("  %5s %5s %10s %14s\n", "from", "to", "count", "largest us");
        for (size_t i = 0; i < rn && i < 24; i++)
            printf("  %5u %5u %10llu %14.1f\n", rows[i].from, rows[i].to, (unsigned long long)rows[i].p.count,
                   rows[i].p.max_back * qpc_to_us);
    }
    (void)cpu_count;

    printf("\n== lost events ==\n");
    printf("RT_LostEvent records: events %llu, buffers %llu, metadata %llu\n", (unsigned long long)g_rt_lost[0],
           (unsigned long long)g_rt_lost[1], (unsigned long long)g_rt_lost[2]);
    const SessionProps *s = have_final ? final : polled;
    printf("session counters (%s): EventsLost %lu, RealTimeBuffersLost %lu, LogBuffersLost %lu, "
           "BuffersWritten %lu, NumberOfBuffers %lu, FreeBuffers %lu\n",
           have_final ? "at stop" : "last poll", s->p.EventsLost, s->p.RealTimeBuffersLost, s->p.LogBuffersLost,
           s->p.BuffersWritten, s->p.NumberOfBuffers, s->p.FreeBuffers);
}

/* ----------------------------------------------------------------- main */

static void usage(void)
{
    fprintf(stderr, "usage: etw_spike [-s seconds] [-r hz] [-W] [-P] [-o file] [-- <program> [args...]]\n"
                    "       (from an elevated command prompt)\n");
    exit(2);
}

static void write_header(uint64_t qpc_freq, uint32_t pid, uint32_t hz, uint32_t old_iv, uint32_t set_iv,
                         uint32_t enable_flags, uint32_t options, uint64_t start_qpc, uint32_t cpus)
{
    uint8_t hdr[64] = { 'E', 'T', 'W', 'R', 'A', 'W', 'S', '1' };
    uint32_t version = 1, size = sizeof hdr;
    memcpy(hdr + 8, &version, 4);
    memcpy(hdr + 12, &size, 4);
    memcpy(hdr + 16, &qpc_freq, 8);
    memcpy(hdr + 24, &pid, 4);
    memcpy(hdr + 28, &hz, 4);
    memcpy(hdr + 32, &old_iv, 4);
    memcpy(hdr + 36, &set_iv, 4);
    memcpy(hdr + 40, &enable_flags, 4);
    memcpy(hdr + 44, &options, 4);
    memcpy(hdr + 48, &start_qpc, 8);
    memcpy(hdr + 56, &cpus, 4);
    LARGE_INTEGER zero = { 0 };
    DWORD written = 0;
    if (!SetFilePointerEx(g_out, zero, NULL, FILE_BEGIN) || !WriteFile(g_out, hdr, sizeof hdr, &written, NULL) ||
        written != sizeof hdr) {
        fprintf(stderr, "writing the record file header failed (error %lu)\n", GetLastError());
        g_out_failed = true;
    }
}

int wmain(int argc, wchar_t **argv)
{
    double seconds = 5;
    unsigned hz = 1000;
    bool cswitch_stacks = true, one_buffer = false;
    const wchar_t *out_path = NULL;
    int target_arg = 0;
    for (int i = 1; i < argc; i++) {
        const wchar_t *a = argv[i];
        if (wcscmp(a, L"--") == 0) {
            if (i + 1 >= argc) usage();
            target_arg = i + 1;
            break;
        }
        if (wcscmp(a, L"-s") == 0 && i + 1 < argc) seconds = wcstod(argv[++i], NULL);
        else if (wcscmp(a, L"-r") == 0 && i + 1 < argc) hz = (unsigned)wcstoul(argv[++i], NULL, 10);
        else if (wcscmp(a, L"-o") == 0 && i + 1 < argc) out_path = argv[++i];
        else if (wcscmp(a, L"-W") == 0) cswitch_stacks = false;
        else if (wcscmp(a, L"-P") == 0) one_buffer = true;
        else usage();
    }
    if (seconds <= 0 || hz == 0) usage();

    if (!is_elevated()) {
        fprintf(stderr, "etw_spike needs administrator: ETW system logger sessions and the machine-wide profile "
                        "interval are admin only. Run it from an elevated command prompt.\n");
        return 1;
    }
    if (!enable_privilege(L"SeSystemProfilePrivilege")) {
        fprintf(stderr, "could not enable SeSystemProfilePrivilege (error %lu)\n", GetLastError());
        return 1;
    }

    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    double qpc_to_us = 1e6 / (double)freq.QuadPart;
    unsigned cpu_count = (unsigned)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);

    /* Rate first: a failure here leaves nothing to undo. */
    ULONG err = interval_query(&g_old_interval);
    if (err != ERROR_SUCCESS) {
        fprintf(stderr, "reading the profile interval failed (error %lu)\n", err);
        return 1;
    }
    SetConsoleCtrlHandler(on_console, TRUE);
    SetUnhandledExceptionFilter(on_crash);

    ULONG want = (ULONG)((10000000ull + hz / 2) / hz);
    if (want == 0) want = 1;
    InterlockedExchange(&g_interval_changed, 1);
    err = interval_set(want);
    ULONG got_interval = 0;
    ULONG qerr = interval_query(&got_interval);
    printf("profile interval: was %lu (%.1f Hz); asked %lu (%u Hz)%s; reads back %lu (%.1f Hz)\n", g_old_interval,
           g_old_interval ? 1e7 / g_old_interval : 0.0, want, hz,
           err == ERROR_SUCCESS ? "" : " -> refused", qerr == ERROR_SUCCESS ? got_interval : 0,
           qerr == ERROR_SUCCESS && got_interval ? 1e7 / got_interval : 0.0);
    if (err != ERROR_SUCCESS) fprintf(stderr, "setting the profile interval failed (error %lu)\n", err);

    int status = 1;
    TRACEHANDLE session = 0, consumer = INVALID_PROCESSTRACE_HANDLE;
    HANDLE consumer_thread = NULL;
    PROCESS_INFORMATION pi = { 0 };
    bool launched = false, exited = false, have_final = false;
    SessionProps final_props, polled;
    props_init(&final_props);
    props_init(&polled);
    LARGE_INTEGER start_qpc = { 0 }, stop_qpc = { 0 };
    const char *why = "time up";
    g_first_event = CreateEventW(NULL, TRUE, FALSE, NULL);

    ULONG enable_flags = EVENT_TRACE_FLAG_PROCESS | EVENT_TRACE_FLAG_THREAD | EVENT_TRACE_FLAG_IMAGE_LOAD |
                         EVENT_TRACE_FLAG_PROFILE | EVENT_TRACE_FLAG_CSWITCH | EVENT_TRACE_FLAG_DISPATCHER |
                         EVENT_TRACE_FLAG_DPC | EVENT_TRACE_FLAG_INTERRUPT;
    uint32_t options = (cswitch_stacks ? 1u : 0u) | (one_buffer ? 2u : 0u);

    if (out_path) {
        g_out = CreateFileW(out_path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        g_out_buf = malloc(OUT_BUF_SIZE);
        if (g_out == INVALID_HANDLE_VALUE || !g_out_buf) {
            fprintf(stderr, "%ls: cannot create (error %lu)\n", out_path, GetLastError());
            goto teardown;
        }
        write_header((uint64_t)freq.QuadPart, 0, hz, g_old_interval, 0, enable_flags, options, 0, cpu_count);
    }

    /* The session: system logger mode, QPC clock, kernel groups by EnableFlags. */
    SessionProps sp;
    for (int attempt = 0;; attempt++) {
        props_init(&sp);
        sp.p.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        sp.p.Wnode.ClientContext = 1; /* QPC */
        UuidCreate(&sp.p.Wnode.Guid);
        sp.p.LogFileMode = EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_SYSTEM_LOGGER_MODE |
                           (one_buffer ? EVENT_TRACE_NO_PER_PROCESSOR_BUFFERING : 0);
        sp.p.EnableFlags = enable_flags;
        sp.p.BufferSize = 1024; /* KB */
        sp.p.MinimumBuffers = 2 * cpu_count + 16;
        sp.p.MaximumBuffers = sp.p.MinimumBuffers + 256;
        sp.p.FlushTimer = 1; /* seconds */
        QueryPerformanceCounter(&start_qpc);
        err = StartTraceW(&session, SESSION_NAME, &sp.p);
        if (err == ERROR_ALREADY_EXISTS && attempt == 0) {
            printf("an %ls session already exists (an earlier run that did not stop): stopping it\n", SESSION_NAME);
            SessionProps old;
            props_init(&old);
            ControlTraceW(0, SESSION_NAME, &old.p, EVENT_TRACE_CONTROL_STOP);
            continue;
        }
        break;
    }
    if (err != ERROR_SUCCESS) {
        fprintf(stderr, "StartTrace failed (error %lu)%s\n", err,
                err == ERROR_NO_SYSTEM_RESOURCES ? ": no free system logger slot (8 at most)"
                : err == ERROR_ACCESS_DENIED     ? ": needs administrator"
                                                 : "");
        goto teardown;
    }
    InterlockedExchange(&g_session_running, 1);
    printf("session %ls: buffers %lu KB x %lu..%lu, flush every %lu s%s\n", SESSION_NAME, sp.p.BufferSize,
           sp.p.MinimumBuffers, sp.p.MaximumBuffers, sp.p.FlushTimer, one_buffer ? ", one buffer for all CPUs" : "");

    /* Stack walks; without caching or compression they come as plain StackWalk events. */
    CLASSIC_EVENT_ID stacks[2];
    memset(stacks, 0, sizeof stacks);
    stacks[0].EventGuid = g_guid_perfinfo;
    stacks[0].Type = OP_PERFINFO_SAMPLED_PROFILE;
    stacks[1].EventGuid = g_guid_thread;
    stacks[1].Type = OP_THREAD_CSWITCH;
    err = TraceSetInformation(session, TraceStackTracingInfo, stacks,
                              (ULONG)((cswitch_stacks ? 2 : 1) * sizeof stacks[0]));
    if (err != ERROR_SUCCESS) {
        fprintf(stderr, "TraceSetInformation(TraceStackTracingInfo) failed (error %lu)\n", err);
        goto teardown;
    }
    printf("stack walks on SampledProfile%s\n", cswitch_stacks ? " and CSwitch" : " only (-W)");

    EVENT_TRACE_LOGFILEW log;
    memset(&log, 0, sizeof log);
    log.LoggerName = (LPWSTR)SESSION_NAME;
    log.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD |
                           PROCESS_TRACE_MODE_RAW_TIMESTAMP;
    log.EventRecordCallback = on_event;
    consumer = OpenTraceW(&log);
    if (consumer == INVALID_PROCESSTRACE_HANDLE) {
        fprintf(stderr, "OpenTrace failed (error %lu)\n", GetLastError());
        goto teardown;
    }
    consumer_thread = CreateThread(NULL, 0, consumer_main, &consumer, 0, NULL);
    if (!consumer_thread) {
        fprintf(stderr, "CreateThread failed (error %lu)\n", GetLastError());
        goto teardown;
    }
    /* Launch only once events flow, so the target's own start is not lost to a consumer
     * that is not connected yet. */
    if (WaitForSingleObject(g_first_event, 5000) != WAIT_OBJECT_0)
        printf("no event within 5 s of starting the consumer: going on anyway\n");

    if (target_arg) {
        static wchar_t cmdline[32768];
        size_t len = 0;
        for (int i = target_arg; i < argc; i++) {
            if (!append_arg(cmdline, sizeof cmdline / sizeof cmdline[0], &len, argv[i])) {
                fprintf(stderr, "command line too long\n");
                goto teardown;
            }
        }
        STARTUPINFOW si;
        memset(&si, 0, sizeof si);
        si.cb = sizeof si;
        if (!CreateProcessW(NULL, cmdline, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &si, &pi)) {
            fprintf(stderr, "CreateProcess %ls failed (error %lu)\n", argv[target_arg], GetLastError());
            goto teardown;
        }
        launched = true;
        printf("target pid %lu, main thread %lu: resuming\n", pi.dwProcessId, pi.dwThreadId);
        ResumeThread(pi.hThread);
    }
    printf("tracing %.1f s%s\n", seconds, target_arg ? " or until the target exits" : ", system-wide");

    ULONGLONG t0 = GetTickCount64(), next_poll = t0 + 1000;
    for (;;) {
        DWORD wait = 100;
        if (launched) {
            if (WaitForSingleObject(pi.hProcess, wait) == WAIT_OBJECT_0) {
                exited = true;
                why = "target exited";
                break;
            }
        } else {
            Sleep(wait);
        }
        if (g_stop) {
            why = "interrupted";
            break;
        }
        ULONGLONG now = GetTickCount64();
        if (now - t0 >= (ULONGLONG)(seconds * 1000)) break;
        if (now >= next_poll) {
            props_init(&polled);
            ControlTraceW(session, NULL, &polled.p, EVENT_TRACE_CONTROL_QUERY);
            printf("  %5.1f s: %llu events, EventsLost %lu, RealTimeBuffersLost %lu\n", (now - t0) / 1000.0,
                   (unsigned long long)g_events, polled.p.EventsLost, polled.p.RealTimeBuffersLost);
            next_poll += 1000;
        }
    }
    status = 0;

teardown:
    have_final = stop_session(&final_props);
    QueryPerformanceCounter(&stop_qpc);
    if (consumer_thread) {
        /* ProcessTrace returns once the stopped session's last buffers are delivered. */
        if (WaitForSingleObject(consumer_thread, 15000) != WAIT_OBJECT_0) {
            fprintf(stderr, "consumer did not finish within 15 s of the stop: closing it\n");
            CloseTrace(consumer);
            WaitForSingleObject(consumer_thread, 5000);
            consumer = INVALID_PROCESSTRACE_HANDLE;
        }
        CloseHandle(consumer_thread);
        if (g_process_trace_status != ERROR_SUCCESS && g_process_trace_status != ERROR_CANCELLED)
            fprintf(stderr, "ProcessTrace returned error %lu\n", g_process_trace_status);
    }
    if (consumer != INVALID_PROCESSTRACE_HANDLE) CloseTrace(consumer);

    restore_interval();
    ULONG after = 0;
    if (interval_query(&after) == ERROR_SUCCESS)
        printf("profile interval restored: reads back %lu (was %lu before the run)%s\n", after, g_old_interval,
               after == g_old_interval ? "" : "  MISMATCH");

    if (launched) {
        if (!exited) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
        } else {
            DWORD code = 0;
            GetExitCodeProcess(pi.hProcess, &code);
            printf("target exit code %lu\n", code);
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }

    if (g_out != INVALID_HANDLE_VALUE) {
        out_flush();
        write_header((uint64_t)freq.QuadPart, launched ? pi.dwProcessId : 0, hz, g_old_interval, got_interval,
                     enable_flags, options, (uint64_t)start_qpc.QuadPart, cpu_count);
        CloseHandle(g_out);
        if (g_out_failed)
            fprintf(stderr, "%ls: record file is incomplete\n", out_path);
        else
            fprintf(stderr, "%ls: %llu records, %.1f MB\n", out_path, (unsigned long long)g_out_frames,
                    (g_out_bytes + 64) / 1048576.0);
    }
    if (status != 0) return status;

    double elapsed = (stop_qpc.QuadPart - start_qpc.QuadPart) * qpc_to_us / 1e6;
    printf("stopped after %.2f s: %s\n", elapsed, why);
    report(elapsed, qpc_to_us, cpu_count, &final_props, have_final, &polled);
    return g_out_failed ? 1 : 0;
}
