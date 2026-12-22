/* Ingest: the event stream into the session store. Ingest
 * thread only. session_ingest appends one record's effects, session_publish
 * makes them visible; see session.h for the threading rules.
 *
 * Lookups: pid -> latest process and tid -> latest thread (open addressing,
 * tables arena). Stacks are interned into the node tree through a chained
 * hash over (parent, addr, module, flags); chain links live in a parallel
 * SegArray, the bucket array doubles when nodes outnumber buckets.
 *
 * Time. The stream never goes back, but every event time is clamped to the
 * last one seen, so a malformed stream cannot put a record below published_ns. */
#include "session/ingest.h"

#include <stdlib.h>

#define IDMAP_START   256u
#define BUCKETS_START 4096u
#define NAME_BUF      256u

/* ------------------------------------------------------------ id maps */

static bool idmap_init(IngestIdMap *m, Arena *a, uint32_t cap)
{
    m->key = arena_push(a, (size_t)cap * sizeof *m->key);
    m->val = arena_push(a, (size_t)cap * sizeof *m->val);
    if (!m->key || !m->val)
        return false;
    memset(m->key, 0, (size_t)cap * sizeof *m->key);
    memset(m->val, 0xFF, (size_t)cap * sizeof *m->val);
    m->cap = cap;
    m->n = 0;
    return true;
}

static uint32_t idmap_slot(uint64_t key, uint32_t cap)
{
    uint64_t h = key * 0x9E3779B97F4A7C15ull;
    return (uint32_t)(h >> 40) & (cap - 1u);
}

static uint32_t idmap_get(const IngestIdMap *m, uint64_t key)
{
    if (key == 0)
        return SESSION_NONE;
    for (uint32_t i = idmap_slot(key, m->cap);; i = (i + 1u) & (m->cap - 1u)) {
        if (m->val[i] == SESSION_NONE)
            return SESSION_NONE;
        if (m->key[i] == key)
            return m->val[i];
    }
}

static void idmap_insert(IngestIdMap *m, uint64_t key, uint32_t val)
{
    uint32_t i = idmap_slot(key, m->cap);
    while (m->val[i] != SESSION_NONE && m->key[i] != key)
        i = (i + 1u) & (m->cap - 1u);
    if (m->val[i] == SESSION_NONE)
        m->n++;
    m->key[i] = key;
    m->val[i] = val;
}

static bool idmap_put(IngestIdMap *m, Arena *a, uint64_t key, uint32_t val)
{
    if ((uint64_t)(m->n + 1u) * 2u > m->cap) {
        IngestIdMap g;
        if (!idmap_init(&g, a, m->cap * 2u))
            return false;
        for (uint32_t i = 0; i < m->cap; i++)
            if (m->val[i] != SESSION_NONE)
                idmap_insert(&g, m->key[i], m->val[i]);
        *m = g;
    }
    idmap_insert(m, key, val);
    return true;
}

/* ------------------------------------------------------------ helpers */

static SessionProcess *proc_at(const Session *s, uint32_t i)
{ return (SessionProcess *)seg_at(&s->processes, i); }
static SessionThread *thread_at(const Session *s, uint32_t i)
{ return (SessionThread *)seg_at(&s->threads, i); }
static SessionNode *node_at(const Session *s, uint32_t i)
{ return (SessionNode *)seg_at(&s->nodes, i); }
static IngestThread *tx_at(const SessionIngest *g, uint32_t i)
{ return (IngestThread *)seg_at(&g->threadx, i); }

static uint32_t string_add(Session *s, const char *p, uint32_t len)
{
    char *c = arena_push(&s->tables, (size_t)len + 1u);
    SessionString *e = c ? seg_push(&s->strings, &s->tables) : NULL;
    if (!e)
        return SESSION_NONE;
    if (len)
        memcpy(c, p, len);
    c[len] = 0;
    e->ptr = c;
    e->len = len;
    return s->strings.pending - 1u;
}

/* ------------------------------------------------------------- nodes */

static uint32_t node_hash(uint32_t parent, uint64_t addr, uint32_t module, uint32_t flags)
{
    uint64_t h = addr * 0x9E3779B97F4A7C15ull;
    h ^= (((uint64_t)parent << 32) | module) * 0xC2B2AE3D27D4EB4Full;
    h ^= (uint64_t)flags * 0x165667B19E3779F9ull;
    h ^= h >> 29;
    h *= 0xBF58476D1CE4E5B9ull;
    return (uint32_t)(h >> 32);
}

static uint64_t *node_next(const SessionIngest *g, uint32_t i)
{ return (uint64_t *)seg_at(&g->node_next, i); }

