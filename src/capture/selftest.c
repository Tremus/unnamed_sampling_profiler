/* The selftest's runs and claims (selftest.h). Platform-neutral: only
 * the Backend interface and the event stream. Fixed tables: this is a
 * diagnostic, a full table is counted and reported, never grown. */
#define _POSIX_C_SOURCE 200809L
#include "capture/selftest.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_thread.h"
#include "base/os_time.h"
#include "capture/events.h"

#define ST_THREADS 512
#define ST_WAKERS  8
#define ST_SITES   512
#define ST_MODS    64

#define TRIGGER_EVERY_MS 100u
#define TRIGGER_FOR_MS   2000u
#define DRAIN_MS         5000u /* after stop: the stream must end within this */

typedef struct {
    uint64_t tid;
    uint64_t count;
} StWaker;

typedef struct {
    uint64_t tid;
    uint32_t pid;
    uint64_t on_since; /* 0: off CPU or unknown */
    uint64_t on_ns;
    bool     switched; /* a switch of it seen (else it ran from the start) */
    uint16_t out_reason; /* SwitchReason of its last switch-out */
    uint64_t samples, wait_samples;
    uint64_t wait_known_ns, wait_begin; /* known wait time, earliest begin (0: none) */
    uint64_t hits[ST_FN_COUNT]; /* samples of either kind with a frame in the function */
    uint64_t wakeups, wakeups_intr;
    StWaker  wakers[ST_WAKERS]; /* outside interrupts */
    uint64_t wakers_over;
} StThread;

typedef struct {
    uint64_t hash, count, ns, tid;
    uint32_t fnmask;
    StLeaf   leaf;
} StSite;

typedef struct {
    uint32_t pid;
    uint64_t base;
    bool     at_start, live;
} StMod;

typedef struct {
    const SelftestEnv *env;
    uint32_t pid, rate_hz, started_rate;
    StThread th[ST_THREADS];
    int      nth;
    uint64_t th_over;
    StSite   sites[ST_SITES];
    int      nsites;
    uint64_t sites_over;
    StMod    mods[ST_MODS];
    int      nmods;
    uint64_t on_cpu, on_cpu_target, on_cpu_hit, wait_samples, wait_target;
    uint64_t wait_preempted; /* the target's wait samples after a preemption */
    uint64_t sin, sqrt;
    uint64_t switches, wakeups, lost, lost_kernel, samples_before_lost, samples_after_lost;
    uint64_t lost_stack, lost_stack_samples; /* LOST_STACK records, apart from lost: not a gap */
    uint64_t lost_on_cpu; /* of those, on-CPU samples (env->lost_on_cpu; 0 without it) */
    uint64_t execs_target, no_inspection, messages;
    bool     module_seen, module_at_start, module_from_stream;
    bool     started, stopped;
    uint32_t stop_reason;
    uint64_t t_first, t_last;
    uint64_t csw; /* the OS's count of the target's context switches, 0 unknown */
} StCheck;

typedef struct {
    const SelftestEnv *env;
    SelftestResult     res;
} StOut;

/* ------------------------------------------------------------- checking */

static StThread *thread_get(StCheck *c, uint64_t tid, uint32_t pid)
{
    if (!tid) return NULL;
    for (int i = 0; i < c->nth; i++)
        if (c->th[i].tid == tid) {
            if (pid && !c->th[i].pid) c->th[i].pid = pid;
            return &c->th[i];
        }
    if (c->nth == ST_THREADS) { c->th_over++; return NULL; }
    StThread *t = &c->th[c->nth++];
    memset(t, 0, sizeof *t);
    t->tid = tid;
    t->pid = pid;
    return t;
}

static void off_cpu(StThread *t, uint64_t now)
{
    if (t && t->on_since) {
        if (now > t->on_since) t->on_ns += now - t->on_since;
        t->on_since = 0;
    }
}

/* The workload function holding addr in process pid, or ST_FN_COUNT. */
static int func_of(const StCheck *c, uint32_t pid, uint64_t addr)
{
    for (int i = c->nmods - 1; i >= 0; i--) {
        const StMod *m = &c->mods[i];
        if (m->pid != pid || !m->live || addr < m->base) continue;
        uint64_t off = addr - m->base;
        for (int f = 0; f < ST_FN_COUNT; f++) {
            const StRange *r = &c->env->funcs[f];
            if (r->size && off >= r->offset && off - r->offset < r->size) return f;
        }
        return ST_FN_COUNT;
    }
    return ST_FN_COUNT;
}

static uint32_t fn_mask(const StCheck *c, const EventSample *s)
{
    uint32_t mask = 0;
    for (uint32_t i = 0; i < s->frame_count; i++) {
        int f = func_of(c, s->pid, s->frames[i]);
        if (f < ST_FN_COUNT) mask |= 1u << f;
    }
    if (s->lr) {
        int f = func_of(c, s->pid, s->lr);
        if (f < ST_FN_COUNT) mask |= 1u << f;
    }
    return mask;
}

