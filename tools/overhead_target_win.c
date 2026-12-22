/* Win32 overhead test target. Same measurement as overhead_target.c: a real-time-priority
 * thread stands in for an audio callback. It wakes every block period (128 frames at 48 kHz, 2.667 ms),
 * does a fixed amount of work, and records how late it woke (against its absolute deadline) and how
 * long the work took. It prints percentiles of both at the end.
 *
 *   overhead_target [seconds [outfile]]
 *
 * seconds  run length, default 10 (clamped to 1..120). Ctrl-C or Ctrl-Break ends the run early and the
 *          percentiles are still printed.
 * outfile  write the report there instead of stdout.
 *
 * Real time here is: MMCSS "Pro Audio" task if available, else THREAD_PRIORITY_TIME_CRITICAL, plus a
 * 1 ms timer resolution; the wait is a high-resolution waitable timer (falls back to a normal one).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <timeapi.h>
#include <avrt.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

#define BLOCK_NS 2666667ull   /* 128 frames at 48 kHz */
#define WORK_ITERS 60000      /* about 0.5 ms of cos() here (150000 measured 1.2 ms); fixed, same in every run */
#define MAX_BLOCKS 50000      /* 120 s at the block rate is 45000 */

static volatile LONG g_stop;
static volatile LONG g_done;
static volatile double g_sink;
static int64_t g_late[MAX_BLOCKS];   /* ns, wake time minus deadline */
static int64_t g_dur[MAX_BLOCKS];    /* ns, work duration */
static int g_count;
static int g_seconds = 10;
static const char *g_rt = "NOT set";
static const char *g_timer = "normal";
static double g_ns_per_tick;
static HANDLE g_timer_h;

static uint64_t now_ns(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * g_ns_per_tick);
}

static void sleep_until(uint64_t deadline_ns)
{
    uint64_t n = now_ns();
    if (deadline_ns <= n) return;
    LARGE_INTEGER due;
    due.QuadPart = -(int64_t)((deadline_ns - n) / 100);   /* relative, 100 ns units */
    if (due.QuadPart == 0) return;
    if (SetWaitableTimer(g_timer_h, &due, 0, NULL, NULL, FALSE))
        WaitForSingleObject(g_timer_h, INFINITE);
    else
        Sleep(1);
}

static void make_realtime(void)
{
    DWORD idx = 0;
    HANDLE task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &idx);
    if (task) {
        AvSetMmThreadPriority(task, AVRT_PRIORITY_CRITICAL);
        g_rt = "set (MMCSS Pro Audio)";
    } else if (SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL)) {
        g_rt = "set (TIME_CRITICAL)";
    }
}

static void process_block(void)
{
    double x = 0;
    for (int i = 0; i < WORK_ITERS; i++) x += cos(i * 0.002);
    g_sink += x;
}

static DWORD WINAPI callback_thread(LPVOID arg)
{
    (void)arg;
    make_realtime();
    uint64_t deadline = now_ns() + BLOCK_NS;
    uint64_t end = now_ns() + (uint64_t)g_seconds * 1000000000ull;
    while (!g_stop && deadline < end && g_count < MAX_BLOCKS) {
        sleep_until(deadline);
        uint64_t t0 = now_ns();
        process_block();
        uint64_t t1 = now_ns();
        g_late[g_count] = (int64_t)t0 - (int64_t)deadline;
        g_dur[g_count] = (int64_t)(t1 - t0);
        g_count++;
        deadline += BLOCK_NS;
        uint64_t n = now_ns();
        while (deadline <= n) deadline += BLOCK_NS;   /* an overrun skips blocks, as a device would */
    }
    InterlockedExchange(&g_done, 1);
    return 0;
}

static int cmp_i64(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

static void print_pcts(FILE *f, const char *name, int64_t *v, int n)
{
    qsort(v, (size_t)n, sizeof v[0], cmp_i64);
    static const double q[] = {50, 90, 99, 99.9, 100};
    static const char *label[] = {"p50", "p90", "p99", "p99.9", "max"};
    fprintf(f, "%-9s", name);
    for (int i = 0; i < 5; i++) {
        int k = (int)ceil(q[i] / 100.0 * n) - 1;
        if (k < 0) k = 0;
        fprintf(f, " %s %8.1f", label[i], v[k] / 1000.0);
    }
    fprintf(f, "  (us)\n");
}

static BOOL WINAPI on_ctrl(DWORD type)
{
    (void)type;
    InterlockedExchange(&g_stop, 1);
    return TRUE;
}

int main(int argc, char **argv)
{
    const char *outpath = NULL;
    if (argc > 1) g_seconds = atoi(argv[1]);
    if (argc > 2) outpath = argv[2];
    if (g_seconds < 1) g_seconds = 1;
    if (g_seconds > 120) g_seconds = 120;
    SetConsoleCtrlHandler(on_ctrl, TRUE);

    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    g_ns_per_tick = 1e9 / (double)freq.QuadPart;

    timeBeginPeriod(1);
    g_timer_h = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (g_timer_h) g_timer = "high resolution";
    else g_timer_h = CreateWaitableTimerW(NULL, FALSE, NULL);
    if (!g_timer_h) return 1;

    HANDLE t = CreateThread(NULL, 0, callback_thread, NULL, 0, NULL);
    if (!t) return 1;
    while (!g_done && !g_stop) Sleep(20);   /* wake on Ctrl-C, or the thread ending */
    InterlockedExchange(&g_stop, 1);
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    timeEndPeriod(1);

    FILE *f = outpath ? fopen(outpath, "w") : stdout;
    if (!f) f = stdout;
    int late_blocks = 0, late_1ms = 0;
    for (int i = 0; i < g_count; i++) {
        if (g_late[i] > 100000) late_blocks++;
        if (g_late[i] > 1000000) late_1ms++;
    }
    fprintf(f, "overhead_target pid %lu: %d blocks of %.3f ms, realtime policy %s, timer %s\n",
            GetCurrentProcessId(), g_count, BLOCK_NS / 1e6, g_rt, g_timer);
    if (g_count > 0) {
        fprintf(f, "wake later than 100 us: %d, later than 1 ms: %d\n", late_blocks, late_1ms);
        print_pcts(f, "lateness", g_late, g_count);
        print_pcts(f, "duration", g_dur, g_count);
    }
    if (f != stdout) fclose(f);
    return 0;
}