static bool buckets_grow(Session *s, SessionIngest *g)
{
    uint32_t cap = g->bucket_cap * 2u;
    uint32_t *b = arena_push(&s->tables, (size_t)cap * sizeof *b);
    if (!b)
        return false;
    memset(b, 0xFF, (size_t)cap * sizeof *b);
    for (uint32_t i = 0; i < s->nodes.pending; i++) {
        const SessionNode *n = node_at(s, i);
        if (n->flags & SESSION_NODE_ROOT)
            continue;
        uint32_t h = node_hash(n->parent, n->addr, n->module, n->flags) & (cap - 1u);
        *node_next(g, i) = b[h];
        b[h] = i;
    }
    g->buckets = b;
    g->bucket_cap = cap;
    return true;
}

/* A new node slot with its chain slot; SESSION_NONE if either cannot be pushed. */
static uint32_t node_new(Session *s, SessionIngest *g, uint32_t parent, uint64_t addr,
                         uint32_t module, uint32_t process, uint32_t flags)
{
    uint32_t idx = s->nodes.pending;
    SessionNode *n = seg_push(&s->nodes, &s->tables);
    if (!n)
        return SESSION_NONE;
    uint64_t *nx = seg_push(&g->node_next, &s->tables);
    if (!nx) {
        s->nodes.pending = idx;
        return SESSION_NONE;
    }
    *nx = SESSION_NONE;
    n->addr = addr;
    n->parent = parent;
    n->module = module;
    n->process = process;
    n->depth = parent == SESSION_NONE ? 0 : (uint16_t)(node_at(s, parent)->depth + 1u);
    n->flags = (uint16_t)flags;
    return idx;
}

static uint32_t node_intern(Session *s, SessionIngest *g, uint32_t parent, uint64_t addr,
                            uint32_t module, uint32_t process, uint32_t flags)
{
    uint32_t h = node_hash(parent, addr, module, flags) & (g->bucket_cap - 1u);
    for (uint32_t i = g->buckets[h]; i != SESSION_NONE; i = (uint32_t)*node_next(g, i)) {
        const SessionNode *n = node_at(s, i);
        if (n->parent == parent && n->addr == addr && n->module == module && n->flags == flags)
            return i;
    }
    if (s->nodes.pending >= g->bucket_cap) {
        if (!buckets_grow(s, g))
            return SESSION_NONE;
        h = node_hash(parent, addr, module, flags) & (g->bucket_cap - 1u);
    }
    uint32_t idx = node_new(s, g, parent, addr, module, process, flags);
    if (idx == SESSION_NONE)
        return SESSION_NONE;
    *node_next(g, idx) = g->buckets[h];
    g->buckets[h] = idx;
    return idx;
}

/* The leaf of a stack, frames leaf first. SESSION_NONE only when space runs out. */
static uint32_t stack_leaf(Session *s, SessionIngest *g, uint32_t process, const uint64_t *frames,
                           uint32_t n, bool truncated, uint64_t t)
{
    IngestProcess *px = seg_at(&g->procx, process);
    uint32_t parent = px->root;
    if (truncated) {
        parent = node_intern(s, g, parent, 0, SESSION_NONE, process, SESSION_NODE_TRUNCATED);
        if (parent == SESSION_NONE)
            return SESSION_NONE;
    }
    for (uint32_t i = n; i-- > 0;) {
        uint64_t addr = frames[i];
        /* A return address may sit just past the end of its module: look up
         * the call instruction instead. */
        uint64_t look = (i > 0 && addr > 0) ? addr - 1u : addr;
        uint32_t mod = session_module_find(s, process, look, t);
        parent = node_intern(s, g, parent, addr, mod, process, i > 0 ? SESSION_NODE_RETURN : 0u);
        if (parent == SESSION_NONE)
            return SESSION_NONE;
    }
    return parent;
}

/* ---------------------------------------------------- processes, threads */

static uint32_t process_new(Session *s, SessionIngest *g, uint32_t pid, uint32_t parent_pid,
                            uint32_t flags, uint64_t t)
{
    uint32_t idx = s->processes.pending;
    uint32_t parent = idmap_get(&g->pid_map, parent_pid);
    SessionProcess *p = seg_push(&s->processes, &s->tables);
    if (!p)
        return SESSION_NONE;
    IngestProcess *px = seg_push(&g->procx, &s->tables);
    uint32_t root = px ? node_new(s, g, SESSION_NONE, 0, SESSION_NONE, idx, SESSION_NODE_ROOT)
                       : SESSION_NONE;
    if (root == SESSION_NONE || !idmap_put(&g->pid_map, &s->tables, pid, idx)) {
        if (px)
            g->procx.pending = idx;
        s->processes.pending = idx;
        return SESSION_NONE;
    }
    px->root = root;
    p->created_ns = t;
    p->exited_ns = SESSION_TIME_OPEN;
    p->pid = pid;
    p->parent_pid = parent_pid;
    p->parent = parent;
    p->flags = flags;
    seg_init(&p->map_changes, sizeof(SessionMapChange), 3);
    return idx;
}

