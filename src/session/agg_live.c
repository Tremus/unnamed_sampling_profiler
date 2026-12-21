/* Live results: incremental folding on the UI thread and rebuilds on a worker
 * (plan 4.4, 4.7, T2g). See agg_live.h.
 *
 * Handover. The UI posts a LiveJob (the query copied into the job's own
 * arena) under the lock; the worker takes it, builds, releases the job and
 * offers a LiveOffer, pushed into the result's own arena, through the AggSlot
 * (an atomic exchange). The UI takes it at the start of a frame; from then on
 * only the UI thread touches that result.
 *
 * Generation watch. Every build and fold goes through a Watch, an AggResolver
 * that forwards to the real one and notes whether the answers depend on
 * symbols that may still change (provisional or no-function keys, inlined
 * frames, a name search, a leaf_caller "no" given while the generation moved
 * since the fold began). A result's watch_gen is the generation read when the
 * first build or fold that depended on them began, UINT64_MAX when none did.
 * A provisional answer given at generation g means the module was not
 * published at g, so its publication advances the generation past watch_gen;
 * the result is then rebuilt. */
#include <pthread.h>
#include <string.h>

#include "session/agg_live.h"

#define WATCH_NONE UINT64_MAX

typedef struct {
    Arena        arena;      /* holds this job and its query lists */
    SessionQuery q;
    uint64_t     serial;
    uint64_t     win_start, win_end;
    uint32_t     width_px;
    uint32_t     reserved;
    AggFuncKey   func;       /* AGG_LIVE_SOURCE */
} LiveJob;

typedef struct {
    void    *result;         /* the LiveOffer lives in this result's arena */
    uint64_t watch_gen;
} LiveOffer;

struct AggLive {
    Arena              arena;     /* this struct */
    Arena              qarena;    /* UI: the lists of q */
    AggLiveKind        kind;
    const Session     *s;
    const AggResolver *worker_r;
    AggLiveNotify      notify;
    void              *user;

    pthread_t          thread;
    pthread_mutex_t    lock;
    pthread_cond_t     wake;      /* worker: a job or quit */
    pthread_cond_t     idle;      /* UI: no job and not building */
    LiveJob           *job;       /* lock */
    bool               building;  /* lock */
    bool               quit;      /* lock */

    uint64_t           latest;    /* atomic, written by the UI: the current serial */
    uint64_t           nospace;   /* atomic, written by the worker: serial of a build that ran out */
    uint64_t           builds;    /* atomic, written by the worker */
    AggSlot            slot;

    /* UI thread only */
    void              *cur;
    uint64_t           cur_watch;
    AggStatus          status;
    bool               have_query;
    bool               dropped;   /* agg_live_drop until _rebuild or _set_query: post nothing */
    SessionQuery       q;
    uint64_t           win_start, win_end;
    uint32_t           width_px;
    bool               have_func; /* AGG_LIVE_SOURCE: a function is set */
    AggFuncKey         func;
};

/* ----------------------------------------------------------------- watch */

typedef struct {
    AggResolver        pub;
    const AggResolver *in;
    uint32_t           hit;
    uint64_t           start;     /* the generation when the build or fold began */
} Watch;

static uint32_t w_frames(void *ctx, const AggFrameRef *f, uint32_t flags, AggFuncKey *out, uint32_t max)
{
    Watch *w = ctx;
    uint32_t k = w->in->frames(w->in->ctx, f, flags, out, max);
    if (flags & AGG_RESOLVE_INLINED)
        w->hit = 1;
    for (uint32_t i = 0; i < k && i < max; i++)
        if ((out[i].flags & AGG_FUNC_PROVISIONAL) || out[i].reserved)
            w->hit = 1;
    return k;
}

static bool w_is_system(void *ctx, SymModule m)
{
    Watch *w = ctx;
    return w->in->is_system(w->in->ctx, m);
}

static bool w_name_matches(void *ctx, const AggFuncKey *k, const char *text, uint32_t len)
{
    Watch *w = ctx;
    w->hit = 1;
    return w->in->name_matches(w->in->ctx, k, text, len);
}

static uint64_t w_generation(void *ctx)
{
    Watch *w = ctx;
    return w->in->generation(w->in->ctx);
}

