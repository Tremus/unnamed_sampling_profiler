/* profiler-helper --selftest on Windows: the native env of
 * selftest.h, and the workload it launches. The shape is
 * src/capture/macos/selftest_macos.c's.
 *
 * The workload is built in: the helper launches its own executable with
 * `--selftest-workload <mode> <ms>` (backend_native_selftest_workload,
 * dispatched by main before anything else; it refuses to run elevated). The
 * launch goes through the backend as every launch does, with
 * an unelevated explorer.exe of the same account as the parent, so the
 * workload runs at that process's integrity (Medium) with the user's token:
 * the elevated selftest has no GUI connection to take a parent from. The target gets a
 * console of its own with no window (win_proc_launch_held, CREATE_NO_WINDOW).
 *
 * Its functions sit in sections of their own (#pragma code_seg: .stsin,
 * .stsqrt, .stcb, .stwait), so the selftest knows each one's range exactly
 * from its own image: the target is the same file (same TimeDateStamp and
 * SizeOfImage, MODULE_ID_PE), so an address in the target maps by its offset
 * from the module's base. The wait leaves are ntdll's system call stubs
 * NtWaitForAlertByThreadId (SleepConditionVariableSRW) and NtDelayExecution
 * (Sleep), found with GetProcAddress in the helper itself: ntdll is mapped at
 * the same address in every process of a boot. The user part of a wait's
 * stack starts at the return address after the stub's syscall instruction.
 *
 * Workload modes (ms: how long it runs; a watchdog thread ends it after ms +
 * 20 s, so it never outlives a selftest that died):
 *   run    tools/spike/target_win.c's shape: main burns st_burn_sin 30 ms then
 *          st_burn_sqrt 10 ms; callback: st_process_block (1 ms of cos), wake
 *          the waiter, Sleep(4) with a 1 ms timer period (timeBeginPeriod, else
 *          Sleep wakes on the 15.6 ms tick); waiter: condition wait,
 *          st_handle_block
 *   flood  two threads hand a turn back and forth through condition
 *          variables as fast as they can: scheduler events and their stack
 *          walks to overflow small trace buffers
 * Each exits with the sum of its threads' context switches (read just before
 * the exit) as its exit code: the OS's count the selftest's "wait bound" and
 * "switch bound" compare with (selftest.h; reap reads it).
 *
 * Runs (selftest.c): 1 kHz; 10 kHz asked, 8192 Hz expected in effect
 * (interval 1221 is the floor, rate_top_hz); forced loss: the flood workload
 * with a 1 MB consumer ring, 64 KB ETW buffers and no extra buffers
 * (win_backend_set_buffers), reading stalled for 3 s after 500 ms, so ETW's
 * buffers overflow and the session counters rise: EVENT_LOST LOST_IN_KERNEL;
 * attach: the run workload started through a launch whose capture is stopped
 * at once, then attached by a second backend (it refuses nothing, has no
 * exec, so "refused" and "exec" are SKIP). The waker of a wake-up is the
 * thread running on the ReadyThread's CPU and the in-interrupt mark its Flag
 * bit 0: the "wake-ups" claim checks the first (the waiter
 * woken by the callback thread), "interrupts" the second (the callback woken
 * by its timer). */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_user.h"
#include "capture/backend.h"
#include "capture/proclist.h"
#include "capture/selftest.h"
#include "capture/windows/etw_session.h"
#include "capture/windows/etw_types.h"
#include "capture/windows/windows_backend.h"

#include <windows.h> /* after the project headers: winerror.h defines SEVERITY_ERROR, an events.h name */

#include <math.h>
#include <timeapi.h>

#define PARENT_NAME "explorer.exe"
#define STUB_BYTES  32u /* an x64 ntdll system call stub */
#define CSW_MIN     100u /* exit codes under this are failures, not counts */

/* ------------------------------------------------------------- workload */

static SRWLOCK            g_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_cond = CONDITION_VARIABLE_INIT;
static CONDITION_VARIABLE g_cond2 = CONDITION_VARIABLE_INIT;
static int                g_pending, g_turn;
static volatile double    g_sink;
static double             g_freq;

static double now_seconds(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / g_freq;
}

#pragma code_seg(".stsin")
static __declspec(noinline) void st_burn_sin(double seconds)
{
    double end = now_seconds() + seconds, x = 0;
    while (now_seconds() < end)
        for (int i = 0; i < 20000; i++) x += sin(i * 0.001);
    g_sink += x;
}

