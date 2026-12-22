#include "capture/windows/etw_session.h"

#include <stdio.h>
#include <string.h>

/* Session sizes as in tools/spike/etw_spike.c. */
#define ETW_BUFFER_KB      1024u
#define ETW_BUFFERS_EXTRA  256u
#define ETW_FLUSH_S        1u
/* ERROR_NOT_ENOUGH_MEMORY: the ring, its lock or the consumer thread could not
 * be made. Not ETW_ERR_NO_SYSTEM_RESOURCES, which means "no logger slot". */
#define ETW_ERR_NO_MEMORY  8u

/* A ring entry: the record's header fields, then user_len bytes of payload
 * padded to 8. size 0 marks the rest of the ring as unused (wrap). */
typedef struct {
    uint32_t size;          /* the whole entry, a multiple of 8 */
    uint32_t user_len;
    uint64_t ts;
    uint32_t pid, tid;
    uint16_t provider;
    uint8_t  opcode, version;
    uint16_t header_flags, cpu;
} RingEnt;

#define PAD8(n) (((uint64_t)(n) + 7u) & ~(uint64_t)7u)

/* Numbers the sessions of this helper: profiler-<pid>-<n>. One backend at a
 * time starts a session, from the helper's thread. */
static uint32_t g_session_seq;

void etw_session_init(EtwSession *s, const EtwSys *sys)
{
    memset(s, 0, sizeof *s);
    s->sys = sys;
}

uint32_t etw_rate_in_effect(uint32_t hz)
{
    return hz > ETW_RATE_MAX_HZ ? ETW_RATE_MAX_HZ : hz;
}

uint32_t etw_interval_for(uint32_t hz)
{
    hz = etw_rate_in_effect(hz);
    if (hz == 0) return 0;
    if (hz == ETW_RATE_MAX_HZ) return ETW_INTERVAL_AT_MAX;
    uint32_t iv = (uint32_t)((10000000ull + hz / 2) / hz);
    return iv ? iv : 1;
}

static bool parse_u32(const char **p, char end, uint32_t *out)
{
    const char *s = *p;
    uint64_t v = 0;
    if (*s < '0' || *s > '9') return false;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (uint64_t)(*s - '0');
        if (v > 0xffffffffull) return false;
        s++;
    }
    if (*s != end) return false;
    *out = (uint32_t)v;
    *p = s;
    return true;
}

bool etw_session_name_parse(const char *name, uint32_t *pid)
{
    size_t n = strlen(ETW_SESSION_PREFIX);
    if (strncmp(name, ETW_SESSION_PREFIX, n) != 0) return false;
    const char *p = name + n;
    uint32_t a, b;
    if (!parse_u32(&p, '-', &a)) return false;
    p++;
    if (!parse_u32(&p, '\0', &b)) return false;
    *pid = a;
    return true;
}

static BackendStatus status_for(uint32_t err)
{
    switch (err) {
    case ETW_ERR_ACCESS_DENIED:
    case ETW_ERR_PRIVILEGE_NOT_HELD:  return BACKEND_ERR_PERMISSION;
    case ETW_ERR_NO_SYSTEM_RESOURCES: return BACKEND_ERR_IN_USE;
    default:                          return BACKEND_ERR_SYSTEM;
    }
}

static uint32_t logged(EtwSession *s, const char *step, uint32_t err, const char *detail)
{
    if (s->log) s->log(s->log_ctx, step, err, detail);
    if (err && !s->failed_step) {
        s->failed_step = step;
        s->err = err;
    }
    return err;
}

#define SYS (s->sys)
#define CTX (s->sys->ctx)
#define STEP(name, call)                                   \
    do {                                                   \
        if (logged(s, name, (call), NULL) != 0) goto fail; \
    } while (0)

/* ------------------------------------------------------------ stale sessions */

typedef struct {
    EtwSession *s;
    char        names[16][ETW_SESSION_NAME_MAX];
    uint32_t    n;
} StaleList;

static void stale_collect(void *arg, const char *name)
{
    StaleList *l = arg;
    uint32_t pid;
    if (!etw_session_name_parse(name, &pid) || l->n >= 16) return;
    if (pid == l->s->self_pid) {
        /* Ours but not this capture's: an earlier one whose stop failed. One
         * capture at a time per helper, so nothing else of ours runs. */
        if (!strcmp(name, l->s->name)) return;
    } else if (l->s->sys->pid_alive(l->s->sys->ctx, pid)) {
        return;
    }
    size_t len = strlen(name);
    if (len >= ETW_SESSION_NAME_MAX) return;
    memcpy(l->names[l->n++], name, len + 1);
}

