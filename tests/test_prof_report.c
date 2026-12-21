/* prof-dump's thread table, fed from the recorded raw traces (T1c) through the
 * decoder: every thread of the target must get a row (T5f). */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "capture/macos/kdraw_replay.h"
#include "prof_report.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static int failures;

#define MAXT 512
typedef struct { uint64_t tids[MAXT]; int n; } TidSet;

static void set_add(TidSet *s, uint64_t tid)
{
    for (int i = 0; i < s->n; i++) if (s->tids[i] == tid) return;
    if (s->n < MAXT) s->tids[s->n++] = tid;
}

/* Feeds the report and notes which threads the stream names as the target's. */
static void feed(void *user, const RecordHeader *rec)
{
    TidSet *set = user;
    if (set && rec->type == EVENT_SAMPLE) set_add(set, ((const EventSample *)(const void *)rec)->tid);
    prof_report_event(rec);
}

/* A row of the thread table starts a line with the tid right-aligned in 10 columns. */
static bool has_row(const char *table, uint64_t tid)
{
    char want[40];
    snprintf(want, sizeof want, "\n%10llu ", (unsigned long long)tid);
    return strstr(table, want) != NULL;
}

static char *report_text(void)
{
    FILE *f = tmpfile();
    if (!f) return NULL;
    prof_report_print(f, 1.0);
    long n = ftell(f);
    rewind(f);
    char *t = n >= 0 ? calloc((size_t)n + 1, 1) : NULL;
    if (t && fread(t, 1, (size_t)n, f) != (size_t)n) { free(t); t = NULL; }
    fclose(f);
    return t;
}

static void test_trace(const char *name)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/%s.kdraw", KDRAW_DIR, name);
    FILE *probe = fopen(path, "rb");
    if (!probe) { printf("prof report %s: trace absent: skipped\n", name); return; }
    fclose(probe);

    prof_report_reset();
    TidSet *set = calloc(1, sizeof *set);
    KdrawInfo info;
    CHECK(set && kdraw_replay(path, feed, set, &info) == KDRAW_OK);
    EventCaptureStopped stop;
    memset(&stop, 0, sizeof stop);
    stop.h.size = sizeof stop;
    stop.h.type = EVENT_CAPTURE_STOPPED;
    stop.time_ns = info.last_ns + 1;
    stop.reason = STOP_REQUESTED;
    prof_report_event(&stop.h);

    char *t = report_text();
    CHECK(t != NULL);
    const char *tab = t ? strstr(t, "== threads") : NULL;
    CHECK(tab != NULL);
    if (tab && set) {
        CHECK(set->n > 0);
        for (int i = 0; i < set->n; i++) CHECK(has_row(tab, set->tids[i]));
    }
    free(t);
    free(set);
}

/* More other-process threads than the table holds must not push the target's out. */
static void test_swamp(void)
{
    prof_report_reset();
    for (uint64_t i = 0; i < 6000; i++) {
        EventContextSwitch c;
        memset(&c, 0, sizeof c);
        c.h.size = sizeof c;
        c.h.type = EVENT_CONTEXT_SWITCH;
        c.time_ns = 1000 + i;
        c.out_tid = 100000 + i;
        c.in_tid = 200000 + i;
        prof_report_event(&c.h);
    }
    for (uint64_t tid = 1; tid <= 3; tid++) {
        EventSample s;
        memset(&s, 0, sizeof s);
        s.h.size = sizeof s;
        s.h.type = EVENT_SAMPLE;
        s.time_ns = 20000 + tid;
        s.tid = tid;
        s.pid = 77;
        prof_report_event(&s.h);
    }
    char *t = report_text();
    CHECK(t != NULL);
    const char *tab = t ? strstr(t, "== threads") : NULL;
    CHECK(tab != NULL);
    if (tab) {
        for (uint64_t tid = 1; tid <= 3; tid++) CHECK(has_row(tab, tid));
        CHECK(!has_row(tab, 100000)); /* another process's thread: counted, not listed */
        CHECK(strstr(tab, "other processes: ") != NULL);
    }
    free(t);
}

int test_prof_report(void)
{
    test_trace("trace_1k");
    test_trace("trace_10k");
    test_swamp();
    prof_report_reset();
    return failures;
}