static void add_site(StCheck *c, const EventSample *s, uint32_t mask)
{
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < s->frame_count; i++) h = (h ^ s->frames[i]) * 1099511628211ull;
    for (int i = 0; i < c->nsites; i++)
        if (c->sites[i].hash == h) {
            c->sites[i].count++;
            c->sites[i].ns += s->wait_ns;
            return;
        }
    if (c->nsites == ST_SITES) { c->sites_over++; return; }
    StSite *w = &c->sites[c->nsites++];
    memset(w, 0, sizeof *w);
    w->hash = h;
    w->count = 1;
    w->ns = s->wait_ns;
    w->tid = s->tid;
    w->fnmask = mask;
    w->leaf = s->frame_count && c->env->leaf ? c->env->leaf(c->env->ctx, s->frames[0]) : ST_LEAF_OTHER;
}

static void note_waker(StThread *t, uint64_t tid)
{
    for (int i = 0; i < ST_WAKERS; i++) {
        if (t->wakers[i].count && t->wakers[i].tid == tid) { t->wakers[i].count++; return; }
        if (!t->wakers[i].count) { t->wakers[i].tid = tid; t->wakers[i].count = 1; return; }
    }
    t->wakers_over++;
}

static bool in_bounds(const RecordHeader *h, size_t fixed, size_t extra)
{
    return h->size >= fixed && extra <= h->size - fixed;
}

static void on_module(StCheck *c, const EventModule *m, bool loaded)
{
    if (m->flags & MODULE_SHARED_CACHE) return;
    if (!loaded) {
        for (int i = c->nmods - 1; i >= 0; i--)
            if (c->mods[i].pid == m->pid && c->mods[i].base == m->base && c->mods[i].live) c->mods[i].live = false;
        return;
    }
    if (m->id_kind == MODULE_ID_NONE || m->id_kind != c->env->id_kind || m->id_len != c->env->id_len ||
        memcmp(m->id, c->env->id, m->id_len) != 0) return;
    if (m->pid == c->pid) {
        c->module_seen = true;
        if (m->flags & MODULE_AT_START) c->module_at_start = true;
        else c->module_from_stream = true;
    }
    if (c->nmods == ST_MODS) return;
    StMod *d = &c->mods[c->nmods++];
    d->pid = m->pid;
    d->base = m->base;
    d->at_start = (m->flags & MODULE_AT_START) != 0;
    d->live = true;
}