static bool w_leaf_caller(void *ctx, const AggFrameRef *leaf)
{
    Watch *w = ctx;
    bool yes = w->in->leaf_caller(w->in->ctx, leaf);
    /* "no" may only mean "pending": if the module was published between this
     * answer and the lookup of the leaf's key, that key comes back resolved
     * and nothing else would show that the splice was skipped */
    if (!yes && w->in->generation && w->in->generation(w->in->ctx) != w->start)
        w->hit = 1;
    return yes;
}

static uint64_t w_image_offset(void *ctx, const AggFrameRef *f, uint32_t flags)
{
    Watch *w = ctx;
    return w->in->image_offset(w->in->ctx, f, flags);
}

static void watch_init(Watch *w, const AggResolver *in)
{
    memset(w, 0, sizeof *w);
    w->in = in;
    w->start = in->generation ? in->generation(in->ctx) : 0;
    w->pub.ctx = w;
    w->pub.frames = w_frames;
    w->pub.is_system = in->is_system ? w_is_system : NULL;
    w->pub.name_matches = in->name_matches ? w_name_matches : NULL;
    w->pub.generation = in->generation ? w_generation : NULL;
    w->pub.leaf_caller = in->leaf_caller ? w_leaf_caller : NULL;
    w->pub.image_offset = in->image_offset ? w_image_offset : NULL;
}

static uint64_t generation_of(const AggResolver *r)
{
    return r->generation ? r->generation(r->ctx) : 0;
}

/* ----------------------------------------------------------------- kinds */

static AggStatus kind_fold(AggLiveKind k, void *res, const Session *s, const SessionSnapshot *upto,
                           const AggResolver *r, const AggCancel *c)
{
    switch (k) {
    case AGG_LIVE_PROFILE: return agg_profile_fold(res, s, upto, r, c);
    case AGG_LIVE_WAITS:   return agg_waits_fold(res, s, upto, r, c);
    case AGG_LIVE_CHART:   return agg_chart_fold(res, s, upto, r, c);
    case AGG_LIVE_SOURCE:  return agg_source_fold(res, s, upto, r, c);
    default:               return AGG_DONE; /* the timeline has no fold */
    }
}

static void kind_release(AggLiveKind k, void *res)
{
    switch (k) {
    case AGG_LIVE_PROFILE:  agg_profile_release(res); break;
    case AGG_LIVE_WAITS:    agg_waits_release(res); break;
    case AGG_LIVE_CHART:    agg_chart_release(res); break;
    case AGG_LIVE_TIMELINE: agg_timeline_release(res); break;
    case AGG_LIVE_SOURCE:   agg_source_release(res); break;
    }
}

static AggHeader *header(void *res) { return res; }

/* ------------------------------------------------------------------ jobs */

static const void *dup_list(Arena *a, const void *src, size_t bytes, bool *ok)
{
    if (!bytes || !src)
        return NULL;
    void *d = arena_push(a, bytes);
    if (!d) {
        *ok = false;
        return NULL;
    }
    memcpy(d, src, bytes);
    return d;
}

/* *dst = *src with the lists copied into a. */
static bool copy_lists(Arena *a, SessionQuery *dst, const SessionQuery *src)
{
    bool ok = true;
    *dst = *src;
    dst->threads = dup_list(a, src->threads, (size_t)src->thread_count * sizeof(uint32_t), &ok);
    dst->processes = dup_list(a, src->processes, (size_t)src->process_count * sizeof(uint32_t), &ok);
    dst->modules = dup_list(a, src->modules, (size_t)src->module_count * sizeof(SymModule), &ok);
    dst->search = dup_list(a, src->search, src->search_len, &ok);
    if (!dst->threads) dst->thread_count = 0;
    if (!dst->processes) dst->process_count = 0;
    if (!dst->modules) dst->module_count = 0;
    if (!dst->search) dst->search_len = 0;
    return ok;
}

static void job_free(LiveJob *j)
{
    if (j) {
        Arena a = j->arena;
        arena_release(&a);
    }
}

/* UI: replace the queued job with a build of the current query and window
 * under serial. */