#pragma code_seg(".stsqrt")
static __declspec(noinline) void st_burn_sqrt(double seconds)
{
    double end = now_seconds() + seconds, x = 0;
    while (now_seconds() < end)
        for (int i = 0; i < 20000; i++) x += sqrt((double)i);
    g_sink += x;
}

#pragma code_seg(".stcb")
static __declspec(noinline) void st_process_block(void)
{
    double x = 0;
    double end = now_seconds() + 0.001;
    while (now_seconds() < end)
        for (int i = 0; i < 2000; i++) x += cos(i * 0.002);
    g_sink += x;
}

static DWORD WINAPI st_callback_thread(LPVOID arg)
{
    (void)arg;
    for (;;) {
        st_process_block();
        AcquireSRWLockExclusive(&g_lock);
        g_pending++;
        WakeConditionVariable(&g_cond);
        ReleaseSRWLockExclusive(&g_lock);
        Sleep(4);
    }
}

#pragma code_seg(".stwait")
static __declspec(noinline) void st_handle_block(void)
{
    double x = 0;
    for (int i = 0; i < 50000; i++) x += sqrt((double)i);
    g_sink += x;
}

static DWORD WINAPI st_waiter_thread(LPVOID arg)
{
    (void)arg;
    for (;;) {
        AcquireSRWLockExclusive(&g_lock);
        while (g_pending == 0) SleepConditionVariableSRW(&g_cond, &g_lock, INFINITE, 0);
        g_pending = 0;
        ReleaseSRWLockExclusive(&g_lock);
        st_handle_block();
    }
}
#pragma code_seg()

/* flood: side 0 runs when g_turn is 0, side 1 when it is 1 */
static void flood_side(int me)
{
    AcquireSRWLockExclusive(&g_lock);
    while (g_turn != me) SleepConditionVariableSRW(me ? &g_cond2 : &g_cond, &g_lock, INFINITE, 0);
    g_turn = !me;
    WakeConditionVariable(me ? &g_cond : &g_cond2);
    ReleaseSRWLockExclusive(&g_lock);
}

static DWORD WINAPI flood_thread(LPVOID arg)
{
    (void)arg;
    for (;;) flood_side(1);
}

static DWORD WINAPI watchdog_thread(LPVOID arg)
{
    Sleep((DWORD)(uintptr_t)arg);
    TerminateProcess(GetCurrentProcess(), 0); /* 0: no count */
    return 0;
}

/* NtQuerySystemInformation(SystemProcessInformation) records, x64. Layouts
 * from phnt's ntexapi.h (SYSTEM_PROCESS_INFORMATION, 0x100 bytes, its first
 * fields as in the SDK's winternl.h; then NumberOfThreads
 * SYSTEM_THREAD_INFORMATION of 0x50 bytes each). */
#define SPI_CLASS        5u
#define SPI_NEXT         0x00u /* ULONG NextEntryOffset */
#define SPI_NTHREADS     0x04u /* ULONG NumberOfThreads */
#define SPI_PID          0x50u /* HANDLE UniqueProcessId */
#define SPI_THREADS      0x100u
#define STI_SIZE         0x50u
#define STI_PID          0x28u /* CLIENT_ID.UniqueProcess */
#define STI_CSW          0x40u /* ULONG ContextSwitches */
#define STATUS_MISMATCH  ((LONG)0xC0000004L) /* STATUS_INFO_LENGTH_MISMATCH */

typedef LONG (NTAPI *StNtQsi)(ULONG, PVOID, ULONG, PULONG);

/* The context switches of this process's threads so far, 0 when they cannot
 * be read (then the bounds that need them are SKIP). */