/* Stopped after the listing, not from inside its callback. */
static void stop_stale(EtwSession *s)
{
    static StaleList l; /* 1 KB: kept off the stack; one helper thread */
    memset(&l, 0, sizeof l);
    l.s = s;
    uint32_t e = SYS->list_sessions(CTX, stale_collect, &l);
    if (e) {
        if (s->log) s->log(s->log_ctx, "QueryAllTracesW", e, "stale sessions not checked");
        return;
    }
    for (uint32_t i = 0; i < l.n; i++) {
        e = SYS->stop(CTX, l.names[i], NULL);
        if (s->log) s->log(s->log_ctx, "ControlTraceW(STOP, stale)", e, l.names[i]);
        if (e == 0) s->stale_stopped++;
    }
}

/* ------------------------------------------------------------ the consumer */

/* On the consumer thread. */
static void ring_put(void *arg, const EtwRecord *rec)
{
    EtwSession *s = arg;
    uint64_t need = sizeof(RingEnt) + PAD8(rec->user_len);
    os_mutex_lock(&s->mu);
    if (need > s->ring_cap / 2) {
        s->ring_dropped++;
        os_mutex_unlock(&s->mu);
        return;
    }
    uint64_t off, room, wrap;
    for (;;) {
        if (s->abort) {
            s->ring_dropped++;
            os_mutex_unlock(&s->mu);
            return;
        }
        off = s->head % s->ring_cap;
        room = s->ring_cap - off;              /* contiguous to the end */
        wrap = room < need ? room : 0;         /* skipped to start at 0 */
        if (s->ring_cap - (s->head - s->tail) >= need + wrap) break;
        s->ring_waits++;
        os_cond_wait(&s->not_full, &s->mu);
    }
    os_mutex_unlock(&s->mu);

    /* [head, tail + cap) is ours until head moves. */
    if (wrap) {
        uint32_t zero = 0;
        memcpy(s->ring + off, &zero, sizeof zero);
        off = 0;
    }
    RingEnt e;
    memset(&e, 0, sizeof e);
    e.size = (uint32_t)need;
    e.user_len = rec->user_len;
    e.ts = rec->ts;
    e.pid = rec->pid;
    e.tid = rec->tid;
    e.provider = rec->provider;
    e.opcode = rec->opcode;
    e.version = rec->version;
    e.header_flags = rec->header_flags;
    e.cpu = rec->cpu;
    memcpy(s->ring + off, &e, sizeof e);
    if (rec->user_len) memcpy(s->ring + off + sizeof e, rec->user, rec->user_len);

    os_mutex_lock(&s->mu);
    s->head += wrap + need;
    s->ring_records++;
    if (s->head - s->tail > s->ring_peak) s->ring_peak = s->head - s->tail;
    os_mutex_unlock(&s->mu);
}

static void *consumer_main(void *arg)
{
    EtwSession *s = arg;
    uint32_t e = s->sys->consumer_run(s->sys->ctx, s->consumer);
    os_mutex_lock(&s->mu);
    s->finished = true;
    s->run_err = e;
    os_mutex_unlock(&s->mu);
    return NULL;
}

size_t etw_session_drain(EtwSession *s, EtwRecordFn fn, void *arg, size_t max)
{
    if (!s->ring) return 0;
    os_mutex_lock(&s->mu);
    uint64_t head = s->head;
    os_mutex_unlock(&s->mu);
    uint64_t tail = s->tail; /* only this thread moves it */
    size_t n = 0;
    while (tail < head && (max == 0 || n < max)) {
        uint64_t off = tail % s->ring_cap;
        RingEnt e;
        uint32_t size;
        memcpy(&size, s->ring + off, sizeof size);
        if (size == 0) {
            tail += s->ring_cap - off;
            continue;
        }
        memcpy(&e, s->ring + off, sizeof e);
        EtwRecord r;
        memset(&r, 0, sizeof r);
        r.ts = e.ts;
        r.pid = e.pid;
        r.tid = e.tid;
        r.provider = e.provider;
        r.opcode = e.opcode;
        r.version = e.version;
        r.header_flags = e.header_flags;
        r.cpu = e.cpu;
        r.user_len = e.user_len;
        r.user = s->ring + off + sizeof e;
        fn(arg, &r);
        tail += e.size;
        n++;
    }
    os_mutex_lock(&s->mu);
    s->tail = tail;
    os_cond_broadcast(&s->not_full);
    os_mutex_unlock(&s->mu);
    return n;
}