static void post(AggLive *l, uint64_t serial)
{
    if (!l->have_query || (l->kind == AGG_LIVE_TIMELINE && l->width_px == 0) ||
        (l->kind == AGG_LIVE_SOURCE && !l->have_func))
        return;
    Arena a;
    LiveJob *j = NULL;
    if (arena_init(&a, (size_t)1 << 20)) {
        j = arena_push(&a, sizeof *j);
        if (!j || !copy_lists(&a, &j->q, &l->q)) {
            arena_release(&a);
            j = NULL;
        }
    }
    if (!j) {
        l->status = AGG_NO_SPACE;
        return;
    }
    j->arena = a;
    j->serial = serial;
    j->win_start = l->win_start;
    j->win_end = l->win_end;
    j->width_px = l->width_px;
    j->func = l->func;
    pthread_mutex_lock(&l->lock);
    LiveJob *old = l->job;
    l->job = j;
    pthread_cond_signal(&l->wake);
    pthread_mutex_unlock(&l->lock);
    job_free(old);
}

/* ---------------------------------------------------------------- worker */

/* NULL when cancelled or out of space (*st says which). */
static LiveOffer *build(AggLive *l, const LiveJob *j, AggStatus *st)
{
    AggCancel c = { &l->latest, j->serial };
    SessionSnapshot snap;
    session_snapshot(l->s, &snap);
    Watch w;
    watch_init(&w, l->worker_r);
    void *res = NULL;
    *st = AGG_NO_SPACE;
    switch (l->kind) {
    case AGG_LIVE_PROFILE: res = agg_profile_create(&j->q, j->serial); break;
    case AGG_LIVE_WAITS:   res = agg_waits_create(&j->q, j->serial); break;
    case AGG_LIVE_CHART:   res = agg_chart_create(&j->q, j->serial); break;
    case AGG_LIVE_SOURCE:  res = agg_source_create(&j->q, j->serial, &j->func); break;
    case AGG_LIVE_TIMELINE:
        res = agg_timeline_build(l->s, &snap, &j->q, j->serial, j->win_start, j->win_end,
                                 j->width_px, &c, st);
        break;
    }
    if (!res) {
        *st = AGG_NO_SPACE;
        return NULL;
    }
    if (l->kind != AGG_LIVE_TIMELINE)
        *st = kind_fold(l->kind, res, l->s, &snap, &w.pub, &c);
    LiveOffer *o = *st == AGG_DONE ? arena_push(&header(res)->arena, sizeof *o) : NULL;
    if (!o) {
        if (*st == AGG_DONE)
            *st = AGG_NO_SPACE;
        kind_release(l->kind, res);
        return NULL;
    }
    o->result = res;
    o->watch_gen = w.hit ? w.start : WATCH_NONE; /* <= AggHeader.symbols_generation */
    return o;
}

static void *worker_main(void *arg)
{
    AggLive *l = arg;
    for (;;) {
        pthread_mutex_lock(&l->lock);
        while (!l->job && !l->quit)
            pthread_cond_wait(&l->wake, &l->lock);
        if (l->quit) {
            pthread_mutex_unlock(&l->lock);
            break;
        }
        LiveJob *j = l->job;
        l->job = NULL;
        l->building = true;
        pthread_mutex_unlock(&l->lock);

        AggStatus st;
        LiveOffer *o = build(l, j, &st);
        if (st == AGG_NO_SPACE)
            atomic_store_release_u64(&l->nospace, j->serial);
        job_free(j);
        if (o) {
            LiveOffer *stale = agg_slot_offer(&l->slot, o);
            if (stale)
                kind_release(l->kind, stale->result);
        }
        atomic_store_release_u64(&l->builds, atomic_load_acquire_u64(&l->builds) + 1u);

        pthread_mutex_lock(&l->lock);
        l->building = false;
        if (!l->job)
            pthread_cond_broadcast(&l->idle);
        pthread_mutex_unlock(&l->lock);
        if (o && l->notify)
            l->notify(l->user);
    }
    return NULL;
}

/* -------------------------------------------------------------------- UI */