static uint32_t own_context_switches(void)
{
#if defined(_M_X64) || defined(__x86_64__)
    StNtQsi qsi = (StNtQsi)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
    if (!qsi) return 0;
    ULONG cap = 1u << 20; /* the next try's size */
    uint64_t size = 0;    /* the bytes of buf that hold the answer */
    uint8_t *buf = NULL;
    LONG st = STATUS_MISMATCH;
    for (int tries = 0; tries < 6 && st == STATUS_MISMATCH; tries++) {
        free(buf);
        if (!(buf = malloc(cap))) return 0;
        ULONG need = 0;
        st = qsi(SPI_CLASS, buf, cap, &need);
        size = need && need <= cap ? need : cap; /* what was filled, never past the allocation */
        cap *= 2;
    }
    uint64_t sum = 0;
    bool found = false;
    if (st >= 0) {
        uintptr_t self = (uintptr_t)GetCurrentProcessId();
        for (uint64_t off = 0; off + SPI_THREADS <= size;) {
            const uint8_t *p = buf + off;
            uintptr_t pid;
            ULONG next, n;
            memcpy(&next, p + SPI_NEXT, 4);
            memcpy(&n, p + SPI_NTHREADS, 4);
            memcpy(&pid, p + SPI_PID, sizeof pid);
            if (pid == self && off + SPI_THREADS + (uint64_t)n * STI_SIZE <= size) {
                found = true;
                for (ULONG i = 0; i < n; i++) {
                    const uint8_t *t = p + SPI_THREADS + (size_t)i * STI_SIZE;
                    uintptr_t tpid;
                    ULONG csw;
                    memcpy(&tpid, t + STI_PID, sizeof tpid);
                    memcpy(&csw, t + STI_CSW, 4);
                    if (tpid != self) { found = false; break; } /* not the layout above */
                    sum += csw;
                }
                break;
            }
            if (!next || off + next >= size) break;
            off += next;
        }
    }
    free(buf);
    if (!found) return 0;
    if (sum < CSW_MIN) sum = CSW_MIN;   /* never read as a failure code */
    if (sum > 0x7fffffffu) sum = 0x7fffffffu;
    if (sum == STILL_ACTIVE) sum++;
    return (uint32_t)sum;
#else
    return 0;
#endif
}

int backend_native_selftest_workload(int argc, char **argv)
{
    if (argc != 2) return 2;
    char *end;
    long ms = strtol(argv[1], &end, 10);
    if (*end || ms < 1 || ms > 20000) return 2;
    OsUser me;
    if (os_user_current(&me) != OS_OK) return 2;
    uint32_t integrity = os_user_integrity(&me);
    os_user_release(&me);
    if (integrity >= 0x3000u) return 2; /* launched as the user only, never elevated */
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_freq = (double)f.QuadPart;
    HANDLE w = CreateThread(NULL, 0, watchdog_thread, (LPVOID)(uintptr_t)(ms + 20000), 0, NULL);
    if (!w) return 1;
    CloseHandle(w);
    double until = now_seconds() + (double)ms / 1e3;
    if (!strcmp(argv[0], "run")) {
        timeBeginPeriod(1);
        HANDLE a = CreateThread(NULL, 0, st_callback_thread, NULL, 0, NULL);
        HANDLE b = CreateThread(NULL, 0, st_waiter_thread, NULL, 0, NULL);
        if (!a || !b) return 1;
        while (now_seconds() < until) {
            st_burn_sin(0.03);
            st_burn_sqrt(0.01);
        }
        ExitProcess(own_context_switches());
    }
    if (!strcmp(argv[0], "flood")) {
        HANDLE a = CreateThread(NULL, 0, flood_thread, NULL, 0, NULL);
        if (!a) return 1;
        while (now_seconds() < until)
            for (int i = 0; i < 1000; i++) flood_side(0);
        ExitProcess(own_context_switches());
    }
    return 2;
}

/* ------------------------------------------------------------------ env */

typedef struct {
    OsUser      parent;      /* the launch parent: an unelevated explorer.exe of the user */
    bool        have_parent;
    char        self[1024];
    char        system[256];
    const char *argv[5];
    uint64_t    condwait, sleep; /* the wait leaves' stubs */
    HANDLE      target;      /* the run's target, opened by win_started */
    uint32_t    target_pid;
} WinEnv;

static StLeaf win_leaf(void *ctx, uint64_t addr)
{
    const WinEnv *w = ctx;
    if (w->condwait && addr >= w->condwait && addr - w->condwait < STUB_BYTES) return ST_LEAF_CONDWAIT;
    if (w->sleep && addr >= w->sleep && addr - w->sleep < STUB_BYTES) return ST_LEAF_SLEEP;
    return ST_LEAF_OTHER;
}