static uint32_t process_get(Session *s, SessionIngest *g, uint32_t pid, uint32_t flags, uint64_t t)
{
    uint32_t i = idmap_get(&g->pid_map, pid);
    return i != SESSION_NONE ? i : process_new(s, g, pid, 0, flags, t);
}

static uint32_t process_external(Session *s, SessionIngest *g, uint32_t pid, uint64_t t)
{
    uint32_t i = idmap_get(&g->pid_map, pid);
    if (i != SESSION_NONE && atomic_load_acquire_u64(&proc_at(s, i)->exited_ns) == SESSION_TIME_OPEN)
        return i;
    i = process_new(s, g, pid, 0, SESSION_PROC_EXTERNAL, t);
    if (i != SESSION_NONE && s->env.process_name) {
        char buf[NAME_BUF];
        uint32_t n = s->env.process_name(s->env.user, pid, buf, sizeof buf);
        if (n > sizeof buf)
            n = sizeof buf;
        if (n) {
            uint32_t str = string_add(s, buf, n);
            if (str != SESSION_NONE)
                atomic_store_release_u32(&proc_at(s, i)->name, str);
        }
    }
    return i;
}

/* Latest thread with this tid (and pid, when given); NONE if none. */
static uint32_t thread_find(const Session *s, const SessionIngest *g, uint64_t tid, uint32_t pid)
{
    uint32_t i = idmap_get(&g->tid_map, tid);
    if (i != SESSION_NONE && pid && proc_at(s, thread_at(s, i)->process)->pid != pid)
        return SESSION_NONE;
    return i;
}

static uint32_t thread_new(Session *s, SessionIngest *g, uint64_t tid, uint32_t process,
                           uint32_t flags, uint64_t t)
{
    uint32_t idx = s->threads.pending;
    SessionThread *th = seg_push(&s->threads, &s->tables);
    if (!th)
        return SESSION_NONE;
    IngestThread *tx = seg_push(&g->threadx, &s->tables);
    if (!tx || !idmap_put(&g->tid_map, &s->tables, tid, idx)) {
        if (tx)
            g->threadx.pending = idx;
        s->threads.pending = idx;
        return SESSION_NONE;
    }
    th->tid = tid;
    th->created_ns = t;
    th->exited_ns = SESSION_TIME_OPEN;
    th->process = process;
    th->flags = flags;
    seg_init(&th->transitions, sizeof(SessionTransition), 4);
    tx->state = SESSION_STATE_UNKNOWN;
    tx->cpu = UINT32_MAX;
    tx->last_wakeup = SESSION_NONE;
    return idx;
}

/* The thread, created (with its process) when the stream has not announced it. */
static uint32_t thread_get(Session *s, SessionIngest *g, uint64_t tid, uint32_t pid, uint64_t t)
{
    uint32_t i = thread_find(s, g, tid, pid);
    if (i != SESSION_NONE || tid == 0 || pid == 0)
        return i;
    uint32_t p = process_get(s, g, pid, 0, t);
    return p == SESSION_NONE ? SESSION_NONE : thread_new(s, g, tid, p, 0, t);
}

/* Append a state change for a thread, when it is one. */
static bool thread_state(Session *s, SessionIngest *g, uint32_t thread, uint64_t t,
                         uint32_t state, uint32_t cpu)
{
    IngestThread *tx = tx_at(g, thread);
    if (state != SESSION_STATE_RUNNING)
        cpu = UINT32_MAX;
    if (tx->state == state && tx->cpu == cpu)
        return true;
    SessionThread *th = thread_at(s, thread);
    SessionTransition *tr = seg_push(&th->transitions, &s->data);
    if (!tr)
        return false;
    tr->time_ns = t;
    tr->cpu = cpu;
    tr->state = (uint16_t)state;
    tx->state = state;
    tx->cpu = cpu;
    return true;
}

/* A gap: every live thread that has a state loses it (pause, loss). */
static bool all_unknown(Session *s, SessionIngest *g, uint64_t t)
{
    for (uint32_t i = 0; i < s->threads.pending; i++) {
        const SessionThread *th = thread_at(s, i);
        if ((th->flags & SESSION_THREAD_EXTERNAL) ||
            atomic_load_acquire_u64(&th->exited_ns) != SESSION_TIME_OPEN)
            continue;
        if (!thread_state(s, g, i, t, SESSION_STATE_UNKNOWN, UINT32_MAX))
            return false;
    }
    return true;
}

static bool mark_add(Session *s, uint64_t t, uint32_t kind, uint32_t value)
{
    SessionMark *m = seg_push(&s->marks, &s->data);
    if (!m)
        return false;
    m->time_ns = t;
    m->kind = kind;
    m->value = value;
    return true;
}

/* -------------------------------------------------------------- events */