bool etw_session_consumer_finished(EtwSession *s, uint32_t *err)
{
    if (!s->sync_init) {
        if (err) *err = 0;
        return true;
    }
    os_mutex_lock(&s->mu);
    bool f = s->finished || !s->thread_started;
    if (err) *err = s->run_err;
    os_mutex_unlock(&s->mu);
    return f;
}

uint64_t etw_session_records(EtwSession *s)
{
    if (!s->sync_init) return 0;
    os_mutex_lock(&s->mu);
    uint64_t n = s->ring_records;
    os_mutex_unlock(&s->mu);
    return n;
}

static uint32_t consumer_start(EtwSession *s)
{
    if (!os_mutex_init(&s->mu)) return ETW_ERR_NO_MEMORY;
    if (!os_cond_init(&s->not_full)) {
        os_mutex_destroy(&s->mu);
        return ETW_ERR_NO_MEMORY;
    }
    s->sync_init = true;
    uint32_t cap = s->ring_bytes ? s->ring_bytes : ETW_RING_BYTES_DEFAULT;
    if (cap < ETW_RING_BYTES_MIN) cap = ETW_RING_BYTES_MIN;
    cap &= ~7u;
    if (!arena_init(&s->ring_arena, cap)) return ETW_ERR_NO_MEMORY;
    s->ring = arena_push(&s->ring_arena, cap);
    if (!s->ring) {
        arena_release(&s->ring_arena);
        return ETW_ERR_NO_MEMORY;
    }
    s->ring_cap = cap;
    s->head = s->tail = 0;
    s->abort = s->finished = false;
    s->run_err = 0;

    uint32_t e = logged(s, "OpenTraceW", SYS->consumer_open(CTX, s->name, ring_put, s, &s->consumer), NULL);
    if (e) return e;
    s->consumer_open = true;
    if (!os_thread_start(&s->thread, consumer_main, s))
        return logged(s, "consumer thread", ETW_ERR_NO_MEMORY, NULL);
    s->thread_started = true;
    return 0;
}

static void consumer_end(EtwSession *s)
{
    if (s->sync_init) {
        os_mutex_lock(&s->mu);
        s->abort = true;
        os_cond_broadcast(&s->not_full);
        os_mutex_unlock(&s->mu);
    }
    if (s->consumer_open) {
        SYS->consumer_close(CTX, s->consumer);
        s->consumer_open = false;
    }
    if (s->thread_started) {
        os_thread_join(&s->thread);
        s->thread_started = false;
    }
    if (s->ring) {
        arena_release(&s->ring_arena);
        s->ring = NULL;
        s->ring_cap = 0;
    }
    if (s->sync_init) {
        os_cond_destroy(&s->not_full);
        os_mutex_destroy(&s->mu);
        s->sync_init = false;
    }
}

/* ------------------------------------------------------------ start */

static uint32_t set_stacks(EtwSession *s, bool on)
{
    EtwStackEvent ev[2] = {
        { ETW_PROV_PERFINFO, ETW_OP_SAMPLED_PROFILE, 0 },
        { ETW_PROV_THREAD, ETW_OP_THREAD_CSWITCH, 0 },
    };
    uint32_t n = on ? (s->wait_stacks ? 2u : 1u) : 0u;
    return SYS->set_stacks(CTX, s->handle, n ? ev : NULL, n);
}

/* The session name stays in the guard until the stop is known to have worked
 * (before StartTraceW too: stopping a session that does not exist is
 * harmless). */
static void guard_update(EtwSession *s)
{
    memset(&s->guard, 0, sizeof s->guard);
    if (s->may_run || !s->started_once) memcpy(s->guard.session, s->name, sizeof s->guard.session);
    s->guard.old_interval = s->old_interval;
    s->guard.interval_changed = s->interval_changed;
    SYS->guard(CTX, &s->guard);
}