static Backend *win_create(void *ctx, StRun run, BackendStatus *status)
{
    (void)ctx;
    Backend *b = backend_create_native(status);
    if (!b) return NULL;
    win_backend_set_log(b, stdout); /* one stream, so a tee of stdout has everything */
    if (run == ST_RUN_LOST) win_backend_set_buffers(b, ETW_RING_BYTES_MIN, 64, 1);
    return b;
}

static bool win_workload(void *ctx, StRun run, LaunchSpec *spec, const char **why)
{
    WinEnv *w = ctx;
    const char *mode = "run", *ms = "2000";
    switch (run) {
    case ST_RUN_1K: break;
    case ST_RUN_10K: ms = "1000"; break;
    case ST_RUN_LOST: mode = "flood"; ms = "6000"; break; /* 500 read, 3000 stalled, 2500 read */
    case ST_RUN_ATTACH: ms = "8000"; break; /* the launching capture's stop takes up to a few seconds */
    default: return false;
    }
    if (!w->have_parent) {
        *why = "no unelevated " PARENT_NAME " of this user to launch from";
        return false;
    }
    w->argv[0] = w->self;
    w->argv[1] = "--selftest-workload";
    w->argv[2] = mode;
    w->argv[3] = ms;
    w->argv[4] = NULL;
    spec->path = w->self;
    spec->argv = w->argv;
    spec->envp = NULL;  /* the user's own environment */
    spec->cwd = NULL;   /* the user's profile directory */
    spec->user = &w->parent;
    return true;
}

/* The backend's count of on-CPU samples given up without a user stack
 * (EtwDecodeStats.lost_stacks_on_cpu); the decoder holds the target's only. */
static uint64_t win_lost_on_cpu(void *ctx, const Backend *b)
{
    (void)ctx;
    EtwDecodeStats st;
    win_backend_stats(b, &st);
    return st.lost_stacks_on_cpu;
}

static void win_start_error(void *ctx, const Backend *b, char *buf, size_t cap)
{
    (void)ctx;
    backend_native_start_error(b, buf, cap);
}

static void win_started(void *ctx, uint32_t pid)
{
    WinEnv *w = ctx;
    if (w->target) CloseHandle(w->target);
    w->target = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, pid);
    w->target_pid = w->target ? pid : 0;
    if (!w->target) printf("  note: could not open the target (pid %u, error %lu): no context switch count\n", pid,
                           GetLastError());
}

/* The target must be gone: wait up to 3 s, then end it. Its exit code is its
 * context switches (the workload's own count), 0 when it was ended or failed. */
static uint64_t win_reap(void *ctx, uint32_t pid)
{
    WinEnv *w = ctx;
    if (!w->target || w->target_pid != pid) return 0;
    uint64_t csw = 0;
    if (WaitForSingleObject(w->target, 3000) != WAIT_OBJECT_0) {
        printf("  note: the target (pid %u) still ran 3 s after the capture: ended\n", pid);
        TerminateProcess(w->target, 0);
        WaitForSingleObject(w->target, 5000);
    } else {
        DWORD code = 0;
        /* not a failure code, nor an NTSTATUS of a crash (0xC0000005 ...): the
         * workload's counts are at most 0x7fffffff */
        bool got = GetExitCodeProcess(w->target, &code) != 0;
        if (got && code >= CSW_MIN && code <= 0x7fffffffu && code != STILL_ACTIVE) csw = code;
        printf("  target pid %u exit code %lu (0x%lx)%s\n", pid, code, code,
               csw ? ": its context switches" : got ? ": NOT a context switch count (the workload failed?)" : "");
    }
    CloseHandle(w->target);
    w->target = NULL;
    w->target_pid = 0;
    return csw;
}