static bool on_started(Session *s, SessionIngest *g, const EventCaptureStarted *e, uint64_t t)
{
    if (g->started)
        return true;
    uint32_t p = process_get(s, g, e->pid, 0, t);
    if (p == SESSION_NONE)
        return false;
    atomic_store_release_u32(&proc_at(s, p)->flags, SESSION_PROC_TARGET);
    s->capture.start_ns = t;
    s->capture.wall_ns = e->wall_ns;
    s->capture.target_pid = e->pid;
    s->capture.target = p;
    s->capture.mode = e->mode;
    s->capture.flags = e->flags;
    atomic_store_release_u32(&s->state, CAPTURE_RUNNING);
    atomic_store_release_u32(&s->rate_hz, e->rate_hz);
    g->started = 1;
    return mark_add(s, t, SESSION_MARK_STARTED, e->rate_hz);
}

static bool on_state(Session *s, SessionIngest *g, const EventCaptureState *e)
{
    if (e->state != CAPTURE_RUNNING && e->state != CAPTURE_PAUSED)
        return true;
    uint32_t was = atomic_load_acquire_u32(&s->state);
    uint32_t rate = atomic_load_acquire_u32(&s->rate_hz);
    atomic_store_release_u32(&s->state, e->state);
    atomic_store_release_u32(&s->rate_hz, e->rate_hz);
    if (e->state == CAPTURE_PAUSED) {
        if (was == CAPTURE_PAUSED)
            return true;
        return mark_add(s, e->time_ns, SESSION_MARK_PAUSED, e->rate_hz) &&
               all_unknown(s, g, e->time_ns);
    }
    if (was == CAPTURE_PAUSED) {
        g->gap_end_ns = e->time_ns;
        return mark_add(s, e->time_ns, SESSION_MARK_RESUMED, e->rate_hz);
    }
    if (e->rate_hz != rate)
        return mark_add(s, e->time_ns, SESSION_MARK_RATE, e->rate_hz);
    return true;
}

static bool on_sample(Session *s, SessionIngest *g, const EventSample *e, uint64_t t)
{
    uint32_t th = thread_get(s, g, e->tid, e->pid, t);
    if (th == SESSION_NONE)
        return e->tid == 0 || e->pid == 0; /* nothing to attach it to: dropped */
    uint32_t process = thread_at(s, th)->process;
    bool trunc = (e->flags & SAMPLE_TRUNCATED) != 0;
    uint32_t leaf = stack_leaf(s, g, process, e->frames, e->frame_count, trunc, t);
    if (leaf == SESSION_NONE)
        return false;

    if (e->kind == SAMPLE_WAIT) {
        bool unknown = (e->flags & SAMPLE_WAIT_UNKNOWN) != 0;
        uint64_t wait = unknown ? 0 : e->wait_ns;
        uint64_t begin = wait > t ? 0 : t - wait;
        if (!unknown && begin < g->gap_end_ns && t >= g->gap_end_ns)
            begin = g->gap_end_ns; /* the wait before a pause or clear is not known */
        SessionWaitSample *w = seg_push(&s->wait_samples, &s->data);
        if (!w)
            return false;
        uint32_t wk = tx_at(g, th)->last_wakeup;
        if (wk != SESSION_NONE) {
            const SessionWakeup *wu = seg_at(&s->wakeups, wk);
            if (wu->time_ns < begin || wu->time_ns > t)
                wk = SESSION_NONE;
        }
        w->time_ns = t;
        w->wait_ns = t - begin;
        w->lr = e->lr;
        w->node = leaf;
        w->thread = th;
        w->wakeup = wk;
        w->flags = (uint16_t)(e->flags & (SAMPLE_TRUNCATED | SAMPLE_WAIT_UNKNOWN));
        if (begin < g->block_min)
            g->block_min = begin;
        if (s->wait_samples.pending % SESSION_WAIT_BLOCK == 0) {
            SessionWaitBlock *b = seg_push(&s->wait_blocks, &s->data);
            if (!b)
                return false;
            b->min_begin_ns = g->block_min;
            g->block_min = UINT64_MAX;
        }
        return true;
    }

    SessionCpuSample *c = seg_push(&s->cpu_samples, &s->data);
    if (!c)
        return false;
    c->time_ns = t;
    c->lr = e->lr;
    c->node = leaf;
    c->thread = th;
    return true;
}

static bool on_switch(Session *s, SessionIngest *g, const EventContextSwitch *e, uint64_t t)
{
    uint32_t out = thread_find(s, g, e->out_tid, 0);
    uint32_t in = thread_find(s, g, e->in_tid, 0);
    /* Threads outside the target, or already gone, carry no states. */
    if (out != SESSION_NONE) {
        const SessionThread *th = thread_at(s, out);
        if (!(th->flags & SESSION_THREAD_EXTERNAL) &&
            atomic_load_acquire_u64(&th->exited_ns) == SESSION_TIME_OPEN) {
            uint32_t st = e->reason == SWITCH_PREEMPTED ? SESSION_STATE_PREEMPTED
                        : e->reason == SWITCH_VOLUNTARY ? SESSION_STATE_WAITING
                                                        : SESSION_STATE_UNKNOWN;
            if (!thread_state(s, g, out, t, st, UINT32_MAX))
                return false;
        }
    }
    if (in != SESSION_NONE) {
        const SessionThread *th = thread_at(s, in);
        if (!(th->flags & SESSION_THREAD_EXTERNAL) &&
            atomic_load_acquire_u64(&th->exited_ns) == SESSION_TIME_OPEN)
            return thread_state(s, g, in, t, SESSION_STATE_RUNNING, e->cpu);
    }
    return true;
}

