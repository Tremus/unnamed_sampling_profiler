/* prof-dump's report: event handling and the printed tables (see prof_dump.c). */
#define _GNU_SOURCE 1
#define _DARWIN_C_SOURCE 1 /* stpcpy, getopt, clock_gettime under -std=c99 */
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <limits.h>

#include "prof_report.h"
#include "capture/backend.h"
#include "capture/events.h"
#include "ipc/protocol.h"
#include "ipc/transport.h"

/* Fixed tables: this is a diagnostic tool, a full table is counted and shown. */
#define MAX_THREADS  4096
#define MAX_WAKERS   16
#define MAX_SITES    256
#define SITE_FRAMES  24
#define MAX_MODULES  512

typedef struct {
    uint64_t tid;
    uint32_t pid;
    uint64_t count;
} Waker;

typedef struct {
    uint64_t tid;
    uint32_t pid;
    uint64_t on_since;  /* ns, 0 when off CPU */
    uint64_t on_ns;
    uint64_t samples, switches_out, preempted, wakeups, wait_samples, waited_ns;
    Waker    wakers[MAX_WAKERS];
    uint64_t wakers_dropped;
} Thread;

typedef struct {
    uint64_t hash;
    uint64_t count, ns;
    uint64_t tid;
    uint32_t nframes;
    uint64_t frames[SITE_FRAMES];
} WaitSite;

typedef struct {
    uint32_t pid;
    uint32_t flags;
    uint32_t id_kind, id_len;
    uint8_t  id[MODULE_ID_MAX];
    uint64_t base, size, loaded_ns, unloaded_ns;
    char     path[96];
} Module;

/* " id=<kind>:<hex>" for a module with an id, else "". */
static void module_id_text(const Module *m, char *buf, size_t cap)
{
    static const char *const kinds[] = { "", "macho", "pe", "elf" };
    buf[0] = 0;
    if (!m->id_kind || m->id_kind >= sizeof kinds / sizeof *kinds || cap < 2u * MODULE_ID_MAX + 12u) return;
    int n = snprintf(buf, cap, " id=%s:", kinds[m->id_kind]);
    for (uint32_t i = 0; i < m->id_len && n > 0 && (size_t)n + 3 < cap; i++)
        n += snprintf(buf + n, cap - (size_t)n, "%02x", m->id[i]);
}

typedef struct {
    Thread   threads[MAX_THREADS];
    int      nthreads;
    uint64_t threads_dropped;
    WaitSite sites[MAX_SITES];
    int      nsites;
    uint64_t sites_dropped;
    Module   modules[MAX_MODULES];
    int      nmodules;
    uint64_t module_loads, module_unloads, modules_dropped;
    uint64_t on_cpu_samples, wait_samples, truncated, wait_unknown, frames_total;
    uint64_t switches, wakeups, wakeups_in_interrupt;
    uint64_t lost_records, lost_count, lost_unknown;
    uint64_t lost_stack_records, lost_stack_samples; /* LOST_STACK, apart */
    uint64_t messages, procs_created, procs_exited, execs;
    uint32_t rate_hz, pid;
    uint64_t t_first, t_last;
    int      stopped;
    uint32_t stop_reason;
} Report;

static Report g_rep;


static Thread *thread_get(uint64_t tid, uint32_t pid)
{
    Report *r = &g_rep;
    for (int i = 0; i < r->nthreads; i++)
        if (r->threads[i].tid == tid) {
            if (pid && !r->threads[i].pid) r->threads[i].pid = pid;
            return &r->threads[i];
        }
    Thread *t;
    if (r->nthreads < MAX_THREADS) {
        t = &r->threads[r->nthreads++];
    } else {
        /* Full: other processes' threads (pid never learned) are only counted, so one of them makes room;
         * the target's threads are never evicted. */
        static int cursor;
        int k = 0;
        while (k < MAX_THREADS && r->threads[(cursor + k) % MAX_THREADS].pid) k++;
        if (k == MAX_THREADS) { r->threads_dropped++; return NULL; }
        cursor = (cursor + k) % MAX_THREADS;
        t = &r->threads[cursor];
        r->threads_dropped++;
    }
    memset(t, 0, sizeof *t);
    t->tid = tid;
    t->pid = pid;
    return t;
}