/* The workload's id and its functions' sections, from this image's headers. */
static bool own_shape(SelftestEnv *env, char *line, size_t cap)
{
    const uint8_t *base = (const uint8_t *)GetModuleHandleW(NULL);
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)(const void *)base;
    if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(const void *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    uint32_t tds = nt->FileHeader.TimeDateStamp, size = nt->OptionalHeader.SizeOfImage;
    for (int i = 0; i < 4; i++) {
        env->id[i] = (uint8_t)(tds >> (8 * i));
        env->id[4 + i] = (uint8_t)(size >> (8 * i));
    }
    env->id_kind = MODULE_ID_PE;
    env->id_len = 8;
    static const char *const sect[ST_FN_COUNT] = { ".stsin", ".stsqrt", ".stcb", ".stwait" };
    const IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(nt);
    for (int f = 0; f < ST_FN_COUNT; f++) {
        env->funcs[f].offset = env->funcs[f].size = 0;
        for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; i++) {
            char name[9];
            memcpy(name, s[i].Name, 8);
            name[8] = 0;
            if (strcmp(name, sect[f])) continue;
            env->funcs[f].offset = s[i].VirtualAddress;
            env->funcs[f].size = s[i].Misc.VirtualSize;
        }
        if (!env->funcs[f].size) {
            snprintf(line, cap, "no section %s in the helper's image", sect[f]);
            return false;
        }
    }
    /* each function really lies in its section (the pragma took) */
    const void *fn[ST_FN_COUNT] = { (const void *)st_burn_sin, (const void *)st_burn_sqrt,
                                    (const void *)st_callback_thread, (const void *)st_waiter_thread };
    for (int f = 0; f < ST_FN_COUNT; f++) {
        uint64_t off = (uint64_t)((const uint8_t *)fn[f] - base);
        if (off < env->funcs[f].offset || off - env->funcs[f].offset >= env->funcs[f].size) {
            snprintf(line, cap, "function %d at +0x%llx is outside its section %s", f, (unsigned long long)off,
                     sect[f]);
            return false;
        }
    }
    snprintf(line, cap, "workload id (PE) TimeDateStamp 0x%08x SizeOfImage 0x%x; sections %s +0x%llx, %s +0x%llx, "
             "%s +0x%llx, %s +0x%llx", tds, size, sect[0], (unsigned long long)env->funcs[0].offset, sect[1],
             (unsigned long long)env->funcs[1].offset, sect[2], (unsigned long long)env->funcs[2].offset, sect[3],
             (unsigned long long)env->funcs[3].offset);
    return true;
}

static void reg_str(const wchar_t *name, char *out, size_t cap)
{
    wchar_t w[128];
    DWORD n = sizeof w;
    out[0] = 0;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", name, RRF_RT_REG_SZ,
                     NULL, w, &n) != ERROR_SUCCESS ||
        !WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL))
        out[0] = 0;
}

static void system_line(char *out, size_t cap)
{
    typedef LONG (NTAPI *RtlGetVersionFn)(OSVERSIONINFOW *);
    OSVERSIONINFOW v;
    memset(&v, 0, sizeof v);
    v.dwOSVersionInfoSize = sizeof v;
    RtlGetVersionFn gv = (RtlGetVersionFn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    if (gv) gv(&v);
    DWORD ubr = 0, n = sizeof ubr;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"UBR", RRF_RT_REG_DWORD,
                     NULL, &ubr, &n) != ERROR_SUCCESS)
        ubr = 0;
    char display[64];
    reg_str(L"DisplayVersion", display, sizeof display);
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    const char *arch = si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ? "x64"
                     : si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? "arm64" : "other";
    snprintf(out, cap, "Windows %s build %lu.%lu (version %lu.%lu%s%s), %s, %lu CPUs",
             v.dwBuildNumber >= 22000 ? "11" : "10", v.dwBuildNumber, ubr, v.dwMajorVersion, v.dwMinorVersion,
             display[0] ? ", " : "", display, arch, (unsigned long)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
}

/* An unelevated explorer.exe of this account: the launch parent. */
static bool find_parent(WinEnv *w, const OsUser *user)
{
    static ProcEntry list[4096];
    uint32_t n = proclist_read(list, 4096);
    for (uint32_t i = 0; i < n; i++) {
        if (_stricmp(list[i].name, PARENT_NAME)) continue;
        OsUser u;
        if (os_user_from_client_pid(&u, list[i].pid) != OS_OK) continue;
        if (os_user_integrity(&u) < 0x3000u && (!user || os_user_same(&u, user))) {
            w->parent = u;
            w->have_parent = true;
            printf("  %-7s launch parent: %s pid %u, integrity 0x%x, this account\n", "ok", PARENT_NAME, list[i].pid,
                   os_user_integrity(&u));
            return true;
        }
        os_user_release(&u);
    }
    printf("  %-7s launch parent: no unelevated %s of this account\n", "missing", PARENT_NAME);
    return false;
}

/* End what the env holds: a target still running, the parent. */
static void env_release(WinEnv *w)
{
    if (w->target) {
        TerminateProcess(w->target, 0);
        CloseHandle(w->target);
        w->target = NULL;
    }
    if (w->have_parent) os_user_release(&w->parent);
    w->have_parent = false;
}