BackendStatus etw_session_start(EtwSession *s, uint32_t rate_hz, bool wait_stacks)
{
    if (s->configured || rate_hz == 0) return BACKEND_ERR_STATE;
    s->failed_step = NULL;
    s->err = 0;
    s->self_pid = SYS->self_pid(CTX);
    s->wait_stacks = wait_stacks;
    s->rate_hz = etw_rate_in_effect(rate_hz);
    s->interval = etw_interval_for(rate_hz);
    s->paused = s->pause_groups_cleared = s->pause_stacks_cleared = s->pause_refused = s->pause_updated = false;
    s->refused_step = NULL;
    s->refused_err = 0;
    s->stale_stopped = 0;
    s->started_once = s->may_run = false;
    memset(&s->counters, 0, sizeof s->counters);
    s->lost_seen = 0;
    snprintf(s->name, sizeof s->name, ETW_SESSION_PREFIX "%u-%u", s->self_pid, ++g_session_seq);

    /* 1. */
    stop_stale(s);

    /* 2. Nothing to undo yet if this fails. */
    if (logged(s, "TraceQueryInformation(profile interval)", SYS->interval_get(CTX, &s->old_interval), NULL))
        return status_for(s->err);

    /* 3. */
    s->configured = true;
    s->interval_changed = false;
    guard_update(s);
    s->interval_changed = true;
    guard_update(s);
    STEP("TraceSetInformation(profile interval)", SYS->interval_set(CTX, s->interval));
    {
        char detail[96];
        s->interval_read = 0;
        uint32_t e = SYS->interval_get(CTX, &s->interval_read);
        snprintf(detail, sizeof detail, "was %u, asked %u (%u Hz in effect), reads back %u", s->old_interval,
                 s->interval, s->rate_hz, e ? 0u : s->interval_read);
        logged(s, "TraceQueryInformation(profile interval, read back)", 0, detail);
    }

    /* 4. */
    EtwSessionSpec spec;
    memset(&spec, 0, sizeof spec);
    memcpy(spec.name, s->name, sizeof spec.name);
    spec.enable_flags = s->enable_flags = ETW_FLAGS_CAPTURE;
    spec.buffer_kb = s->buffer_kb ? s->buffer_kb : ETW_BUFFER_KB;
    uint32_t ncpu = SYS->ncpu(CTX);
    if (ncpu == 0) ncpu = 1;
    if (ncpu > 1024) ncpu = 1024;
    spec.min_buffers = 2 * ncpu + 16;
    spec.max_buffers = !s->max_buffers ? spec.min_buffers + ETW_BUFFERS_EXTRA
                     : s->max_buffers < spec.min_buffers ? spec.min_buffers : s->max_buffers;
    spec.flush_s = ETW_FLUSH_S;
    s->start_qpc = SYS->qpc(CTX);
    uint32_t e = SYS->start(CTX, &spec, &s->handle);
    if (e == ETW_ERR_ALREADY_EXISTS) {
        /* Our own name: a session this helper leaked. */
        if (s->log) s->log(s->log_ctx, "StartTraceW", e, "a session of this name runs: stopping it");
        SYS->stop(CTX, s->name, NULL);
        s->start_qpc = SYS->qpc(CTX);
        e = SYS->start(CTX, &spec, &s->handle);
    }
    STEP("StartTraceW", e);
    s->started = s->may_run = s->started_once = true;

    /* 5. */
    STEP("TraceSetInformation(stack walks)", set_stacks(s, true));

    /* 6. */
    if (consumer_start(s)) {
        if (!s->failed_step) logged(s, "consumer ring", ETW_ERR_NO_MEMORY, NULL);
        goto fail;
    }
    return BACKEND_OK;

fail:;
    BackendStatus st = status_for(s->err);
    const char *fs = s->failed_step;
    uint32_t err = s->err;
    etw_session_teardown(s);
    s->failed_step = fs;
    s->err = err;
    return st;
}

/* ------------------------------------------------------------ pause, rate */

static uint32_t set_profile_group(EtwSession *s, bool on)
{
    uint32_t masks[ETW_GROUP_MASKS];
    memset(masks, 0, sizeof masks);
    uint32_t e = logged(s, "TraceQueryInformation(group masks)", SYS->get_groups(CTX, s->handle, masks), NULL);
    if (e) return e;
    if (on) masks[0] |= ETW_FLAG_PROFILE;
    else masks[0] &= ~ETW_FLAG_PROFILE;
    return logged(s, on ? "TraceSetInformation(group masks, PROFILE on)" : "TraceSetInformation(group masks, PROFILE off)",
                  SYS->set_groups(CTX, s->handle, masks), NULL);
}