static bool on_wakeup(Session *s, SessionIngest *g, const EventWakeup *e, uint64_t t)
{
    uint32_t woken = thread_get(s, g, e->woken_tid, e->woken_pid, t);
    if (woken == SESSION_NONE)
        return e->woken_tid == 0 || e->woken_pid == 0;

    uint32_t waker = SESSION_NONE, wproc = SESSION_NONE;
    if (e->waker_tid) {
        waker = thread_find(s, g, e->waker_tid, e->waker_pid);
        if (waker == SESSION_NONE && e->waker_pid) {
            uint32_t p = process_external(s, g, e->waker_pid, t);
            if (p == SESSION_NONE)
                return false;
            uint32_t fl = (proc_at(s, p)->flags & SESSION_PROC_EXTERNAL) ? SESSION_THREAD_EXTERNAL : 0u;
            waker = thread_new(s, g, e->waker_tid, p, fl, t);
            if (waker == SESSION_NONE)
                return false;
        }
    }
    if (waker != SESSION_NONE)
        wproc = thread_at(s, waker)->process;
    else if (e->waker_pid) {
        wproc = process_external(s, g, e->waker_pid, t);
        if (wproc == SESSION_NONE)
            return false;
    }

    SessionWakeup *w = seg_push(&s->wakeups, &s->data);
    if (!w)
        return false;
    w->time_ns = t;
    w->woken = woken;
    w->waker = waker;
    w->waker_process = wproc;
    w->cpu = e->cpu;
    w->flags = e->flags;
    tx_at(g, woken)->last_wakeup = s->wakeups.pending - 1u;
    return true;
}

static void thread_exit(Session *s, uint32_t th, uint64_t t)
{
    SessionThread *x = thread_at(s, th);
    if (atomic_load_acquire_u64(&x->exited_ns) == SESSION_TIME_OPEN)
        atomic_store_release_u64(&x->exited_ns, t);
}

static bool on_process_exited(Session *s, SessionIngest *g, const EventProcessExited *e, uint64_t t)
{
    uint32_t pi = idmap_get(&g->pid_map, e->pid);
    if (pi == SESSION_NONE)
        return true;
    SessionProcess *p = proc_at(s, pi);
    if (atomic_load_acquire_u64(&p->exited_ns) != SESSION_TIME_OPEN)
        return true; /* published once, never rewritten */
    p->exit_status = e->status;
    p->exit_flags = e->flags;
    atomic_store_release_u64(&p->exited_ns, t);
    session_modules_end(s, pi, t);
    for (uint32_t i = 0; i < s->threads.pending; i++)
        if (thread_at(s, i)->process == pi)
            thread_exit(s, i, t);
    return true;
}

static bool on_module(Session *s, SessionIngest *g, const EventModule *e, uint64_t t, bool load)
{
    if (e->time_ns != t)
        return true; /* went back in time: malformed, dropped (the map needs the real time) */
    uint32_t p = process_get(s, g, e->pid, 0, t);
    if (p == SESSION_NONE)
        return false;
    if (load)
        return session_module_loaded(s, p, e) != SESSION_NONE;
    session_module_unloaded(s, p, e);
    return true;
}