static void off_cpu(Thread *t, uint64_t now)
{
    if (t && t->on_since) {
        if (now > t->on_since) t->on_ns += now - t->on_since;
        t->on_since = 0;
    }
}

static void note_waker(Thread *t, uint64_t tid, uint32_t pid)
{
    int free_slot = -1;
    for (int i = 0; i < MAX_WAKERS; i++) {
        if (t->wakers[i].count && t->wakers[i].tid == tid) { t->wakers[i].count++; return; }
        if (!t->wakers[i].count && free_slot < 0) free_slot = i;
    }
    if (free_slot >= 0) t->wakers[free_slot] = (Waker){ tid, pid, 1 };
    else t->wakers_dropped++;
}

static void add_wait_site(const EventSample *s)
{
    Report *r = &g_rep;
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < s->frame_count; i++) h = (h ^ s->frames[i]) * 1099511628211ull;
    for (int i = 0; i < r->nsites; i++)
        if (r->sites[i].hash == h) { r->sites[i].count++; r->sites[i].ns += s->wait_ns; return; }
    if (r->nsites == MAX_SITES) { r->sites_dropped++; return; }
    WaitSite *w = &r->sites[r->nsites++];
    w->hash = h;
    w->count = 1;
    w->ns = s->wait_ns;
    w->tid = s->tid;
    w->nframes = s->frame_count < SITE_FRAMES ? s->frame_count : SITE_FRAMES;
    memcpy(w->frames, s->frames, w->nframes * sizeof w->frames[0]);
}

static bool in_bounds(const RecordHeader *h, size_t fixed, size_t extra)
{
    return h->size >= fixed && extra <= h->size - fixed;
}