/* A refused flag change is logged but not kept as the start error. */
static void forget_failure(EtwSession *s, const char *fs, uint32_t err)
{
    s->failed_step = fs;
    s->err = err;
}

BackendStatus etw_session_pause(EtwSession *s)
{
    if (!s->started || s->paused) return BACKEND_ERR_STATE;
    const char *fs = s->failed_step;
    uint32_t err = s->err;
    s->failed_step = NULL; /* so the refused step of this call is the one named */
    s->err = 0;
    /* ControlTraceW(UPDATE) without PROFILE stops SampledProfile; clearing it
     * in the group masks does not (an elevated selfcheck: 0 against 2128
     * timed after the call). The group masks are the fallback without it. */
    /* Each attempt's failure is kept apart, so a refusal names its own step. */
    const char *prof_step = NULL, *stack_step = NULL;
    uint32_t prof_err = 0, stack_err = 0;
    if (SYS->update_flags &&
        logged(s, "ControlTraceW(UPDATE, PROFILE off)", SYS->update_flags(CTX, s->name, s->enable_flags & ~ETW_FLAG_PROFILE),
               NULL) == 0)
        s->pause_updated = true;
    if (!s->pause_updated) {
        s->failed_step = NULL;
        s->err = 0;
        if (set_profile_group(s, false) == 0) s->pause_groups_cleared = true;
        else prof_step = s->failed_step, prof_err = s->err; /* the last way tried */
    }
    s->failed_step = NULL;
    s->err = 0;
    if (logged(s, "TraceSetInformation(stack walks off)", set_stacks(s, false), NULL) == 0) s->pause_stacks_cleared = true;
    else stack_step = s->failed_step, stack_err = s->err;
    s->pause_refused = !(s->pause_updated || s->pause_groups_cleared) || !s->pause_stacks_cleared;
    /* PROFILE not stopped is the worse failure: named first */
    s->refused_step = prof_step ? prof_step : stack_step;
    s->refused_err = prof_step ? prof_err : stack_err;
    if (!s->pause_refused) {
        s->refused_step = NULL;
        s->refused_err = 0;
    }
    forget_failure(s, fs, err);
    s->paused = true;
    return BACKEND_OK;
}

BackendStatus etw_session_resume(EtwSession *s)
{
    if (!s->started || !s->paused) return BACKEND_ERR_STATE;
    const char *fs = s->failed_step;
    uint32_t err = s->err;
    s->failed_step = NULL;
    s->err = 0;
    bool refused = false, reset = false;
    if (s->pause_updated) {
        /* back to the capture flags; UPDATE may reset the stack list and the
         * group masks, so both are set again below */
        if (logged(s, "ControlTraceW(UPDATE, PROFILE on)", SYS->update_flags(CTX, s->name, s->enable_flags), NULL)) {
            refused = true;
        } else {
            s->pause_updated = false;
            reset = true;
        }
    }
    if (s->pause_stacks_cleared || reset) {
        if (logged(s, "TraceSetInformation(stack walks on)", set_stacks(s, true), NULL)) refused = true;
        else s->pause_stacks_cleared = false;
    }
    if (s->pause_groups_cleared || reset) {
        /* After a successful UPDATE back the flags already have PROFILE: a
         * failed group-mask set is only logged, not a refusal. */
        if (set_profile_group(s, true)) {
            if (s->pause_groups_cleared) refused = true;
        } else {
            s->pause_groups_cleared = false;
        }
    }
    s->refused_step = refused ? s->failed_step : NULL;
    s->refused_err = refused ? s->err : 0;
    forget_failure(s, fs, err);
    s->pause_refused = refused;
    s->paused = false;
    return refused ? BACKEND_ERR_SYSTEM : BACKEND_OK;
}