bool session_ingest(Session *s, const RecordHeader *rec)
{
    SessionIngest *g = s->ingest;
    size_t size = rec->size;
    if (size < sizeof *rec || (size & 7u) != 0)
        return true;

#define NEED(T) do { if (size < sizeof(T)) return true; } while (0)
#define TIME(e) \
    uint64_t t = (e)->time_ns < g->last_ns ? g->last_ns : (e)->time_ns; \
    g->last_ns = t

    if (g->stopped)
        return true; /* published_ns is past the stop: nothing more may be appended */

    switch (rec->type) {
    case EVENT_CAPTURE_STARTED: {
        NEED(EventCaptureStarted);
        const EventCaptureStarted *e = (const EventCaptureStarted *)rec;
        TIME(e);
        return on_started(s, g, e, t);
    }
    case EVENT_CAPTURE_STATE: {
        NEED(EventCaptureState);
        const EventCaptureState *e = (const EventCaptureState *)rec;
        TIME(e);
        EventCaptureState c = *e;
        c.time_ns = t;
        return on_state(s, g, &c);
    }
    case EVENT_CAPTURE_STOPPED: {
        NEED(EventCaptureStopped);
        const EventCaptureStopped *e = (const EventCaptureStopped *)rec;
        TIME(e);
        g->stopped = 1;
        g->stop_ns = t;
        atomic_store_release_u32(&s->stop_reason, e->reason);
        return mark_add(s, t, SESSION_MARK_STOPPED, e->reason);
    }
    case EVENT_MESSAGE: {
        NEED(EventMessage);
        const EventMessage *e = (const EventMessage *)rec;
        if (e->text_len > MESSAGE_LEN_MAX || sizeof(EventMessage) + e->text_len > size)
            return true;
        TIME(e);
        uint32_t str = string_add(s, e->text, e->text_len);
        SessionMessage *m = str == SESSION_NONE ? NULL : seg_push(&s->messages, &s->tables);
        if (!m)
            return false;
        m->time_ns = t;
        m->severity = e->severity;
        m->code = e->code;
        m->text = str;
        if (e->code == MESSAGE_SETID_EXCLUDED && e->pid) {
            uint32_t p = idmap_get(&g->pid_map, e->pid);
            if (p != SESSION_NONE) {
                SessionProcess *pr = proc_at(s, p);
                atomic_store_release_u32(&pr->flags, pr->flags | SESSION_PROC_EXCLUDED);
            }
        }
        return true;
    }
    case EVENT_SAMPLE: {
        NEED(EventSample);
        const EventSample *e = (const EventSample *)rec;
        if (e->frame_count > STACK_FRAMES_MAX ||
            sizeof(EventSample) + (size_t)e->frame_count * 8u > size ||
            (e->kind != SAMPLE_ON_CPU && e->kind != SAMPLE_WAIT))
            return true;
        TIME(e);
        return on_sample(s, g, e, t);
    }
    case EVENT_CONTEXT_SWITCH: {
        NEED(EventContextSwitch);
        const EventContextSwitch *e = (const EventContextSwitch *)rec;
        TIME(e);
        return on_switch(s, g, e, t);
    }
    case EVENT_WAKEUP: {
        NEED(EventWakeup);
        const EventWakeup *e = (const EventWakeup *)rec;
        TIME(e);
        return on_wakeup(s, g, e, t);
    }
    case EVENT_PROCESS_CREATED: {
        NEED(EventProcessCreated);
        const EventProcessCreated *e = (const EventProcessCreated *)rec;
        TIME(e);
        return process_new(s, g, e->pid, e->parent_pid, SESSION_PROC_CHILD, t) != SESSION_NONE;
    }
    case EVENT_PROCESS_EXEC: {
        NEED(EventProcessExec);
        const EventProcessExec *e = (const EventProcessExec *)rec;
        if (e->path_len > PATH_LEN_MAX || sizeof(EventProcessExec) + e->path_len > size)
            return true;
        TIME(e);
        uint32_t p = process_get(s, g, e->pid, SESSION_PROC_CHILD, t);
        if (p == SESSION_NONE)
            return false;
        if (e->path_len) {
            uint32_t str = string_add(s, e->path, e->path_len);
            if (str == SESSION_NONE)
                return false;
            atomic_store_release_u32(&proc_at(s, p)->name, str);
        }
        session_modules_end(s, p, t);
        return true;
    }
    case EVENT_PROCESS_EXITED: {
        NEED(EventProcessExited);
        const EventProcessExited *e = (const EventProcessExited *)rec;
        TIME(e);
        return on_process_exited(s, g, e, t);
    }
    case EVENT_THREAD_CREATED: {
        NEED(EventThreadCreated);
        const EventThreadCreated *e = (const EventThreadCreated *)rec;
        TIME(e);
        uint32_t cur = thread_find(s, g, e->tid, e->pid);
        if (cur != SESSION_NONE &&
            atomic_load_acquire_u64(&thread_at(s, cur)->exited_ns) == SESSION_TIME_OPEN)
            return true; /* already known */
        uint32_t p = process_get(s, g, e->pid, 0, t);
        if (p == SESSION_NONE)
            return false;
        uint32_t fl = (g->started && t == s->capture.start_ns) ? SESSION_THREAD_AT_START : 0u;
        return thread_new(s, g, e->tid, p, fl, t) != SESSION_NONE;
    }
    case EVENT_THREAD_EXITED: {
        NEED(EventThreadExited);
        const EventThreadExited *e = (const EventThreadExited *)rec;
        TIME(e);
        uint32_t th = thread_find(s, g, e->tid, e->pid);
        if (th != SESSION_NONE)
            thread_exit(s, th, t);
        return true;
    }
    case EVENT_THREAD_NAMED: {
        NEED(EventThreadNamed);
        const EventThreadNamed *e = (const EventThreadNamed *)rec;
        if (e->name_len > THREAD_NAME_MAX || sizeof(EventThreadNamed) + e->name_len > size)
            return true;
        TIME(e);
        uint32_t th = thread_get(s, g, e->tid, e->pid, t);
        if (th == SESSION_NONE)
            return e->tid == 0 || e->pid == 0;
        uint32_t str = string_add(s, e->name, e->name_len);
        if (str == SESSION_NONE)
            return false;
        atomic_store_release_u32(&thread_at(s, th)->name, str);
        return true;
    }
    case EVENT_MODULE_LOADED:
    case EVENT_MODULE_UNLOADED: {
        NEED(EventModule);
        const EventModule *e = (const EventModule *)rec;
        if (e->path_len > PATH_LEN_MAX || sizeof(EventModule) + e->path_len > size)
            return true;
        TIME(e);
        return on_module(s, g, e, t, rec->type == EVENT_MODULE_LOADED);
    }
    case EVENT_LOST: {
        NEED(EventLost);
        const EventLost *e = (const EventLost *)rec;
        TIME(e);
        SessionLost *l = seg_push(&s->lost, &s->data);
        if (!l)
            return false;
        l->time_ns = t;
        l->count = e->count;
        l->cpu = e->cpu;
        l->flags = e->flags;
        /* LOST_STACK: only samples are missing, the stream around them is
         * whole, so the thread states stay known. */
        if (e->flags & LOST_STACK)
            return true;
        return all_unknown(s, g, t);
    }
    default:
        return true; /* replies and anything unknown */
    }
#undef NEED
#undef TIME
}