AggLive *agg_live_create(AggLiveKind kind, const Session *s, const AggResolver *worker,
                         AggLiveNotify notify, void *user)
{
    if (!s || !worker || !worker->frames || (unsigned)kind > AGG_LIVE_SOURCE)
        return NULL;
    Arena a;
    if (!arena_init(&a, (size_t)1 << 20))
        return NULL;
    AggLive *l = arena_push(&a, sizeof *l);
    if (!l) {
        arena_release(&a);
        return NULL;
    }
    memset(l, 0, sizeof *l);
    l->arena = a;
    if (!arena_init(&l->qarena, (size_t)1 << 20)) {
        arena_release(&a);
        return NULL;
    }
    l->kind = kind;
    l->s = s;
    l->worker_r = worker;
    l->notify = notify;
    l->user = user;
    l->cur_watch = WATCH_NONE;
    l->latest = 1;
    bool lock = pthread_mutex_init(&l->lock, NULL) == 0;
    bool wake = pthread_cond_init(&l->wake, NULL) == 0;
    bool idle = pthread_cond_init(&l->idle, NULL) == 0;
    if (lock && wake && idle && pthread_create(&l->thread, NULL, worker_main, l) == 0)
        return l;
    if (lock) pthread_mutex_destroy(&l->lock);
    if (wake) pthread_cond_destroy(&l->wake);
    if (idle) pthread_cond_destroy(&l->idle);
    arena_release(&l->qarena);
    arena_release(&a);
    return NULL;
}

static uint64_t bump_serial(AggLive *l)
{
    uint64_t v = l->latest + 1u; /* only the UI writes latest */
    atomic_store_release_u64(&l->latest, v);
    return v;
}

static void release_cur(AggLive *l)
{
    if (l->cur)
        kind_release(l->kind, l->cur);
    l->cur = NULL;
    l->cur_watch = WATCH_NONE;
}

/* Cancel what runs, forget what is queued, wait for the worker, release
 * every result. */
static void quiesce(AggLive *l)
{
    bump_serial(l);
    pthread_mutex_lock(&l->lock);
    LiveJob *old = l->job;
    l->job = NULL;
    while (l->building)
        pthread_cond_wait(&l->idle, &l->lock);
    pthread_mutex_unlock(&l->lock);
    job_free(old);
    LiveOffer *o = agg_slot_take(&l->slot);
    if (o)
        kind_release(l->kind, o->result);
    release_cur(l);
}

void agg_live_destroy(AggLive *l)
{
    if (!l)
        return;
    quiesce(l);
    pthread_mutex_lock(&l->lock);
    l->quit = true;
    pthread_cond_signal(&l->wake);
    pthread_mutex_unlock(&l->lock);
    pthread_join(l->thread, NULL);
    LiveOffer *o = agg_slot_take(&l->slot);
    if (o)
        kind_release(l->kind, o->result);
    pthread_mutex_destroy(&l->lock);
    pthread_cond_destroy(&l->wake);
    pthread_cond_destroy(&l->idle);
    arena_release(&l->qarena);
    Arena a = l->arena;
    arena_release(&a);
}

void agg_live_set_query(AggLive *l, const SessionQuery *q)
{
    arena_reset(&l->qarena);
    if (!copy_lists(&l->qarena, &l->q, q)) {
        l->have_query = false;
        l->status = AGG_NO_SPACE;
        bump_serial(l);
        return;
    }
    if (l->kind == AGG_LIVE_WAITS)
        l->q.mode = QUERY_WAITING;
    l->have_query = true;
    l->dropped = false;
    l->status = AGG_DONE;
    post(l, bump_serial(l));
}

void agg_live_set_func(AggLive *l, const AggFuncKey *func)
{
    if (l->kind != AGG_LIVE_SOURCE)
        return;
    if (func ? l->have_func && memcmp(&l->func, func, sizeof *func) == 0 : !l->have_func)
        return;
    l->have_func = func != NULL;
    if (func)
        l->func = *func;
    else
        memset(&l->func, 0, sizeof l->func);
    /* the old function's result is never shown for the new one; a build of it
     * is cancelled, and one offered later has an old serial and is released */
    release_cur(l);
    uint64_t serial = bump_serial(l);
    if (!func) { /* nothing to build: forget a queued build of the old function */
        pthread_mutex_lock(&l->lock);
        LiveJob *old = l->job;
        l->job = NULL;
        if (!l->building)
            pthread_cond_broadcast(&l->idle);
        pthread_mutex_unlock(&l->lock);
        job_free(old);
        return;
    }
    if (!l->dropped) { /* a new function is a new query: a past out-of-space is forgotten */
        l->status = AGG_DONE;
        post(l, serial);
    }
}

