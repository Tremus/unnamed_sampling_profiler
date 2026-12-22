/*
 * target_win.c - Win32 version of target.c: something predictable to point the ETW spike at.
 *
 * Build (CMake target spike_target):  clang-cl /O1 /Ob0 /Zi tools/spike/target_win.c
 *
 *   spike_target [seconds]            default 10, clamped to 1..3600
 *   spike_target spin <threads> <seconds>
 *
 * Normal mode, three threads with a known shape:
 *   main      spends about 3/4 of its time in burn_sin and 1/4 in burn_sqrt
 *   callback  wakes every 5 ms and works for about 1 ms, like an audio callback
 *   waiter    blocks on a condition variable that the callback thread signals
 * Prints "target pid P" and one "thread NAME tid T" line per thread, then exits after the stated time.
 *
 * Spinner mode: N threads each spin on the CPU for S seconds, then print their CPU time (user plus
 * kernel from GetThreadTimes). For measuring samples per second of on-CPU time at a given rate.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <timeapi.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static SRWLOCK           g_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_cond = CONDITION_VARIABLE_INIT;
static int               g_pending;
static volatile LONG     g_stop;
static volatile double   g_sink;
static double            g_freq;

static double now_seconds(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / g_freq;
}

static void burn_sin(double seconds)
{
    double end = now_seconds() + seconds, x = 0;
    while (now_seconds() < end)
        for (int i = 0; i < 20000; i++) x += sin(i * 0.001);
    g_sink += x;
}

static void burn_sqrt(double seconds)
{
    double end = now_seconds() + seconds, x = 0;
    while (now_seconds() < end)
        for (int i = 0; i < 20000; i++) x += sqrt((double)i);
    g_sink += x;
}

static void process_block(void)
{
    double x = 0;
    double end = now_seconds() + 0.001;
    while (now_seconds() < end)
        for (int i = 0; i < 2000; i++) x += cos(i * 0.002);
    g_sink += x;
}

static DWORD WINAPI callback_thread(LPVOID arg)
{
    (void)arg;
    printf("thread callback tid %lu\n", GetCurrentThreadId());
    fflush(stdout);
    while (!g_stop) {
        process_block();
        AcquireSRWLockExclusive(&g_lock);
        g_pending++;
        WakeConditionVariable(&g_cond);
        ReleaseSRWLockExclusive(&g_lock);
        Sleep(4);
    }
    /* Release the waiter so it can see g_stop. */
    AcquireSRWLockExclusive(&g_lock);
    g_pending++;
    WakeConditionVariable(&g_cond);
    ReleaseSRWLockExclusive(&g_lock);
    return 0;
}

static void handle_block(void)
{
    double x = 0;
    for (int i = 0; i < 50000; i++) x += sqrt((double)i);
    g_sink += x;
}

static DWORD WINAPI waiter_thread(LPVOID arg)
{
    (void)arg;
    printf("thread waiter tid %lu\n", GetCurrentThreadId());
    fflush(stdout);
    while (!g_stop) {
        AcquireSRWLockExclusive(&g_lock);
        while (g_pending == 0 && !g_stop)
            SleepConditionVariableSRW(&g_cond, &g_lock, INFINITE, 0);
        g_pending = 0;
        ReleaseSRWLockExclusive(&g_lock);
        if (!g_stop) handle_block();
    }
    return 0;
}

static double filetime_seconds(FILETIME ft)
{
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (double)u.QuadPart * 100e-9;
}

typedef struct {
    double seconds;
    DWORD tid;
    double cpu;
} SpinArg;

static void spin_loop(double seconds)
{
    double end = now_seconds() + seconds, x = 0;
    while (now_seconds() < end)
        for (int i = 0; i < 2000; i++) x += sin(i * 0.001);
    g_sink += x;
}

static DWORD WINAPI spin_thread(LPVOID p)
{
    SpinArg *a = (SpinArg *)p;
    FILETIME create, exit_t, kernel, user;
    a->tid = GetCurrentThreadId();
    spin_loop(a->seconds);
    GetThreadTimes(GetCurrentThread(), &create, &exit_t, &kernel, &user);
    a->cpu = filetime_seconds(kernel) + filetime_seconds(user);
    return 0;
}

static int run_spin(int nthreads, double seconds)
{
    SpinArg *args = (SpinArg *)calloc((size_t)nthreads, sizeof *args);
    HANDLE *h = (HANDLE *)calloc((size_t)nthreads, sizeof *h);
    if (!args || !h) return 1;
    printf("target pid %lu\n", GetCurrentProcessId());
    fflush(stdout);
    for (int i = 0; i < nthreads; i++) {
        args[i].seconds = seconds;
        h[i] = CreateThread(NULL, 0, spin_thread, &args[i], 0, NULL);
        if (!h[i]) return 1;
    }
    for (int i = 0; i < nthreads; i++) {
        WaitForSingleObject(h[i], INFINITE);
        CloseHandle(h[i]);
    }
    for (int i = 0; i < nthreads; i++)
        printf("spinner %d tid %lu cpu %.3f s\n", i, args[i].tid, args[i].cpu);
    free(args);
    free(h);
    return 0;
}

int main(int argc, char **argv)
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_freq = (double)f.QuadPart;
    timeBeginPeriod(1);   /* else Sleep(4) wakes on the 15.6 ms tick */

    if (argc > 1 && strcmp(argv[1], "spin") == 0) {
        int n = argc > 2 ? atoi(argv[2]) : 1;
        double s = argc > 3 ? atof(argv[3]) : 5;
        if (n < 1) n = 1;
        if (n > 256) n = 256;
        if (s < 0.1) s = 0.1;
        return run_spin(n, s);
    }

    double seconds = argc > 1 ? atof(argv[1]) : 10;
    if (seconds < 1) seconds = 1;
    if (seconds > 3600) seconds = 3600;

    HANDLE a = CreateThread(NULL, 0, callback_thread, NULL, 0, NULL);
    HANDLE b = CreateThread(NULL, 0, waiter_thread, NULL, 0, NULL);
    if (!a || !b) return 1;
    printf("target pid %lu\n", GetCurrentProcessId());
    printf("thread main tid %lu\n", GetCurrentThreadId());
    fflush(stdout);

    double end = now_seconds() + seconds;
    while (now_seconds() < end) {
        burn_sin(0.03);
        burn_sqrt(0.01);
    }
    InterlockedExchange(&g_stop, 1);
    AcquireSRWLockExclusive(&g_lock);
    WakeConditionVariable(&g_cond);
    ReleaseSRWLockExclusive(&g_lock);
    WaitForSingleObject(a, INFINITE);
    WaitForSingleObject(b, INFINITE);
    printf("done after %.1f s\n", seconds);
    return 0;
}