/* ----------------------------------------------- init, publish, release */

bool session_init(Session *s, size_t reserve, const SessionEnv *env)
{
    memset(s, 0, sizeof *s);
    s->env = *env;
    if (!arena_init(&s->tables, reserve))
        return false;
    if (!arena_init(&s->data, reserve)) {
        arena_release(&s->tables);
        return false;
    }
    seg_init(&s->strings, sizeof(SessionString), 6);
    seg_init(&s->processes, sizeof(SessionProcess), 3);
    seg_init(&s->threads, sizeof(SessionThread), 4);
    seg_init(&s->modules, sizeof(SessionModule), 6);
    seg_init(&s->nodes, sizeof(SessionNode), 12);
    seg_init(&s->messages, sizeof(SessionMessage), 4);
    seg_init(&s->wakeups, sizeof(SessionWakeup), 10);
    seg_init(&s->wait_samples, sizeof(SessionWaitSample), 10);
    seg_init(&s->wait_blocks, sizeof(SessionWaitBlock), 4);
    seg_init(&s->cpu_samples, sizeof(SessionCpuSample), 12);
    seg_init(&s->marks, sizeof(SessionMark), 6);
    seg_init(&s->lost, sizeof(SessionLost), 6);

    SessionIngest *g = arena_push(&s->tables, sizeof *g);
    if (!g)
        goto fail;
    memset(g, 0, sizeof *g);
    s->ingest = g;
    seg_init(&g->procx, sizeof(IngestProcess), 3);
    seg_init(&g->threadx, sizeof(IngestThread), 4);
    seg_init(&g->node_next, sizeof(uint64_t), 12);
    g->block_min = UINT64_MAX;
    g->bucket_cap = BUCKETS_START;
    g->buckets = arena_push(&s->tables, (size_t)g->bucket_cap * sizeof *g->buckets);
    if (!g->buckets || !idmap_init(&g->tid_map, &s->tables, IDMAP_START) ||
        !idmap_init(&g->pid_map, &s->tables, IDMAP_START))
        goto fail;
    memset(g->buckets, 0xFF, (size_t)g->bucket_cap * sizeof *g->buckets);
    if (string_add(s, "", 0) != 0) /* index 0 is the empty string */
        goto fail;
    seg_publish(&s->strings);
    return true;
fail:
    arena_release(&s->tables);
    arena_release(&s->data);
    memset(s, 0, sizeof *s);
    return false;
}

void session_release(Session *s)
{
    arena_release(&s->tables);
    arena_release(&s->data);
    s->ingest = NULL;
    s->modindex = NULL;
}

/* Publish every table, in dependency order, then published_ns. */
static void publish_counts(Session *s)
{
    SessionIngest *g = s->ingest;
    seg_publish(&s->strings);
    seg_publish(&s->processes);
    seg_publish(&s->threads);
    seg_publish(&s->modules);
    for (uint32_t i = 0; i < s->processes.pending; i++)
        seg_publish(&proc_at(s, i)->map_changes);
    seg_publish(&s->nodes);
    seg_publish(&s->messages);
    seg_publish(&s->wakeups);
    seg_publish(&s->wait_samples);
    seg_publish(&s->wait_blocks);
    seg_publish(&s->cpu_samples);
    seg_publish(&s->marks);
    seg_publish(&s->lost);
    for (uint32_t i = 0; i < s->threads.pending; i++)
        seg_publish(&thread_at(s, i)->transitions);
    if (g->started) {
        uint64_t t = g->stopped ? g->stop_ns + 1u : g->last_ns;
        if (t > s->published_ns)
            atomic_store_release_u64(&s->published_ns, t);
    }
}