static void on_event(StCheck *c, const RecordHeader *h)
{
    uint64_t now = 0;
    if (h->size >= sizeof(RecordHeader) + 8 && h->type < 0x100) {
        memcpy(&now, (const uint8_t *)h + sizeof *h, 8);
        if (!c->t_first) c->t_first = now;
        c->t_last = now;
    }
    switch (h->type) {
    case EVENT_SAMPLE: {
        const EventSample *s = (const EventSample *)(const void *)h;
        if (h->size < sizeof *s || s->frame_count > STACK_FRAMES_MAX ||
            !in_bounds(h, sizeof *s, (size_t)s->frame_count * 8))
            return;
        StThread *t = thread_get(c, s->tid, s->pid);
        uint32_t mask = fn_mask(c, s);
        if (t)
            for (int f = 0; f < ST_FN_COUNT; f++)
                if (mask & (1u << f)) t->hits[f]++;
        if (s->kind == SAMPLE_WAIT) {
            c->wait_samples++;
            if (s->pid == c->pid) {
                c->wait_target++;
                /* Windows sends one at every switch-in, a preempted thread's
                 * too (its wait is the time it stood ready) */
                if (c->env->waits_at_every_switch_in && t && t->out_reason == SWITCH_PREEMPTED) c->wait_preempted++;
            }
            if (t) t->wait_samples++;
            if (t && !(s->flags & SAMPLE_WAIT_UNKNOWN)) {
                uint64_t begin = s->time_ns > s->wait_ns ? s->time_ns - s->wait_ns : 1;
                t->wait_known_ns += s->wait_ns;
                if (!t->wait_begin || begin < t->wait_begin) t->wait_begin = begin;
            }
            if (!(s->flags & SAMPLE_WAIT_UNKNOWN)) add_site(c, s, mask);
        } else {
            c->on_cpu++;
            if (t) t->samples++;
            if (s->pid == c->pid) {
                if (c->lost) c->samples_after_lost++;
                else c->samples_before_lost++;
                c->on_cpu_target++;
                if (mask) c->on_cpu_hit++;
                /* a sample in both (a frameless leaf's lr) counts for the leaf */
                if (mask & (1u << ST_FN_BURN_SQRT)) c->sqrt++;
                else if (mask & (1u << ST_FN_BURN_SIN)) c->sin++;
            }
        }
        break;
    }
    case EVENT_CONTEXT_SWITCH: {
        const EventContextSwitch *e = (const EventContextSwitch *)(const void *)h;
        if (h->size < sizeof *e) return;
        c->switches++;
        if (e->out_tid) {
            /* switched out with no switch seen before: on the CPU since the
             * capture began (a thread running at an attach) */
            StThread *t = thread_get(c, e->out_tid, 0);
            if (c->env->on_cpu_from_start && t && !t->switched && !t->on_since)
                t->on_since = c->t_first ? c->t_first : 1;
            off_cpu(t, e->time_ns);
            if (t) {
                t->switched = true;
                t->out_reason = e->reason;
            }
        }
        if (e->in_tid) {
            StThread *t = thread_get(c, e->in_tid, 0);
            if (t) {
                t->on_since = e->time_ns ? e->time_ns : 1;
                t->switched = true;
            }
        }
        break;
    }
    case EVENT_WAKEUP: {
        const EventWakeup *w = (const EventWakeup *)(const void *)h;
        if (h->size < sizeof *w) return;
        c->wakeups++;
        StThread *t = thread_get(c, w->woken_tid, w->woken_pid);
        if (!t) return;
        t->wakeups++;
        if (w->flags & WAKEUP_IN_INTERRUPT) t->wakeups_intr++;
        else note_waker(t, w->waker_tid);
        break;
    }
    case EVENT_THREAD_CREATED: {
        const EventThreadCreated *e = (const EventThreadCreated *)(const void *)h;
        if (h->size >= sizeof *e) thread_get(c, e->tid, e->pid);
        break;
    }
    case EVENT_THREAD_EXITED: {
        const EventThreadExited *e = (const EventThreadExited *)(const void *)h;
        if (h->size >= sizeof *e) off_cpu(thread_get(c, e->tid, e->pid), e->time_ns);
        break;
    }
    case EVENT_PROCESS_EXEC: {
        const EventProcessExec *e = (const EventProcessExec *)(const void *)h;
        if (h->size < sizeof *e || e->pid != c->pid) return;
        c->execs_target++;
        /* the image is replaced: its old modules are gone */
        for (int i = 0; i < c->nmods; i++)
            if (c->mods[i].pid == e->pid) c->mods[i].live = false;
        break;
    }
    case EVENT_MODULE_LOADED:
    case EVENT_MODULE_UNLOADED: {
        const EventModule *m = (const EventModule *)(const void *)h;
        if (h->size < sizeof *m || m->path_len > PATH_LEN_MAX || !in_bounds(h, sizeof *m, m->path_len)) return;
        on_module(c, m, h->type == EVENT_MODULE_LOADED);
        break;
    }
    case EVENT_LOST: {
        const EventLost *l = (const EventLost *)(const void *)h;
        if (h->size < sizeof *l) return;
        if (l->flags & LOST_STACK) { /* samples whose user stack never came (Windows): no "no loss" fail */
            c->lost_stack++;
            c->lost_stack_samples += l->count;
            return;
        }
        c->lost++;
        if (l->flags & LOST_IN_KERNEL) c->lost_kernel++;
        break;
    }
    case EVENT_CAPTURE_STARTED: {
        const EventCaptureStarted *e = (const EventCaptureStarted *)(const void *)h;
        if (h->size < sizeof *e) return;
        c->started = true;
        c->rate_hz = c->started_rate = e->rate_hz;
        break;
    }
    case EVENT_CAPTURE_STATE: {
        const EventCaptureState *e = (const EventCaptureState *)(const void *)h;
        if (h->size >= sizeof *e) c->rate_hz = e->rate_hz;
        break;
    }
    case EVENT_CAPTURE_STOPPED: {
        const EventCaptureStopped *e = (const EventCaptureStopped *)(const void *)h;
        if (h->size < sizeof *e) return;
        c->stopped = true;
        c->stop_reason = e->reason;
        break;
    }
    case EVENT_MESSAGE: {
        const EventMessage *m = (const EventMessage *)(const void *)h;
        if (h->size < sizeof *m || m->text_len > MESSAGE_LEN_MAX || !in_bounds(h, sizeof *m, m->text_len)) return;
        c->messages++;
        if (m->code == MESSAGE_NO_INSPECTION && m->pid == c->pid) c->no_inspection++;
        fprintf(c->env->out, "  message (severity %u, code %u, pid %u): %.*s\n", m->severity, m->code, m->pid,
                (int)m->text_len, m->text);
        break;
    }
    default: break;
    }
}

static void feed(StCheck *c, const uint8_t *buf, size_t len)
{
    size_t off = 0;
    while (len - off >= sizeof(RecordHeader)) {
        RecordHeader h;
        memcpy(&h, buf + off, sizeof h);
        if (h.size < sizeof h || h.size > len - off || h.size % RECORD_ALIGN) break; /* malformed: stop */
        on_event(c, (const RecordHeader *)(const void *)(buf + off));
        off += h.size;
    }
}

/* -------------------------------------------------------------- claims */