void prof_report_event(const RecordHeader *h)
{
    Report *r = &g_rep;
    uint64_t now = 0;
    bool has_time = h->size >= sizeof(RecordHeader) + 8;
    if (has_time) memcpy(&now, (const uint8_t *)h + sizeof *h, 8);
    if (has_time && h->type < 0x100) {
        if (!r->t_first) r->t_first = now;
        r->t_last = now;
    }
    switch (h->type) {
    case EVENT_SAMPLE: {
        const EventSample *s = (const EventSample *)(const void *)h;
        if (h->size < sizeof *s || s->frame_count > STACK_FRAMES_MAX ||
            !in_bounds(h, sizeof *s, (size_t)s->frame_count * 8)) return;
        Thread *t = thread_get(s->tid, s->pid);
        r->frames_total += s->frame_count;
        if (s->flags & SAMPLE_TRUNCATED) r->truncated++;
        if (s->kind == SAMPLE_WAIT) {
            r->wait_samples++;
            if (s->flags & SAMPLE_WAIT_UNKNOWN) r->wait_unknown++;
            else if (t) { t->wait_samples++; t->waited_ns += s->wait_ns; }
            if (!(s->flags & SAMPLE_WAIT_UNKNOWN)) add_wait_site(s);
        } else {
            r->on_cpu_samples++;
            if (t) t->samples++;
        }
        break;
    }
    case EVENT_CONTEXT_SWITCH: {
        const EventContextSwitch *c = (const EventContextSwitch *)(const void *)h;
        if (h->size < sizeof *c) return;
        r->switches++;
        if (c->out_tid) {
            Thread *t = thread_get(c->out_tid, 0);
            off_cpu(t, c->time_ns);
            if (t) {
                t->switches_out++;
                if (c->reason == SWITCH_PREEMPTED) t->preempted++;
            }
        }
        if (c->in_tid) {
            Thread *t = thread_get(c->in_tid, 0);
            if (t) t->on_since = c->time_ns;
        }
        break;
    }
    case EVENT_WAKEUP: {
        const EventWakeup *w = (const EventWakeup *)(const void *)h;
        if (h->size < sizeof *w) return;
        r->wakeups++;
        Thread *t = thread_get(w->woken_tid, w->woken_pid);
        if (w->flags & WAKEUP_IN_INTERRUPT) r->wakeups_in_interrupt++;
        if (t) {
            t->wakeups++;
            /* an interrupt's waker is only the thread that was interrupted */
            if (!(w->flags & WAKEUP_IN_INTERRUPT)) note_waker(t, w->waker_tid, w->waker_pid);
        }
        break;
    }
    case EVENT_PROCESS_CREATED: r->procs_created++; break;
    case EVENT_PROCESS_EXEC:    r->execs++; break;
    case EVENT_PROCESS_EXITED:  r->procs_exited++; break;
    case EVENT_THREAD_CREATED: {
        const EventThreadCreated *c = (const EventThreadCreated *)(const void *)h;
        if (h->size >= sizeof *c) thread_get(c->tid, c->pid);
        break;
    }
    case EVENT_THREAD_EXITED: {
        const EventThreadExited *c = (const EventThreadExited *)(const void *)h;
        if (h->size >= sizeof *c) off_cpu(thread_get(c->tid, c->pid), c->time_ns);
        break;
    }
    case EVENT_MODULE_LOADED: {
        const EventModule *m = (const EventModule *)(const void *)h;
        if (h->size < sizeof *m || m->path_len > PATH_LEN_MAX || !in_bounds(h, sizeof *m, m->path_len)) return;
        r->module_loads++;
        if (r->nmodules == MAX_MODULES) { r->modules_dropped++; break; }
        Module *d = &r->modules[r->nmodules++];
        memset(d, 0, sizeof *d);
        d->pid = m->pid;
        d->flags = m->flags;
        if (module_id_valid(m->id_kind, m->id_len)) {
            d->id_kind = m->id_kind;
            d->id_len = m->id_len;
            memcpy(d->id, m->id, m->id_len);
        }
        d->base = m->base;
        d->size = m->size;
        d->loaded_ns = m->time_ns;
        size_t n = m->path_len < sizeof d->path - 1 ? m->path_len : sizeof d->path - 1;
        memcpy(d->path, m->path, n);
        break;
    }
    case EVENT_MODULE_UNLOADED: {
        const EventModule *m = (const EventModule *)(const void *)h;
        if (h->size < sizeof *m) return;
        r->module_unloads++;
        for (int i = r->nmodules - 1; i >= 0; i--)
            if (r->modules[i].pid == m->pid && r->modules[i].base == m->base && !r->modules[i].unloaded_ns) {
                r->modules[i].unloaded_ns = m->time_ns ? m->time_ns : 1;
                break;
            }
        break;
    }
    case EVENT_LOST: {
        const EventLost *l = (const EventLost *)(const void *)h;
        if (h->size < sizeof *l) return;
        if (l->flags & LOST_STACK) { /* samples without their user stack (Windows): not a gap */
            r->lost_stack_records++;
            r->lost_stack_samples += l->count;
            break;
        }
        r->lost_records++;
        if (l->flags & LOST_COUNT_KNOWN) r->lost_count += l->count; else r->lost_unknown++;
        break;
    }
    case EVENT_CAPTURE_STARTED: {
        const EventCaptureStarted *c = (const EventCaptureStarted *)(const void *)h;
        if (h->size < sizeof *c) return;
        r->rate_hz = c->rate_hz;
        r->pid = c->pid;
        break;
    }
    case EVENT_CAPTURE_STATE: {
        const EventCaptureState *c = (const EventCaptureState *)(const void *)h;
        if (h->size >= sizeof *c) r->rate_hz = c->rate_hz;
        break;
    }
    case EVENT_CAPTURE_STOPPED: {
        const EventCaptureStopped *c = (const EventCaptureStopped *)(const void *)h;
        if (h->size < sizeof *c) return;
        r->stopped = 1;
        r->stop_reason = c->reason;
        break;
    }
    case EVENT_MESSAGE: {
        const EventMessage *m = (const EventMessage *)(const void *)h;
        if (h->size < sizeof *m || m->text_len > MESSAGE_LEN_MAX || !in_bounds(h, sizeof *m, m->text_len)) return;
        r->messages++;
        fprintf(stderr, "prof-dump: helper message (severity %u, code %u): %.*s\n", m->severity, m->code,
                (int)m->text_len, m->text);
        break;
    }
    default: break;
    }
}