static volatile sig_atomic_t g_interrupted;
static void on_int(int sig)
{
    signal(sig, on_int); /* the C runtime resets it before the call */
    g_interrupted = 1;
}

int backend_native_selftest(const OsUser *user)
{
    static WinEnv w;
    static SelftestEnv env;
    memset(&w, 0, sizeof w);
    memset(&env, 0, sizeof env);
    setvbuf(stdout, NULL, _IONBF, 0);
    system_line(w.system, sizeof w.system);

    /* Preflight, elevated or not: what the claims rely on in this process. */
    printf("profiler-helper selftest preflight\nsystem: %s\n", w.system);
    if (os_proc_self_path(w.self, sizeof w.self) != OS_OK) {
        printf("  FAILED  cannot find the helper's own path\n");
        return 1;
    }
    printf("  %-7s workload: %s\n", "ok", w.self);
    env.ctx = &w;
    env.out = stdout;
    env.system = w.system;
    env.backend_name = "windows (ETW system logger)";
    char line[320];
    line[0] = 0;
    if (!own_shape(&env, line, sizeof line)) {
        printf("  FAILED  %s\n", line[0] ? line : "the helper's own PE headers could not be read");
        return 1;
    }
    printf("  %-7s %s\n", "ok", line);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    w.condwait = (uint64_t)(uintptr_t)(void *)GetProcAddress(ntdll, "NtWaitForAlertByThreadId");
    w.sleep = (uint64_t)(uintptr_t)(void *)GetProcAddress(ntdll, "NtDelayExecution");
    bool leaves = w.condwait && w.sleep && win_leaf(&w, w.condwait + 0x14) == ST_LEAF_CONDWAIT &&
                  win_leaf(&w, w.sleep + 0x14) == ST_LEAF_SLEEP;
    printf("  %-7s wait leaves NtWaitForAlertByThreadId at 0x%llx, NtDelayExecution at 0x%llx (ntdll)\n",
           leaves ? "ok" : "FAILED", (unsigned long long)w.condwait, (unsigned long long)w.sleep);
    if (!leaves) return 1;
    OsUser me;
    uint32_t integrity = 0;
    if (os_user_current(&me) == OS_OK) {
        integrity = os_user_integrity(&me);
        os_user_release(&me);
    }
    find_parent(&w, user);
    if (integrity < 0x3000u) {
        printf("  FAILED  not elevated (integrity 0x%x): run it from an administrator terminal\n", integrity);
        env_release(&w);
        return 2;
    }
    printf("  %-7s elevated (integrity 0x%x)\n", "ok", integrity);
    if (!w.have_parent) {
        printf("  FAILED  no launch parent: log on to the desktop as this user (explorer.exe running) and run it "
               "again\n");
        return 1;
    }
    printf("\n");

    env.leaf = win_leaf;
    env.sleep_min_ns = 3500000; /* Sleep(4) with a 1 ms timer period */
    env.sleep_max_ns = 10000000;
    env.attach_refused = false;
    env.loss_every_run = false;
    env.stall_after_ms = 500;
    env.stall_ms = 3000; /* 1 s at 8192 Hz did not overflow ETW's buffers */
    env.deadline_ms = 12000;
    env.rate_top_hz = ETW_RATE_MAX_HZ;
    env.rate_top_real_hz = 1e7 / ETW_INTERVAL_AT_MAX; /* 8190.0: the interval's real rate */
    env.waits_at_every_switch_in = true; /* decode.c: a wait sample at every switch-in */
    env.on_cpu_from_start = true;        /* the attach finds the burner on the CPU */
    env.create = win_create;
    env.workload = win_workload;
    env.started = win_started;
    env.lost_on_cpu = win_lost_on_cpu;
    env.reap = win_reap;
    env.start_error = win_start_error;
    env.interrupted = &g_interrupted;

    void (*old_int)(int) = signal(SIGINT, on_int);
    void (*old_brk)(int) = signal(SIGBREAK, on_int);
    int rc = selftest_run(&env, NULL);
    signal(SIGINT, old_int == SIG_ERR ? SIG_DFL : old_int);
    signal(SIGBREAK, old_brk == SIG_ERR ? SIG_DFL : old_brk);
    env_release(&w);
    return rc;
}