void agg_live_set_window(AggLive *l, uint64_t start_ns, uint64_t end_ns, uint32_t width_px)
{
    l->win_start = start_ns;
    l->win_end = end_ns;
    l->width_px = width_px;
    /* no cancel: agg_live_frame builds the newest window when the worker is free */
    if (!l->dropped && !l->cur && !agg_live_busy(l))
        post(l, l->latest);
}

void agg_live_drop(AggLive *l)
{
    l->dropped = true; /* the session may be clearing: nothing may read it */
    quiesce(l);
}

void agg_live_rebuild(AggLive *l)
{
    l->status = AGG_DONE;
    l->dropped = false;
    post(l, bump_serial(l));
}

bool agg_live_busy(AggLive *l)
{
    pthread_mutex_lock(&l->lock);
    bool b = l->job || l->building;
    pthread_mutex_unlock(&l->lock);
    return b;
}

void agg_live_wait_idle(AggLive *l)
{
    pthread_mutex_lock(&l->lock);
    while (l->job || l->building)
        pthread_cond_wait(&l->idle, &l->lock);
    pthread_mutex_unlock(&l->lock);
}

const void *agg_live_current(const AggLive *l) { return l->cur; }
uint64_t agg_live_serial(const AggLive *l) { return l->latest; }
AggStatus agg_live_status(const AggLive *l) { return l->status; }
uint64_t agg_live_builds(const AggLive *l) { return atomic_load_acquire_u64(&l->builds); }

/* Whether the worker is free and nothing waits in the slot. */
static bool worker_free(AggLive *l)
{
    return !agg_live_busy(l) && atomic_load_acquire_ptr(&l->slot.pending) == NULL;
}

const void *agg_live_frame(AggLive *l, const SessionSnapshot *snap, const AggResolver *r)
{
    bool need = false;
    /* a finished build: the current query's replaces the result, others go */
    LiveOffer *o = agg_slot_take(&l->slot);
    if (o) {
        void *res = o->result;
        if (header(res)->serial == l->latest && header(res)->folded.epoch == snap->epoch) {
            release_cur(l);
            l->cur = res;
            l->cur_watch = o->watch_gen;
        } else {
            /* built at another epoch than this frame's: build again */
            need = header(res)->serial == l->latest;
            kind_release(l->kind, res);
        }
    }
    if (l->have_query && atomic_load_acquire_u64(&l->nospace) == l->latest)
        l->status = AGG_NO_SPACE;

    /* a clear the caller did not drop for: the data is gone (safety net) */
    if (l->cur && header(l->cur)->folded.epoch != snap->epoch) {
        release_cur(l);
        need = true;
    }

    /* fold what was published since */
    if (l->cur && l->kind != AGG_LIVE_TIMELINE && snap->time_ns > header(l->cur)->folded.time_ns) {
        Watch w;
        watch_init(&w, r);
        if (kind_fold(l->kind, l->cur, l->s, snap, &w.pub, NULL) != AGG_DONE) {
            release_cur(l); /* totals are not consistent: drop, do not draw */
            l->status = AGG_NO_SPACE;
        } else if (w.hit && w.start < l->cur_watch) {
            l->cur_watch = w.start;
        }
    }

    /* rebuilds that do not cancel anything: only while the worker is free */
    if (l->have_query && !l->dropped && l->status == AGG_DONE && worker_free(l)) {
        if (l->kind == AGG_LIVE_TIMELINE) {
            const AggTimeline *t = l->cur;
            if (!t ? l->width_px != 0 && need :
                t->start_ns != l->win_start || t->end_ns != l->win_end || t->width_px != l->width_px ||
                (t->h.folded.time_ns < snap->time_ns && t->h.folded.time_ns < t->end_ns))
                post(l, l->latest);
        } else if (need || (l->cur && l->cur_watch != WATCH_NONE && generation_of(r) > l->cur_watch)) {
            post(l, l->latest);
        }
    }
    return l->cur;
}