BackendStatus etw_session_set_rate(EtwSession *s, uint32_t rate_hz)
{
    if (!s->started) return BACKEND_ERR_STATE;
    if (rate_hz == 0) return BACKEND_ERR_INVALID;
    uint32_t iv = etw_interval_for(rate_hz);
    uint32_t e = SYS->interval_set(CTX, iv);
    if (s->log) s->log(s->log_ctx, "TraceSetInformation(profile interval)", e, NULL);
    if (e) {
        SYS->interval_set(CTX, s->interval);
        return status_for(e);
    }
    s->interval = iv;
    s->rate_hz = etw_rate_in_effect(rate_hz);
    char detail[96];
    uint32_t got = 0;
    uint32_t qe = SYS->interval_get(CTX, &got);
    s->interval_read = qe ? 0 : got;
    snprintf(detail, sizeof detail, "asked %u (%u Hz in effect), reads back %u", iv, s->rate_hz, s->interval_read);
    if (s->log) s->log(s->log_ctx, "TraceQueryInformation(profile interval, read back)", qe, detail);
    return BACKEND_OK;
}

/* ------------------------------------------------------------ counters, stop */

static uint64_t lost_increase(EtwSession *s)
{
    uint64_t total = s->counters.events_lost + s->counters.rt_buffers_lost + s->counters.log_buffers_lost;
    uint64_t inc = total > s->lost_seen ? total - s->lost_seen : 0;
    if (total > s->lost_seen) s->lost_seen = total;
    return inc;
}

uint32_t etw_session_query(EtwSession *s, uint64_t *increase)
{
    *increase = 0;
    if (!s->started) return 0;
    EtwCounters c;
    memset(&c, 0, sizeof c);
    uint32_t e = SYS->query(CTX, s->handle, &c);
    if (e) return e;
    s->counters = c;
    *increase = lost_increase(s);
    return 0;
}

/* On failure interval_changed stays set: the next teardown tries again and
 * the guard keeps it for the helper's exit. */
static uint32_t restore_interval(EtwSession *s)
{
    if (!s->interval_changed) return 0;
    uint32_t e = logged(s, "TraceSetInformation(profile interval, restore)", SYS->interval_set(CTX, s->old_interval), NULL);
    if (e == 0) {
        s->interval_changed = false;
        guard_update(s);
    }
    return e;
}

uint32_t etw_session_stop_trace(EtwSession *s, uint64_t *increase)
{
    if (increase) *increase = 0;
    uint32_t first = 0, e;
    s->started = false; /* no more control calls on it, whatever the stop says */
    if (s->may_run) {
        EtwCounters c;
        memset(&c, 0, sizeof c);
        e = logged(s, "ControlTraceW(STOP)", SYS->stop(CTX, s->name, &c), NULL);
        if (e == 0) {
            s->counters = c;
            uint64_t inc = lost_increase(s);
            if (increase) *increase = inc;
        } else if (e == ETW_ERR_NOT_FOUND) {
            e = 0; /* already gone */
        }
        /* A failed stop leaves may_run set: retried by the next stop or
         * teardown, by the guard at exit, and by the next capture's stale
         * pass (own pid, other name). */
        if (e == 0) s->may_run = false;
        if (e && !first) first = e;
    }
    e = restore_interval(s);
    if (e && !first) first = e;
    return first;
}

uint32_t etw_session_teardown(EtwSession *s)
{
    if (!s->configured) return 0;
    uint32_t first = etw_session_stop_trace(s, NULL);
    consumer_end(s);
    s->paused = false;
    /* Something could not be undone: stay configured, so another teardown
     * tries again, and leave the guard armed with what is left. */
    s->configured = s->may_run || s->interval_changed;
    if (s->configured) guard_update(s);
    else SYS->guard(CTX, NULL);
    return first;
}

void etw_session_error_line(const EtwSession *s, char *buf, size_t cap)
{
    if (cap == 0) return;
    buf[0] = 0;
    if (!s->failed_step) return;
    const char *hint = "";
    switch (s->err) {
    case ETW_ERR_ACCESS_DENIED:
    case ETW_ERR_PRIVILEGE_NOT_HELD:
        hint = ": the helper must run elevated (administrator)";
        break;
    case ETW_ERR_NO_SYSTEM_RESOURCES:
        hint = ": no free system logger slot (8 at most); close another tracing tool (WPR, PerfView, Process Monitor)";
        break;
    case ETW_ERR_ALREADY_EXISTS:
        hint = ": a trace session of that name already runs";
        break;
    default:
        break;
    }
    snprintf(buf, cap, "%s failed (error %u)%s", s->failed_step, s->err, hint);
}
