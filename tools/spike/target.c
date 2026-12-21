/*
 * target.c - something predictable to point the spike at.
 *
 * Build:  cc -O1 -g -fno-inline -o build/spike_target tools/spike/target.c
 *
 * Three threads with a known shape:
 *   main      spends about 3/4 of its time in burn_sin and 1/4 in burn_sqrt
 *   callback  wakes every 5 ms and works for about 1 ms, like an audio callback
 *   waiter    blocks on a condition variable that the callback thread signals
 */

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cond = PTHREAD_COND_INITIALIZER;
static int             g_pending;
static volatile double g_sink;

static double now_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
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

static void *callback_thread(void *arg)
{
    (void)arg;
    for (;;) {
        process_block();
        pthread_mutex_lock(&g_lock);
        g_pending++;
        pthread_cond_signal(&g_cond);
        pthread_mutex_unlock(&g_lock);
        usleep(4000);
    }
    return NULL;
}

static void handle_block(void)
{
    double x = 0;
    for (int i = 0; i < 50000; i++) x += sqrt((double)i);
    g_sink += x;
}

static void *waiter_thread(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        while (g_pending == 0) pthread_cond_wait(&g_cond, &g_lock);
        g_pending = 0;
        pthread_mutex_unlock(&g_lock);
        handle_block();
    }
    return NULL;
}

int main(void)
{
    pthread_t a, b;
    pthread_create(&a, NULL, callback_thread, NULL);
    pthread_create(&b, NULL, waiter_thread, NULL);
    printf("target pid %d\n", getpid());
    fflush(stdout);
    for (;;) {
        burn_sin(0.03);
        burn_sqrt(0.01);
    }
    return 0;
}