/* ------------------------------------------------- growth, stop, clear */

bool session_grow(Session *s)
{
    Arena *a[2] = { &s->tables, &s->data };
    bool ok = true;
    for (int i = 0; i < 2; i++)
        if (arena_nearly_full(a[i]) && !arena_chain(a[i]))
            ok = false;
    return ok;
}

static const char k_no_space[] = "Capture stopped: the session ran out of address space. "
                                 "The data recorded so far is kept.";

void session_stop_no_space(Session *s)
{
    SessionIngest *g = s->ingest;
    if (g->stopped)
        return;
    g->stopped = 1;
    g->stop_ns = g->last_ns;
    atomic_store_release_u32(&s->stop_reason, STOP_NO_SPACE);
    /* Best effort: the chain is tried at 75% so the current block normally
     * still has room; stop_reason tells the UI either way. */
    uint32_t str = string_add(s, k_no_space, (uint32_t)(sizeof k_no_space - 1u));
    SessionMessage *m = str == SESSION_NONE ? NULL : seg_push(&s->messages, &s->tables);
    if (m) {
        m->time_ns = g->last_ns;
        m->severity = SEVERITY_ERROR;
        m->code = MESSAGE_GENERIC;
        m->text = str;
    }
    if (g->started)
        (void)mark_add(s, g->stop_ns, SESSION_MARK_STOPPED, STOP_NO_SPACE);
}

/* A thread's current state as the first transition after a clear. */
static bool restate_threads(Session *s, SessionIngest *g, uint64_t t)
{
    for (uint32_t i = 0; i < s->threads.pending; i++) {
        SessionThread *th = thread_at(s, i);
        if ((th->flags & SESSION_THREAD_EXTERNAL) ||
            atomic_load_acquire_u64(&th->exited_ns) != SESSION_TIME_OPEN)
            continue;
        const IngestThread *tx = tx_at(g, i);
        SessionTransition *tr = seg_push(&th->transitions, &s->data);
        if (!tr)
            return false;
        tr->time_ns = t;
        tr->cpu = tx->cpu;
        tr->state = (uint16_t)tx->state;
    }
    return true;
}

void session_clear(Session *s)
{
    SessionIngest *g = s->ingest;
    uint32_t want = atomic_load_acquire_u32(&s->clear_request);
    if (want == atomic_load_acquire_u32(&s->epoch))
        return;
    /* Nothing reads the data arena now (the UI joined every reader before it
     * asked, and waits for the epoch), so it may be reset. */
    arena_reset(&s->data);
    seg_init(&s->wakeups, sizeof(SessionWakeup), 10);
    seg_init(&s->wait_samples, sizeof(SessionWaitSample), 10);
    seg_init(&s->wait_blocks, sizeof(SessionWaitBlock), 4);
    seg_init(&s->cpu_samples, sizeof(SessionCpuSample), 12);
    seg_init(&s->marks, sizeof(SessionMark), 6);
    seg_init(&s->lost, sizeof(SessionLost), 6);
    session_ingest_reset_data(s);

    if (g->started) {
        uint64_t t = g->stopped ? g->stop_ns : g->last_ns;
        uint64_t mt = g->stopped || t == 0 ? t : t - 1u; /* below published_ns: visible now */
        uint32_t state = atomic_load_acquire_u32(&s->state);
        uint32_t rate = atomic_load_acquire_u32(&s->rate_hz);
        g->gap_end_ns = t;
        bool ok = mark_add(s, mt, SESSION_MARK_CLEARED, rate);
        if (ok && state == CAPTURE_PAUSED && !g->stopped)
            ok = mark_add(s, mt, SESSION_MARK_PAUSED, rate);
        if (ok && g->stopped)
            ok = mark_add(s, mt, SESSION_MARK_STOPPED,
                          atomic_load_acquire_u32(&s->stop_reason));
        if (ok)
            ok = restate_threads(s, g, mt);
        if (!ok)
            session_stop_no_space(s); /* a freshly reset arena has no room: cannot happen in practice */
    }
    publish_counts(s);
    atomic_store_release_u32(&s->epoch, want);
}

void session_publish(Session *s)
{
    SessionIngest *g = s->ingest;
    if (!g->stopped && !session_grow(s))
        session_stop_no_space(s);
    publish_counts(s);
    session_clear(s); /* runs only when a clear is pending */
}

void session_ingest_reset_data(Session *s)
{
    SessionIngest *g = s->ingest;
    g->block_min = UINT64_MAX;
    for (uint32_t i = 0; i < s->threads.pending; i++) {
        tx_at(g, i)->last_wakeup = SESSION_NONE;
        seg_init(&thread_at(s, i)->transitions, sizeof(SessionTransition), 4);
    }
}