static void say(StOut *o, int verdict, const char *name, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void say(StOut *o, int verdict, const char *name, const char *fmt, ...)
{
    static const char *const tag[] = { "FAIL", "PASS", "SKIP" };
    FILE *f = o->env->out;
    fprintf(f, "  %-4s  %-12s ", tag[verdict], name);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fprintf(f, "\n");
    fflush(f);
    if (verdict == 1) o->res.passed++;
    else if (verdict == 0) o->res.failed++;
    else o->res.skipped++;
}

#define V_FAIL 0
#define V_PASS 1
#define V_SKIP 2

static const StThread *top_thread(const StCheck *c, StFunc f, const StThread *not)
{
    const StThread *best = NULL;
    for (int i = 0; i < c->nth; i++) {
        const StThread *t = &c->th[i];
        if (t->pid != c->pid || t == not || !t->hits[f]) continue;
        if (!best || t->hits[f] > best->hits[f]) best = t;
    }
    return best;
}

static void claim_samples(StOut *o, const StCheck *c)
{
    uint64_t ns = 0;
    for (int i = 0; i < c->nth; i++)
        if (c->th[i].pid == c->pid) ns += c->th[i].on_ns;
    double predicted = (double)ns / 1e9 * c->rate_hz;
    double ratio = predicted > 0 ? (double)c->on_cpu_target / predicted : 0;
    bool ok = predicted >= 50 && ratio >= 0.90 && ratio <= 1.10;
    say(o, ok ? V_PASS : V_FAIL, "samples", "%llu on-CPU samples received, %.0f predicted from %.1f ms on CPU at %u Hz "
        "(ratio %.3f; want 0.90-1.10, at least 50 predicted)", (unsigned long long)c->on_cpu_target, predicted,
        (double)ns / 1e6, c->rate_hz, ratio);
}

static void claim_profile(StOut *o, const StCheck *c)
{
    double r = c->sqrt ? (double)c->sin / (double)c->sqrt : 0;
    bool ok = c->sin + c->sqrt >= 40 && r >= 2.4 && r <= 3.9;
    say(o, ok ? V_PASS : V_FAIL, "profile", "burn_sin %llu, burn_sqrt %llu samples: ratio %.2f (want 2.4-3.9, 3 by "
        "construction)", (unsigned long long)c->sin, (unsigned long long)c->sqrt, r);
}

static void claim_wakeups(StOut *o, const StCheck *c, const StThread *cb, const StThread *wt)
{
    if (!cb || !wt) {
        say(o, V_FAIL, "wake-ups", "the %s thread was not found from its stacks", !cb ? "callback" : "waiter");
        return;
    }
    uint64_t by_cb = 0;
    for (int i = 0; i < ST_WAKERS; i++)
        if (wt->wakers[i].count && wt->wakers[i].tid == cb->tid) by_cb = wt->wakers[i].count;
    bool ok = wt->wakeups >= 20 && by_cb * 10 >= wt->wakeups * 9;
    say(o, ok ? V_PASS : V_FAIL, "wake-ups", "waiter thread %llu woken %llu times, %llu of them by the callback "
        "thread %llu (want at least 20, at least 90%% by the callback)", (unsigned long long)wt->tid,
        (unsigned long long)wt->wakeups, (unsigned long long)by_cb, (unsigned long long)cb->tid);
    (void)c;
}

static void claim_interrupts(StOut *o, const StThread *cb)
{
    if (!cb) {
        say(o, V_FAIL, "interrupts", "the callback thread was not found from its stacks");
        return;
    }
    bool ok = cb->wakeups >= 20 && cb->wakeups_intr * 10 >= cb->wakeups * 8;
    say(o, ok ? V_PASS : V_FAIL, "interrupts", "callback thread woken %llu times, %llu flagged as from an interrupt "
        "(want at least 20, at least 80%%)", (unsigned long long)cb->wakeups, (unsigned long long)cb->wakeups_intr);
}

static int cmp_site(const void *a, const void *b)
{
    const StSite *x = a, *y = b;
    if (x->ns != y->ns) return x->ns < y->ns ? 1 : -1;
    return x->hash < y->hash ? -1 : x->hash > y->hash;
}

static const char *leaf_name(StLeaf l)
{
    return l == ST_LEAF_CONDWAIT ? "condition wait" : l == ST_LEAF_SLEEP ? "sleep" : "other";
}

static const char *fn_names(uint32_t mask)
{
    static char buf[64];
    static const char *const names[ST_FN_COUNT] = { "burn_sin", "burn_sqrt", "callback", "waiter" };
    buf[0] = 0;
    for (int f = 0; f < ST_FN_COUNT; f++)
        if (mask & (1u << f)) {
            if (buf[0]) strcat(buf, "+");
            strcat(buf, names[f]);
        }
    return buf[0] ? buf : "no workload frame";
}

static void claim_wait_stacks(StOut *o, StCheck *c)
{
    qsort(c->sites, (size_t)c->nsites, sizeof c->sites[0], cmp_site);
    bool cond = false, sleep = false;
    double sleep_mean = 0;
    for (int i = 0; i < c->nsites && i < 2; i++) {
        const StSite *s = &c->sites[i];
        if (s->leaf == ST_LEAF_CONDWAIT && (s->fnmask & (1u << ST_FN_WAITER))) cond = true;
        if (s->leaf == ST_LEAF_SLEEP && (s->fnmask & (1u << ST_FN_CALLBACK))) {
            sleep = true;
            sleep_mean = (double)s->ns / (double)s->count;
        }
    }
    for (int i = 0; i < c->nsites && i < 4; i++) {
        const StSite *s = &c->sites[i];
        fprintf(o->env->out, "        wait stack %d: %.1f ms over %llu waits, thread %llu, leaf %s, under %s\n", i + 1,
                (double)s->ns / 1e6, (unsigned long long)s->count, (unsigned long long)s->tid, leaf_name(s->leaf),
                fn_names(s->fnmask));
    }
    const SelftestEnv *e = o->env;
    bool mean_ok = sleep && sleep_mean >= (double)e->sleep_min_ns && sleep_mean <= (double)e->sleep_max_ns;
    say(o, cond && mean_ok ? V_PASS : V_FAIL, "wait stacks", "top two by wait time: waiter's condition wait %s, "
        "callback's sleep %s (mean %.2f ms, want %.2f-%.2f ms)", cond ? "yes" : "NO", sleep ? "yes" : "NO",
        sleep_mean / 1e6, (double)e->sleep_min_ns / 1e6, (double)e->sleep_max_ns / 1e6);
}

static void claim_module(StOut *o, const StCheck *c)
{
    bool ok = c->module_seen && c->on_cpu_target && c->on_cpu_hit * 10 >= c->on_cpu_target * 8;
    say(o, ok ? V_PASS : V_FAIL, "module", "workload module (by id) %s in the target; %llu of %llu on-CPU samples "
        "in a workload function (want at least 80%%)", c->module_seen ? "loaded" : "NOT seen",
        (unsigned long long)c->on_cpu_hit, (unsigned long long)c->on_cpu_target);
}

static void claim_stopped(StOut *o, const StCheck *c)
{
    bool ok = c->stopped && (c->stop_reason == STOP_TARGET_EXITED || c->stop_reason == STOP_REQUESTED);
    say(o, ok ? V_PASS : V_FAIL, "stopped", c->stopped ? "capture stopped, reason %u (want 1 or 2)" :
        "no EVENT_CAPTURE_STOPPED (reason %u)", c->stop_reason);
}

/* What the workload can produce bounds the waits and switches (selftest.h). */
static void claims_bounds(StOut *o, const StCheck *c, StRun run)
{
    const SelftestEnv *e = o->env;
    const StThread *worst = NULL;
    double worst_ratio = 0;
    for (int i = 0; i < c->nth; i++) {
        const StThread *t = &c->th[i];
        if (t->pid != c->pid || !t->wait_begin) continue;
        uint64_t room = (c->t_last > t->wait_begin ? c->t_last - t->wait_begin : 0) + 1000000u;
        double r = (double)t->wait_known_ns / (double)room;
        if (!worst || r > worst_ratio) { worst = t; worst_ratio = r; }
    }
    bool time_ok = worst_ratio <= 1.0;
    uint64_t span = c->t_last > c->t_first ? c->t_last - c->t_first : 0;
    bool rated = run != ST_RUN_LOST && e->sleep_min_ns;
    uint64_t rate_max = rated ? 4 * (span / e->sleep_min_ns) + 100 : 0;
    uint64_t csw_max = c->csw ? c->csw + c->csw / 50 + 64 : 0;
    /* the cycle bounds blocking waits: those after a preemption are not its */
    uint64_t blocking = c->wait_target - c->wait_preempted;
    bool ok = time_ok && (!rated || blocking <= rate_max) && (!c->csw || c->wait_target <= csw_max);
    char by_rate[128] = "", by_csw[96] = "";
    if (rated && c->wait_preempted)
        snprintf(by_rate, sizeof by_rate, "; %llu after a preemption, the other %llu at most %llu by the workload's "
                 "cycle", (unsigned long long)c->wait_preempted, (unsigned long long)blocking,
                 (unsigned long long)rate_max);
    else if (rated)
        snprintf(by_rate, sizeof by_rate, "; at most %llu by the workload's cycle", (unsigned long long)rate_max);
    if (c->csw)
        snprintf(by_csw, sizeof by_csw, "; at most %llu by the OS's %llu context switches", (unsigned long long)csw_max,
                 (unsigned long long)c->csw);
    say(o, ok ? V_PASS : V_FAIL, "wait bound", "%llu wait samples of the target in %.2f s%s%s; known wait time of "
        "thread %llu is %.3f of the time it could have waited (want at most 1)", (unsigned long long)c->wait_target,
        (double)span / 1e9, by_rate, by_csw, worst ? (unsigned long long)worst->tid : 0ull, worst_ratio);
    if (!c->csw) {
        say(o, V_SKIP, "switch bound", "%llu switches; the OS's count of the target's context switches is not known",
            (unsigned long long)c->switches);
        return;
    }
    uint64_t sw_max = 2 * c->csw + c->csw / 25 + 64;
    say(o, c->switches <= sw_max ? V_PASS : V_FAIL, "switch bound", "%llu switches with the target on a side, at most "
        "%llu by the OS's %llu context switches of the target", (unsigned long long)c->switches,
        (unsigned long long)sw_max, (unsigned long long)c->csw);
}

/* A RATE_HZ_MAX request runs at the backend's top rate, and delivers it. */
static void claim_rate(StOut *o, const StCheck *c)
{
    uint64_t ns = 0;
    for (int i = 0; i < c->nth; i++)
        if (c->th[i].pid == c->pid) ns += c->th[i].on_ns;
    uint32_t top = o->env->rate_top_hz;
    double real = o->env->rate_top_real_hz > 0 ? o->env->rate_top_real_hz : (double)top;
    double predicted = (double)ns / 1e9 * real;
    /* taken: delivered, plus those given up without a user stack (whether
     * the system samples at the rate it reports, not stack delivery) */
    uint64_t taken = c->on_cpu_target + c->lost_on_cpu;
    double ratio = predicted > 0 ? (double)taken / predicted : 0;
    double delivered = predicted > 0 ? (double)c->on_cpu_target / predicted : 0;
    bool ok = c->started_rate == top && predicted >= 50 && ratio >= 0.95;
    say(o, ok ? V_PASS : V_FAIL, "rate", "%u Hz asked, %u Hz in effect (want %u); %llu on-CPU samples taken (%llu "
        "delivered + %llu on-CPU dropped without a user stack) against %.0f at %.1f Hz (ratio %.3f, want at least 0.95; "
        "delivered alone %.3f)", RATE_HZ_MAX, c->started_rate, top, (unsigned long long)taken,
        (unsigned long long)c->on_cpu_target, (unsigned long long)c->lost_on_cpu, predicted, real, ratio,
        delivered);
}

static void claims_launch(StOut *o, StCheck *c, StRun run)
{
    const StThread *cb = top_thread(c, ST_FN_CALLBACK, NULL);
    const StThread *wt = top_thread(c, ST_FN_WAITER, cb);
    claim_samples(o, c);
    if (run == ST_RUN_10K && o->env->rate_top_hz) claim_rate(o, c);
    claim_profile(o, c);
    claim_wakeups(o, c, cb, wt);
    claim_interrupts(o, cb);
    claim_wait_stacks(o, c);
    claim_module(o, c);
    if (o->env->loss_every_run)
        say(o, V_SKIP, "no loss", "this backend reports a loss in every capture (%llu records)",
            (unsigned long long)c->lost);
    else
        say(o, c->lost == 0 ? V_PASS : V_FAIL, "no loss", "%llu lost-events records (want 0)",
            (unsigned long long)c->lost);
    claim_stopped(o, c);
}

static void claims_lost(StOut *o, const StCheck *c)
{
    say(o, c->samples_before_lost ? V_PASS : V_FAIL, "before loss", "%llu on-CPU samples of the target before the "
        "first lost record (want some: the target ran and was decoded before the stall)",
        (unsigned long long)c->samples_before_lost);
    say(o, c->lost_kernel ? V_PASS : V_FAIL, "lost record", "%llu lost-events records, %llu from the kernel buffer "
        "(want at least 1)", (unsigned long long)c->lost, (unsigned long long)c->lost_kernel);
    say(o, c->samples_after_lost ? V_PASS : V_FAIL, "after loss", "%llu on-CPU samples of the target after the first "
        "lost record (want some: the capture goes on)", (unsigned long long)c->samples_after_lost);
    claim_stopped(o, c);
}

static void claims_attach(StOut *o, const StCheck *c)
{
    const SelftestEnv *e = o->env;
    if (e->attach_refused)
        say(o, c->no_inspection ? V_PASS : V_FAIL, "refused", "MESSAGE_NO_INSPECTION for the target: %s (the "
            "target must refuse its task port)", c->no_inspection ? "yes" : "NO");
    else
        say(o, V_SKIP, "refused", "this backend's attach target does not refuse inspection");
    if (e->trigger)
        say(o, c->execs_target >= 2 ? V_PASS : V_FAIL, "exec", "%llu exec events for the target (want 2: the "
            "attach's and the workload's own)", (unsigned long long)c->execs_target);
    else
        say(o, V_SKIP, "exec", "no trigger: the target does not exec");
    bool mod_ok = c->module_seen && (!e->attach_refused || (c->module_from_stream && !c->module_at_start));
    say(o, mod_ok ? V_PASS : V_FAIL, "own module", "workload module (by id): %s%s%s; %llu of %llu on-CPU samples "
        "in a workload function", c->module_seen ? "found" : "NOT found",
        c->module_from_stream ? ", from the trace stream" : "", c->module_at_start ? ", at attach" : "",
        (unsigned long long)c->on_cpu_hit, (unsigned long long)c->on_cpu_target);
    claim_samples(o, c);
    say(o, c->wait_target ? V_PASS : V_FAIL, "wait stacks", "%llu wait stacks of the target (want some)",
        (unsigned long long)c->wait_target);
    claim_stopped(o, c);
}

/* ---------------------------------------------------------------- runs */

static uint64_t mono_ms(void) { return os_mono_ms(); }

static void sleep_ms(uint32_t ms) { os_sleep_ms(ms); }

static bool interrupted(const SelftestEnv *e) { return e->interrupted && *e->interrupted; }

static uint8_t g_buf[RECORD_SIZE_MAX];

static const char *status_text(BackendStatus st)
{
    switch (st) {
    case BACKEND_OK:              return "ok";
    case BACKEND_END:             return "end";
    case BACKEND_ERR_INVALID:     return "invalid";
    case BACKEND_ERR_STATE:       return "state";
    case BACKEND_ERR_PERMISSION:  return "permission";
    case BACKEND_ERR_IN_USE:      return "session in use";
    case BACKEND_ERR_NO_PROCESS:  return "no process";
    case BACKEND_ERR_LAUNCH:      return "launch failed";
    case BACKEND_ERR_SYSTEM:      return "system error";
    case BACKEND_ERR_UNSUPPORTED: return "unsupported";
    }
    return "?";
}

/* Poll until the stream ends; the first poll's stream goes to c (NULL: dropped). */
static bool drain_to_end(Backend *b, StCheck *c, uint32_t ms)
{
    uint64_t end = mono_ms() + ms;
    for (;;) {
        size_t len = 0;
        BackendStatus st = b->ops->poll(b, g_buf, sizeof g_buf, &len, 10);
        if (c && len) feed(c, g_buf, len);
        if (st == BACKEND_END) return true;
        if (st != BACKEND_OK || mono_ms() >= end) return false;
    }
}

/* The status, and the failing call and errno when the env knows them. */
static const char *start_why(const SelftestEnv *e, const Backend *b, BackendStatus st)
{
    static char buf[320];
    char detail[256] = "";
    if (b && e->start_error) e->start_error(e->ctx, b, detail, sizeof detail);
    snprintf(buf, sizeof buf, "%s%s%s", status_text(st), detail[0] ? ": " : "", detail);
    return buf;
}

static const char *run_title(const SelftestEnv *e, StRun run)
{
    static char buf[96];
    switch (run) {
    case ST_RUN_1K: return "launch, 1000 Hz, wait stacks";
    case ST_RUN_10K:
        if (!e->rate_top_hz) return "launch, 10000 Hz, wait stacks";
        snprintf(buf, sizeof buf, "launch, 10000 Hz asked (%u Hz expected in effect), wait stacks", e->rate_top_hz);
        return buf;
    case ST_RUN_LOST: return "forced lost events: small trace buffer, reading stalled mid-run";
    case ST_RUN_ATTACH:
        return e->attach_refused ? "attach to a process that refuses debuggers" : "attach to a running process";
    default: return "?";
    }
}

/* Returns 3 when the session is in use, else 0. */
static int do_run(StOut *o, StCheck *c, StRun run)
{
    const SelftestEnv *e = o->env;
    FILE *f = e->out;
    fprintf(f, "\n== %s ==\n", run_title(e, run));
    LaunchSpec spec;
    memset(&spec, 0, sizeof spec);
    const char *why = "no workload";
    if (!e->workload(e->ctx, run, &spec, &why)) {
        say(o, V_SKIP, "run", "%s", why);
        return 0;
    }
    /* The workload's user (LaunchSpec.user) is the user the capture serves. */
    CaptureConfig cfg = { run == ST_RUN_1K || run == ST_RUN_ATTACH ? 1000u : 10000u, CAPTURE_WAIT_STACKS, spec.user };
    BackendStatus st = BACKEND_OK;
    uint32_t pid = 0;
    Backend *b = NULL;

    if (run == ST_RUN_ATTACH) {
        /* Start it through a launch (as the user, held until traced), end that
         * capture at once, then attach to the running process. */
        Backend *l = e->create(e->ctx, run, &st);
        if (!l) {
            say(o, V_FAIL, "backend", "could not create the launching backend: %s", status_text(st));
            return 0;
        }
        CaptureConfig lc = { RATE_HZ_MIN, 0, spec.user };
        st = l->ops->launch(l, &lc, &spec, &pid);
        const char *why = st == BACKEND_OK ? "" : start_why(e, l, st);
        if (st == BACKEND_OK && e->started) e->started(e->ctx, pid);
        if (st == BACKEND_OK) {
            l->ops->stop(l);
            if (!drain_to_end(l, NULL, DRAIN_MS)) fprintf(f, "  note: the launching capture did not end in time\n");
        }
        l->ops->destroy(l);
        if (st != BACKEND_OK) {
            say(o, V_FAIL, "launch", "the attach target could not be started: %s", why);
            return st == BACKEND_ERR_IN_USE ? 3 : 0;
        }
        b = e->create(e->ctx, run, &st);
        if (b) st = b->ops->attach(b, &cfg, pid);
    } else {
        b = e->create(e->ctx, run, &st);
        if (b) st = b->ops->launch(b, &cfg, &spec, &pid);
        if (b && st == BACKEND_OK && e->started) e->started(e->ctx, pid);
    }
    if (!b || st != BACKEND_OK) {
        say(o, V_FAIL, run == ST_RUN_ATTACH ? "attach" : "launch", "%s", start_why(e, b, st));
        if (b) b->ops->destroy(b);
        if (pid && e->reap) e->reap(e->ctx, pid);
        return st == BACKEND_ERR_IN_USE ? 3 : 0;
    }

    memset(c, 0, sizeof *c);
    c->env = e;
    c->pid = pid;
    c->rate_hz = cfg.rate_hz;
    uint64_t t0 = mono_ms(), next_trigger = t0;
    bool stalled = run != ST_RUN_LOST || !e->stall_ms;
    bool stop_sent = false, ended = false, was_interrupted = false;
    uint64_t give_up = 0;
    for (;;) {
        size_t len = 0;
        st = b->ops->poll(b, g_buf, sizeof g_buf, &len, 10);
        if (len) feed(c, g_buf, len);
        if (st == BACKEND_END) { ended = true; break; }
        if (st != BACKEND_OK) {
            fprintf(f, "  poll failed: %s\n", status_text(st));
            break;
        }
        uint64_t now = mono_ms();
        if (!stalled && now - t0 >= e->stall_after_ms) {
            fprintf(f, "  read %llu ms (%llu on-CPU samples of the target), now not reading for %u ms\n",
                    (unsigned long long)(now - t0), (unsigned long long)c->on_cpu_target, e->stall_ms);
            sleep_ms(e->stall_ms);
            stalled = true;
            now = mono_ms();
        }
        if (run == ST_RUN_ATTACH && e->trigger && c->execs_target < 2 && now - t0 < TRIGGER_FOR_MS &&
            now >= next_trigger) {
            e->trigger(e->ctx, pid);
            next_trigger = now + TRIGGER_EVERY_MS;
        }
        if (!stop_sent && (now - t0 >= e->deadline_ms || interrupted(e))) {
            was_interrupted = interrupted(e);
            b->ops->stop(b);
            stop_sent = true;
            give_up = now + DRAIN_MS;
        }
        if (stop_sent && now >= give_up) break;
    }
    double secs = (double)(mono_ms() - t0) / 1e3;
    c->lost_on_cpu = e->lost_on_cpu ? e->lost_on_cpu(e->ctx, b) : 0;
    b->ops->destroy(b);
    if (e->reap) c->csw = e->reap(e->ctx, pid);
    for (int i = 0; i < c->nth; i++) {
        StThread *t = &c->th[i];
        /* samples and no switch at all: on the CPU the whole capture */
        if (e->on_cpu_from_start && !t->switched && !t->on_since && t->samples)
            t->on_since = c->t_first ? c->t_first : 1;
        off_cpu(t, c->t_last);
    }

    fprintf(f, "  target pid %u, %.2f s, %llu on-CPU and %llu wait samples (target: %llu, %llu), %llu switches, "
            "%llu wake-ups, %llu lost records, %llu samples dropped without a user stack (%llu records), "
            "stop reason %u%s\n", pid, secs, (unsigned long long)c->on_cpu,
            (unsigned long long)c->wait_samples, (unsigned long long)c->on_cpu_target,
            (unsigned long long)c->wait_target, (unsigned long long)c->switches, (unsigned long long)c->wakeups,
            (unsigned long long)c->lost, (unsigned long long)c->lost_stack_samples,
            (unsigned long long)c->lost_stack, c->stop_reason, stop_sent ? " (stopped by the selftest)" : "");
    if (c->th_over || c->sites_over)
        fprintf(f, "  tables full: %llu thread events, %llu wait stacks not counted\n",
                (unsigned long long)c->th_over, (unsigned long long)c->sites_over);
    if (was_interrupted) say(o, V_FAIL, "run", "interrupted");
    if (!ended) say(o, V_FAIL, "run", "the stream did not end");

    if (run == ST_RUN_LOST) claims_lost(o, c);
    else if (run == ST_RUN_ATTACH) claims_attach(o, c);
    else claims_launch(o, c, run);
    claims_bounds(o, c, run);
    return 0;
}

int selftest_run(const SelftestEnv *env, SelftestResult *res)
{
    StOut o;
    memset(&o, 0, sizeof o);
    o.env = env;
    FILE *f = env->out;
    fprintf(f, "profiler-helper selftest\n");
    fprintf(f, "system: %s\n", env->system ? env->system : "unknown");
    fprintf(f, "backend: %s\n", env->backend_name ? env->backend_name : "?");
    StCheck *c = calloc(1, sizeof *c);
    if (!c) {
        fprintf(f, "out of memory\n");
        return 1;
    }
    int rc = 0;
    for (int r = 0; r < ST_RUN_COUNT && !interrupted(env); r++) {
        if (do_run(&o, c, (StRun)r) == 3) {
            o.res.session_in_use = true;
            fprintf(f, "\nSESSION IN USE: another tool holds the system trace session. Stop it and run again.\n");
            rc = 3;
            break;
        }
    }
    free(c);
    if (interrupted(env) && rc == 0) {
        fprintf(f, "\ninterrupted\n");
        o.res.failed++;
    }
    if (rc == 0) {
        fprintf(f, "\nsystem: %s\nRESULT: %s (%d passed, %d failed, %d skipped)\n", env->system ? env->system : "unknown",
                o.res.failed ? "FAIL" : "PASS", o.res.passed, o.res.failed, o.res.skipped);
        rc = o.res.failed ? 1 : 0;
    }
    fflush(f);
    if (res) *res = o.res;
    return rc;
}