/* --------------------------------------------------------------- report */

static int cmp_thread_desc(const void *a, const void *b)
{
    const Thread *x = a, *y = b;
    if (x->on_ns != y->on_ns) return x->on_ns < y->on_ns ? 1 : -1;
    return x->tid < y->tid ? -1 : x->tid > y->tid;
}

static int cmp_site_desc(const void *a, const void *b)
{
    const WaitSite *x = a, *y = b;
    if (x->ns != y->ns) return x->ns < y->ns ? 1 : -1;
    return x->hash < y->hash ? -1 : x->hash > y->hash;
}

void prof_report_print(FILE *out, double seconds)
{
    Report *r = &g_rep;
    for (int i = 0; i < r->nthreads; i++) off_cpu(&r->threads[i], r->t_last);

    uint64_t total_ns = 0;
    /* Threads never named by a sample, wake-up or lifecycle event belong to
     * other processes (preempting threads): they are not predicted samples. */
    for (int i = 0; i < r->nthreads; i++)
        if (r->threads[i].pid) total_ns += r->threads[i].on_ns;
    double cpu_s = total_ns / 1e9;

    fprintf(out, "== capture ==\n");
    fprintf(out, "target pid %u, rate %u Hz, %.2f s requested, %.3f s of events, stop reason %u\n", r->pid, r->rate_hz,
           seconds, r->t_last > r->t_first ? (r->t_last - r->t_first) / 1e9 : 0.0, r->stop_reason);

    fprintf(out, "\n== user stacks ==\n");
    fprintf(out, "on-cpu samples: %llu; wait stacks: %llu (%llu with unknown duration); average depth %.1f\n",
           (unsigned long long)r->on_cpu_samples, (unsigned long long)r->wait_samples,
           (unsigned long long)r->wait_unknown,
           r->on_cpu_samples + r->wait_samples
               ? (double)r->frames_total / (double)(r->on_cpu_samples + r->wait_samples) : 0.0);
    fprintf(out, "truncated: %llu\n", (unsigned long long)r->truncated);
    fprintf(out, "lost-event records: %llu, events lost: %llu, losses of unknown size: %llu\n",
           (unsigned long long)r->lost_records, (unsigned long long)r->lost_count,
           (unsigned long long)r->lost_unknown);
    if (r->lost_stack_records)
        fprintf(out, "samples dropped, user stack did not arrive: %llu (%llu records)\n",
                (unsigned long long)r->lost_stack_samples, (unsigned long long)r->lost_stack_records);

    /* Wait stacks, grouped when frame for frame identical. */
    qsort(r->sites, (size_t)r->nsites, sizeof r->sites[0], cmp_site_desc);
    fprintf(out, "\n== where threads waited (%d distinct stacks) ==\n", r->nsites);
    for (int i = 0; i < r->nsites && i < 6; i++) {
        const WaitSite *w = &r->sites[i];
        fprintf(out, "\n%.1f ms waited over %llu waits, e.g. thread %llu, leaf first:\n", w->ns / 1e6,
               (unsigned long long)w->count, (unsigned long long)w->tid);
        for (uint32_t f = 0; f < w->nframes; f++) fprintf(out, "    0x%llx\n", (unsigned long long)w->frames[f]);
    }

    fprintf(out, "\n== threads (from scheduler events) ==\n");
    qsort(r->threads, (size_t)r->nthreads, sizeof r->threads[0], cmp_thread_desc);
    fprintf(out, "%10s %10s %8s %9s %10s %8s %11s %10s  %s\n", "thread", "on-cpu ms", "samples", "switches", "preempted",
           "wakeups", "wait stacks", "waited ms", "woken most by");
    /* Only threads named by a sample, wake-up or lifecycle event (pid known) are the target's (or a followed
     * child's); the rest are other processes' threads seen switching on and off, counted in one line. */
    int others = 0;
    double others_ms = 0;
    for (int i = 0; i < r->nthreads; i++) {
        const Thread *t = &r->threads[i];
        if (!t->pid) { others++; others_ms += t->on_ns / 1e6; continue; }
        int best = 0;
        for (int w = 1; w < MAX_WAKERS; w++)
            if (t->wakers[w].count > t->wakers[best].count) best = w;
        fprintf(out, "%10llu %10.2f %8llu %9llu %10llu %8llu %11llu %10.2f  ", (unsigned long long)t->tid, t->on_ns / 1e6,
               (unsigned long long)t->samples, (unsigned long long)t->switches_out,
               (unsigned long long)t->preempted, (unsigned long long)t->wakeups,
               (unsigned long long)t->wait_samples, t->waited_ns / 1e6);
        if (t->wakers[best].count) {
            /* a waker of another process is told by its stored pid */
            bool known = t->wakers[best].pid && t->wakers[best].pid == r->pid;
            if (t->wakers[best].pid && !known)
                for (int k = 0; k < r->nthreads; k++)
                    if (r->threads[k].pid == t->wakers[best].pid) known = true; /* a followed child */
            fprintf(out, "thread %llu (%llu)%s\n", (unsigned long long)t->wakers[best].tid,
                   (unsigned long long)t->wakers[best].count, known ? "" : ", other process");
        } else {
            fprintf(out, "-\n");
        }
    }
    if (others) fprintf(out, "other processes: %d threads not listed, %.2f ms on-cpu\n", others, others_ms);
    if (r->sites_dropped) fprintf(out, "wait stacks beyond the table: %llu\n", (unsigned long long)r->sites_dropped);
    for (int i = 0; i < r->nthreads; i++)
        if (r->threads[i].wakers_dropped)
            fprintf(out, "thread %llu: %llu wake-ups from wakers beyond the table\n",
                   (unsigned long long)r->threads[i].tid, (unsigned long long)r->threads[i].wakers_dropped);
    if (r->threads_dropped) fprintf(out, "threads evicted or beyond the table: %llu\n", (unsigned long long)r->threads_dropped);
    fprintf(out, "total on-cpu time of the target %.3f s; at %u Hz that predicts about %.0f samples, got %llu\n", cpu_s, r->rate_hz,
           cpu_s * r->rate_hz, (unsigned long long)r->on_cpu_samples);
    fprintf(out, "context switches: %llu, wake-ups: %llu (%llu from interrupts)\n", (unsigned long long)r->switches,
           (unsigned long long)r->wakeups, (unsigned long long)r->wakeups_in_interrupt);

    fprintf(out, "\n== modules seen ==\n");
    fprintf(out, "loaded: %llu, unloaded: %llu; processes created: %llu, exited: %llu, exec: %llu\n",
           (unsigned long long)r->module_loads, (unsigned long long)r->module_unloads,
           (unsigned long long)r->procs_created, (unsigned long long)r->procs_exited,
           (unsigned long long)r->execs);
    for (int i = 0; i < r->nmodules; i++) {
        const Module *m = &r->modules[i];
        char idtext[2 * MODULE_ID_MAX + 16];
        module_id_text(m, idtext, sizeof idtext);
        fprintf(out, "  pid %-6u 0x%012llx + 0x%-9llx %s%s%s%s\n", m->pid, (unsigned long long)m->base,
               (unsigned long long)m->size, m->path[0] ? m->path : "(no path)",
               (m->flags & MODULE_SHARED_CACHE) ? " [shared cache]" : "", idtext,
               m->unloaded_ns ? " [unloaded]" : "");
    }
    if (r->modules_dropped) fprintf(out, "modules beyond the table: %llu\n", (unsigned long long)r->modules_dropped);
}

bool prof_report_stopped(void)
{
    return g_rep.stopped != 0;
}

void prof_report_reset(void)
{
    memset(&g_rep, 0, sizeof g_rep);
}

