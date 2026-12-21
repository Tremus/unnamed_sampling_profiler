/* prof-dump against `profiler-helper --fake`: the report must carry the
 * synthetic backend's known numbers (fake_backend.h). */
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "capture/fake/fake_backend.h"
#include "capture/fake/fake_modules.h"

#ifndef HELPER_PATH
#define HELPER_PATH "profiler-helper"
#endif
#ifndef PROF_DUMP_PATH
#define PROF_DUMP_PATH "prof-dump"
#endif

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static int failures;

static pid_t start_helper(const char *sock)
{
    pid_t p = fork();
    if (p == 0) {
        execl(HELPER_PATH, HELPER_PATH, "--fake", "--socket", sock, (char *)NULL);
        _exit(127);
    }
    return p;
}

/* Runs prof-dump with args, returns its output (malloc'd) and exit status. */
static char *run_dump(const char *sock, const char *extra, int *status)
{
    char cmd[1024];
    snprintf(cmd, sizeof cmd, "%s -S %s %s 2>&1", PROF_DUMP_PATH, sock, extra);
    FILE *f = popen(cmd, "r");
    if (!f) return NULL;
    size_t cap = 1 << 16, len = 0;
    char *out = malloc(cap);
    size_t n;
    while (out && (n = fread(out + len, 1, cap - len - 1, f)) > 0) {
        len += n;
        if (len + 1 >= cap) { cap *= 2; out = realloc(out, cap); }
    }
    if (out) out[len] = 0;
    int st = pclose(f);
    *status = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    return out;
}

/* The line holding `key`, then the number after it; -1 when absent. */
static long num_after(const char *text, const char *key)
{
    const char *p = strstr(text, key);
    return p ? strtol(p + strlen(key), NULL, 10) : -1;
}

/* Thread-table row of tid: columns after the tid, as doubles. */
static bool thread_row(const char *text, unsigned tid, double col[7], const char *start)
{
    char want[32];
    snprintf(want, sizeof want, "\n%10u ", tid);
    const char *p = strstr(start ? start : text, want);
    if (!p) return false;
    p += 1 + 10;
    char *end;
    for (int i = 0; i < 7; i++) { col[i] = strtod(p, &end); if (end == p) return false; p = end; }
    return true;
}

int test_prof_dump(void)
{
    char sock[128];
    snprintf(sock, sizeof sock, "/tmp/prof_dump_test_%d.sock", (int)getpid());
    signal(SIGPIPE, SIG_IGN);
    pid_t h = start_helper(sock);
    if (h <= 0) { fprintf(stderr, "test_prof_dump: fork failed, skipped\n"); return 0; }
    for (int i = 0; i < 500 && access(sock, F_OK) != 0; i++) usleep(10000);

    int st = -1;
    char *out = run_dump(sock, "-s 5 -- /bin/target -x", &st);
    CHECK(out != NULL && st == 0);
    if (out) {
        /* Totals from fake_backend.h, 1 kHz, both flags */
        CHECK(num_after(out, "on-cpu samples: ") == FAKE_N_CALLBACK_SAMPLES + FAKE_N_WAITER_SAMPLES + FAKE_N_CHILD_SAMPLES);
        CHECK(num_after(out, "wait stacks: ") == FAKE_N_WAIT_SAMPLES);
        CHECK(num_after(out, "context switches: ") == FAKE_N_SWITCHES);
        CHECK(num_after(out, "wake-ups: ") == FAKE_N_WAKEUPS);
        CHECK(num_after(out, "lost-event records: ") == 1);
        CHECK(num_after(out, "events lost: ") == 7);
        CHECK(num_after(out, "target pid ") == FAKE_PID_TARGET);
        CHECK(num_after(out, "rate ") == 1000);
        CHECK(num_after(out, "loaded: ") == 16);
        CHECK(num_after(out, "unloaded: ") == 1);
        CHECK(strstr(out, "[shared cache]") != NULL);
        CHECK(strstr(out, "[unloaded]") != NULL);
        CHECK(strstr(out, "stop reason 2") != NULL); /* STOP_TARGET_EXITED */

        /* The callback thread: 144 samples, 4 preemptions; the waiter: woken
         * 36 times (71 wake-ups in all), by the callback thread. */
        const char *threads = strstr(out, "== threads");
        double c[7];
        CHECK(threads && thread_row(out, FAKE_TID_CALLBACK, c, threads));
        if (threads && thread_row(out, FAKE_TID_CALLBACK, c, threads)) {
            CHECK(c[1] == FAKE_N_CALLBACK_SAMPLES);
            CHECK(c[3] == FAKE_N_PREEMPTIONS);
            CHECK(c[0] > 140.0 && c[0] < 160.0); /* on-cpu ms: 144 ms, preemptions included */
        }
        CHECK(threads && thread_row(out, FAKE_TID_WAITER, c, threads));
        if (threads && thread_row(out, FAKE_TID_WAITER, c, threads)) {
            CHECK(c[1] == FAKE_N_WAITER_SAMPLES);
            CHECK(c[4] == 36);
            CHECK(c[5] == 35); /* wait stacks: the unknown-duration one is not counted */
        }
        CHECK(thread_row(out, FAKE_TID_CALLBACK, c, threads) && c[5] == 35);
        {   /* the callback thread is woken by an interrupt only: no waker; the waiter by thread 1002 */
            const char *row = strstr(threads, "\n      1002 ");
            const char *eol = row ? strchr(row + 1, '\n') : NULL;
            CHECK(row && eol && eol[-1] == '-' && eol[-2] == ' ');
            row = strstr(threads, "\n      1003 ");
            eol = row ? strchr(row + 1, '\n') : NULL;
            CHECK(row && eol && strstr(row, "thread 1002 (36)") && strstr(row, "thread 1002 (36)") < eol);
        }
        char top[64];
        snprintf(top, sizeof top, "thread %u (", FAKE_TID_CALLBACK);
        CHECK(strstr(out, top) != NULL);
        /* received against predicted */
        long predicted = (long)num_after(out, "predicts about ");
        CHECK(predicted > 0 && labs(predicted - (long)(FAKE_N_CALLBACK_SAMPLES + FAKE_N_WAITER_SAMPLES + FAKE_N_CHILD_SAMPLES)) <= 20);
        /* the two wait stacks, raw addresses */
        CHECK(strstr(out, "== where threads waited (2 distinct stacks)") != NULL);
        CHECK(strstr(out, "    0x") != NULL);
    }
    free(out);

    /* A helper that is not there, and a refused attach. */
    out = run_dump("/tmp/prof_dump_no_such.sock", "-- /bin/target", &st);
    CHECK(st == 1);
    free(out);
    out = run_dump(sock, "-p 1", &st);
    CHECK(st == 1 && out && strstr(out, "refused") != NULL);
    free(out);
    out = run_dump(sock, "-s 5 -p 100", &st);
    CHECK(st == 0 && out && num_after(out, "on-cpu samples: ") > 0 && strstr(out, "[shared cache]") != NULL);
    free(out);

    kill(h, SIGTERM);
    int ws;
    waitpid(h, &ws, 0);
    unlink(sock);
    char lock[160];
    snprintf(lock, sizeof lock, "%s.lock", sock);
    unlink(lock);
    return failures;
}
