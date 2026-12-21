/* Overhead test target (plan 5.5, T5b). A real-time-priority thread stands in for an audio callback:
 * it wakes every block period (default 128 frames at 48 kHz, 2.667 ms), does a fixed amount of work,
 * and records how late it woke (against its absolute deadline) and how long the work took.
 * It prints percentiles of both at the end. Run it alone, then under the profiler, and compare.
 *
 *   overhead_target [seconds [outfile]]
 *
 * seconds  run length, default 10 (clamped to 1..120). SIGTERM or SIGINT ends the run early and the
 *          percentiles are still printed, so a profiler that stops its target does not lose them.
 * outfile  write the report there instead of stdout (a launched target's stdout may not be the terminal).
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#endif

#define BLOCK_NS 2666667ull   /* 128 frames at 48 kHz */
#define WORK_ITERS 150000     /* about 0.5 ms of cos(); fixed, same in every run */
#define MAX_BLOCKS 50000      /* 120 s at the block rate is 45000 */

static volatile sig_atomic_t g_stop;
static volatile double g_sink;
static int64_t g_late[MAX_BLOCKS];   /* ns, wake time minus deadline */
static int64_t g_dur[MAX_BLOCKS];    /* ns, work duration */
static int g_count;
static int g_seconds = 10;
static int g_rt_ok;
static volatile sig_atomic_t g_done;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void sleep_until(uint64_t deadline_ns)
{
#ifdef __APPLE__
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    /* CLOCK_MONOTONIC on macOS is mach_continuous_time based; mach_wait_until wants absolute time. */
    uint64_t n = now_ns();
    if (deadline_ns <= n) return;
    uint64_t abs_now = mach_absolute_time();
    uint64_t delta = (deadline_ns - n) * tb.denom / tb.numer;
    mach_wait_until(abs_now + delta);
#else
    struct timespec ts;
    ts.tv_sec = (time_t)(deadline_ns / 1000000000ull);
    ts.tv_nsec = (long)(deadline_ns % 1000000000ull);
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
#endif
}

static void make_realtime(void)
{
#ifdef __APPLE__
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    uint64_t period = BLOCK_NS * tb.denom / tb.numer;
    thread_time_constraint_policy_data_t p;
    p.period = (uint32_t)period;
    p.computation = (uint32_t)(period / 4);
    p.constraint = (uint32_t)(period / 2);
    p.preemptible = 1;
    g_rt_ok = thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY,
                                (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT) == KERN_SUCCESS;
#else
    struct sched_param sp;
    sp.sched_priority = 50;
    g_rt_ok = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0;
#endif
}

static void process_block(void)
{
    double x = 0;
    for (int i = 0; i < WORK_ITERS; i++) x += cos(i * 0.002);
    g_sink += x;
}

static void *callback_thread(void *arg)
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
    g_done = 1;
    return NULL;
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
    fprintf(f, "%-9s", name);
    for (int i = 0; i < 5; i++) {
        int k = (int)ceil(q[i] / 100.0 * n) - 1;
        if (k < 0) k = 0;
        fprintf(f, " %s %8.1f", i == 4 ? "max" : (i == 0 ? "p50" : i == 1 ? "p90" : i == 2 ? "p99" : "p99.9"),
                v[k] / 1000.0);
    }
    fprintf(f, "  (us)\n");
}

static void on_signal(int s)
{
    (void)s;
    g_stop = 1;
}

int main(int argc, char **argv)
{
    const char *outpath = NULL;
    if (argc > 1) g_seconds = atoi(argv[1]);
    if (argc > 2) outpath = argv[2];
    if (g_seconds < 1) g_seconds = 1;
    if (g_seconds > 120) g_seconds = 120;
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    pthread_t t;
    pthread_create(&t, NULL, callback_thread, NULL);
    while (!g_done && !g_stop) usleep(20000);   /* wake on a signal, or the thread ending */
    g_stop = 1;
    pthread_join(t, NULL);

    FILE *f = outpath ? fopen(outpath, "w") : stdout;
    if (!f) f = stdout;
    int late_blocks = 0, late_1ms = 0;
    for (int i = 0; i < g_count; i++) {
        if (g_late[i] > 100000) late_blocks++;
        if (g_late[i] > 1000000) late_1ms++;
    }
    fprintf(f, "overhead_target pid %d: %d blocks of %.3f ms, realtime policy %s\n", getpid(), g_count,
            BLOCK_NS / 1e6, g_rt_ok ? "set" : "NOT set");
    if (g_count > 0) {
        fprintf(f, "wake later than 100 us: %d, later than 1 ms: %d\n", late_blocks, late_1ms);
        print_pcts(f, "lateness", g_late, g_count);
        print_pcts(f, "duration", g_dur, g_count);
    }
    if (f != stdout) fclose(f);
    return 0;
}
