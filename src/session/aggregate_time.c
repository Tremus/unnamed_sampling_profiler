/* AggWaits, AggChart and AggTimeline.
 *
 * Waits: every wait sample in the query (overlap rule: counted once,
 * weighted by the overlap; an unknown-duration wait counts with weight 0) goes
 * to a leaf of a private top-down tree; a leaf is one row (total, maximum,
 * count, wakers). The wake-up that ended the wait names the waker; a wake-up
 * made in an interrupt handler is counted apart and blames no thread.
 *
 * Chart: per thread, a stack of open spans, one per frame, in a private tree
 * shared with the waits builder's stack mapping (agg_stack.c, which splices the
 * link register like AggProfile). A sample whose path agrees with the open
 * stack extends the common prefix; the rest closes and the new frames open.
 * On-CPU samples of one thread continue each other when the next one starts
 * within half a period of the previous one's end; otherwise the spans end at
 * the previous sample plus one period. Waiting: each wait is an interval,
 * clipped to the range; only waits that touch continue each other.
 *
 * Timeline: for a window and a pixel width, one lane per thread, its state
 * transitions merged to pixel columns, and the CPU series. */
#include <stdlib.h>
#include <string.h>

#include "session/agg_stack.h"

/* ---------------------------------------------------------------- common */

static void *atime_copy_list(Arena *a, const void *src, size_t bytes)
{
    if (!bytes || !src)
        return NULL;
    void *d = arena_push(a, bytes);
    if (d)
        memcpy(d, src, bytes);
    return d;
}

/* Copies the lists of q into a (the struct itself was copied already). */
static bool copy_query(Arena *a, SessionQuery *pq, const SessionQuery *q)
{
    bool ok = true;
    if (q->thread_count) {
        pq->threads = atime_copy_list(a, q->threads, (size_t)q->thread_count * sizeof(uint32_t));
        ok = ok && pq->threads;
    }
    if (q->process_count) {
        pq->processes = atime_copy_list(a, q->processes, (size_t)q->process_count * sizeof(uint32_t));
        ok = ok && pq->processes;
    }
    if (q->module_count) {
        pq->modules = atime_copy_list(a, q->modules, (size_t)q->module_count * sizeof(SymModule));
        ok = ok && pq->modules;
    }
    if (q->search_len) {
        pq->search = atime_copy_list(a, q->search, q->search_len);
        ok = ok && pq->search;
    }
    return ok;
}

/* ----------------------------------------------------------------- waits */

typedef struct {
    AggStackMap sm;
    Table       rtab;      /* tree leaf node -> row */
    uint32_t    started;
} WaitsIndex;

typedef struct {
    AggWaits   *w;
    WaitsIndex *x;
} WaitsCtx;

static bool row_eq(const void *ctx, uint32_t idx, const void *key)
{
    return ((const AggWaitRow *)seg_at((const SegArray *)ctx, idx))->node == *(const uint32_t *)key;
}

static AggWaitRow *row_get(AggWaits *w, WaitsIndex *x, uint32_t node)
{
    uint64_t h = mix64(node);
    uint32_t r = table_find(&x->rtab, h, row_eq, &w->rows, &node);
    if (r != SESSION_NONE)
        return seg_at(&w->rows, r);
    AggWaitRow *row = seg_push(&w->rows, &w->h.arena);
    if (!row)
        return NULL;
    row->node = node;
    row->first_waker = SESSION_NONE;
    r = w->rows.pending - 1u;
    if (!table_add(&w->h.arena, &x->rtab, h, r)) {
        w->rows.pending--;
        return NULL;
    }
    return row;
}

static bool add_waker(AggWaits *w, AggWaitRow *row, uint32_t thread, uint32_t process,
                      uint64_t weight)
{
    for (uint32_t i = row->first_waker; i != SESSION_NONE; ) {
        AggWaker *k = seg_at(&w->wakers, i);
        if (k->thread == thread && k->process == process) {
            k->total_ns += weight;
            k->count++;
            return true;
        }
        i = k->next;
    }
    AggWaker *k = seg_push(&w->wakers, &w->h.arena);
    if (!k)
        return false;
    k->thread = thread;
    k->process = process;
    k->total_ns = weight;
    k->count = 1;
    k->next = row->first_waker;
    row->first_waker = w->wakers.pending - 1u;
    return true;
}

static int waits_cb(void *ctx, const SessionWaitSample *sw, uint64_t weight)
{
    WaitsCtx *c = ctx;
    AggWaits *w = c->w;
    AggStackMap *sm = &c->x->sm;
    if (!agg_stackmap_thread_ok(sm, sw->thread))
        return 0;
    uint32_t node;
    int ok = agg_stackmap_map(sm, sw->node, sw->lr, sw->time_ns, &node);
    if (ok <= 0)
        return ok;
    AggWaitRow *row = row_get(w, c->x, node);
    if (!row)
        return -1;

    /* the waker, before anything is counted, so a failure leaves no half row */
    uint32_t wthread = SESSION_NONE, wprocess = SESSION_NONE;
    bool interrupt = false, have = false;
    if (sw->wakeup != SESSION_NONE && sw->wakeup < sm->upto->wakeups) {
        const SessionWakeup *wk = session_wakeup(sm->s, sw->wakeup);
        have = true;
        if (wk->flags & WAKEUP_IN_INTERRUPT) {
            interrupt = true;
        } else {
            wthread = wk->waker;
            wprocess = wk->waker_process;
        }
    }
    if (have && !interrupt && !add_waker(w, row, wthread, wprocess, weight))
        return -1;

    row->total_ns += weight;
    if (weight > row->max_ns)
        row->max_ns = weight;
    row->count++;
    if (sw->flags & SAMPLE_WAIT_UNKNOWN)
        row->unknown_duration++;
    if (!have)
        row->no_wakeup++;
    else if (interrupt)
        row->interrupt_wakeups++;

    /* the row's tree: totals along the chain, self at the leaf */
    AggTreeNode *n = seg_at(&w->tree, node);
    n->self_ns += weight;
    n->self_samples++;
    for (uint32_t u = node; u != SESSION_NONE; u = n->parent) {
        n = seg_at(&w->tree, u);
        n->total_ns += weight;
        n->total_samples++;
    }
    return 1;
}

AggWaits *agg_waits_create(const SessionQuery *q, uint64_t serial)
{
    Arena a;
    if (!arena_init(&a, AGG_ARENA_RESERVE))
        return NULL;
    AggWaits *w = arena_push(&a, sizeof *w);
    WaitsIndex *x = w ? arena_push(&a, sizeof *x) : NULL;
    if (!x) {
        arena_release(&a);
        return NULL;
    }
    memset(w, 0, sizeof *w);
    memset(x, 0, sizeof *x);
    w->h.arena = a;
    w->h.query = *q;
    w->h.query.mode = QUERY_WAITING;
    w->h.serial = serial;
    w->index = x;
    Arena *ar = &w->h.arena;
    seg_init(&w->functions, sizeof(AggFunction), 8);
    seg_init(&w->tree, sizeof(AggTreeNode), 10);
    seg_init(&w->rows, sizeof(AggWaitRow), 8);
    seg_init(&w->wakers, sizeof(AggWaker), 8);
    if (!copy_query(ar, &w->h.query, q) ||
        !agg_stackmap_init(&x->sm, ar, &w->h.query, &w->functions, &w->tree)) {
        Arena tmp = w->h.arena;
        arena_release(&tmp);
        return NULL;
    }
    seg_publish(&w->tree);
    return w;
}

AggStatus agg_waits_fold(AggWaits *w, const Session *s, const SessionSnapshot *upto,
                         const AggResolver *r, const AggCancel *cancel)
{
    WaitsIndex *x = w->index;
    if (!x->started) {
        x->started = 1;
        w->h.symbols_generation = r->generation ? r->generation(r->ctx) : 0;
    }
    if (!agg_stackmap_begin(&x->sm, s, upto, r))
        return AGG_NO_SPACE;
    WaitsCtx c = { w, x };
    uint32_t next = w->h.folded.wait_samples;
    AggStatus st = agg_wait_scan(s, &w->h.query, upto, &next, cancel, waits_cb, &c);
    agg_stackmap_publish(&x->sm);
    seg_publish(&w->rows);
    seg_publish(&w->wakers);
    uint32_t cpu = w->h.folded.cpu_samples;
    w->h.folded = *upto;
    w->h.folded.cpu_samples = cpu;
    w->h.folded.wait_samples = next;
    return st;
}

void agg_waits_release(AggWaits *w)
{
    if (!w)
        return;
    Arena a = w->h.arena;
    arena_release(&a);
}

/* ----------------------------------------------------------------- chart */

#define PATH_MAX_FRAMES 65535u

typedef struct {
    uint32_t span;     /* index into spans */
    uint32_t tnode;    /* tree node of this frame */
} ChartOpen;

typedef struct {
    ChartOpen *open;   /* the open stack, outermost first */
    uint32_t   n, cap;
    uint64_t   last_end; /* end of the thread's latest sample */
} ChartThread;

typedef struct {
    AggStackMap sm;
    AggRate     rate;
    ChartThread *th;
    uint32_t     thcap;
    uint32_t    *path;    /* scratch: PATH_MAX_FRAMES tree nodes */
    uint32_t     started;
} ChartIndex;

static uint64_t clip_end(const AggChart *ch, uint64_t e)
{
    return e > ch->h.query.end_ns ? ch->h.query.end_ns : e;
}

static void close_open(AggChart *ch, ChartThread *t, uint32_t from, uint64_t end)
{
    for (uint32_t i = from; i < t->n; i++)
        ((AggChartSpan *)seg_at(&ch->spans, t->open[i].span))->end_ns = clip_end(ch, end);
    t->n = from;
}

/* One sample (or wait) of a thread whose stack is tree node tnode, over
 * [begin, end); tol: how far past the thread's previous end it may start and
 * still continue the open spans. False: no space. */
static bool chart_sample(AggChart *ch, ChartIndex *x, uint32_t thread, uint32_t tnode,
                         uint64_t begin, uint64_t end, uint64_t tol)
{
    ChartThread *t = &x->th[thread];
    SegArray *tree = x->sm.tree;
    const AggTreeNode *tn = seg_at(tree, tnode);
    uint32_t len = tn->depth > 1u ? tn->depth - 1u : 0u;   /* frames below the process level */
    uint32_t skip = len > PATH_MAX_FRAMES ? len - PATH_MAX_FRAMES : 0u;
    len -= skip;
    uint32_t u = tnode;
    for (uint32_t i = 0; i < skip; i++)
        u = ((const AggTreeNode *)seg_at(tree, u))->parent;
    for (uint32_t i = len; i-- > 0; u = ((const AggTreeNode *)seg_at(tree, u))->parent)
        x->path[i] = u;

    bool cont = t->n > 0 && begin <= t->last_end + tol;
    uint32_t k = 0;
    if (cont)
        while (k < t->n && k < len && t->open[k].tnode == x->path[k])
            k++;
    close_open(ch, t, k, cont && begin < t->last_end ? begin : t->last_end);
    if (k < len && t->n + (len - k) > t->cap) {
        uint32_t cap = t->cap ? t->cap : 16u;
        while (cap < len)
            cap *= 2u;
        ChartOpen *no = arena_push(&ch->h.arena, (size_t)cap * sizeof *no);
        if (!no)
            return false;
        if (t->n)
            memcpy(no, t->open, (size_t)t->n * sizeof *no);
        t->open = no;
        t->cap = cap;
    }
    for (uint32_t i = k; i < len; i++) {
        const AggTreeNode *pn = seg_at(tree, x->path[i]);
        AggChartSpan *sp = seg_push(&ch->spans, &ch->h.arena);
        if (!sp) {
            t->last_end = end;
            return false;
        }
        sp->start_ns = begin;
        sp->end_ns = clip_end(ch, end);
        sp->key = ((const AggFunction *)seg_at(x->sm.functions, pn->func))->key;
        sp->thread = thread;
        sp->depth = (uint16_t)i;
        t->open[t->n].span = ch->spans.pending - 1u;
        t->open[t->n].tnode = x->path[i];
        t->n++;
    }
    t->last_end = end;
    return true;
}

typedef struct {
    AggChart   *ch;
    ChartIndex *x;
} ChartCtx;

static int chart_wait_cb(void *ctx, const SessionWaitSample *sw, uint64_t weight)
{
    (void)weight;
    ChartCtx *c = ctx;
    uint64_t b, e;
    if (!agg_wait_clip(sw, &c->ch->h.query, &b, &e))
        return 0; /* unknown duration: no interval to draw */
    if (!agg_stackmap_thread_ok(&c->x->sm, sw->thread))
        return 0;
    uint32_t node;
    int ok = agg_stackmap_map(&c->x->sm, sw->node, sw->lr, sw->time_ns, &node);
    if (ok <= 0)
        return ok;
    return chart_sample(c->ch, c->x, sw->thread, node, b, e, 0) ? 1 : -1;
}

static AggStatus chart_fold_cpu(AggChart *ch, ChartIndex *x, const Session *s,
                                const SessionSnapshot *upto, const AggCancel *cancel)
{
    const SessionQuery *q = &ch->h.query;
    uint32_t i = ch->h.folded.cpu_samples, n = upto->cpu_samples;
    if (i < n && session_cpu_sample(s, i)->time_ns < q->start_ns) {
        uint32_t lo = i, hi = n; /* first sample with time >= start_ns */
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2u;
            if (session_cpu_sample(s, mid)->time_ns < q->start_ns) lo = mid + 1u; else hi = mid;
        }
        i = lo;
    }
    AggStatus st = AGG_DONE;
    for (; i < n; i++) {
        if ((i & 1023u) == 0 && agg_cancelled(cancel)) {
            st = AGG_CANCELLED;
            break;
        }
        const SessionCpuSample *sm = session_cpu_sample(s, i);
        if (sm->time_ns >= upto->time_ns || sm->time_ns >= q->end_ns)
            break;
        uint64_t period = agg_rate_period(&x->rate, s, upto, sm->time_ns);
        if (!agg_stackmap_thread_ok(&x->sm, sm->thread))
            continue;
        uint32_t node;
        int ok = agg_stackmap_map(&x->sm, sm->node, sm->lr, sm->time_ns, &node);
        if (ok == 0)
            continue;
        if (ok < 0 || !chart_sample(ch, x, sm->thread, node, sm->time_ns, sm->time_ns + period,
                                    period / 2u)) {
            st = AGG_NO_SPACE;
            break;
        }
    }
    ch->h.folded.cpu_samples = i;
    return st;
}

AggChart *agg_chart_create(const SessionQuery *q, uint64_t serial)
{
    Arena a;
    if (!arena_init(&a, AGG_ARENA_RESERVE))
        return NULL;
    AggChart *ch = arena_push(&a, sizeof *ch);
    ChartIndex *x = ch ? arena_push(&a, sizeof *x) : NULL;
    if (!x) {
        arena_release(&a);
        return NULL;
    }
    memset(ch, 0, sizeof *ch);
    memset(x, 0, sizeof *x);
    ch->h.arena = a;
    ch->h.query = *q;
    ch->h.serial = serial;
    ch->index = x;
    Arena *ar = &ch->h.arena;
    seg_init(&ch->spans, sizeof(AggChartSpan), 10);
    /* the private tree and function table live in the index, not in the result */
    SegArray *fns = arena_push(ar, sizeof *fns);
    SegArray *tree = fns ? arena_push(ar, sizeof *tree) : NULL;
    x->path = tree ? arena_push(ar, (size_t)PATH_MAX_FRAMES * sizeof *x->path) : NULL;
    if (!x->path || !copy_query(ar, &ch->h.query, q)) {
        Arena tmp = ch->h.arena;
        arena_release(&tmp);
        return NULL;
    }
    seg_init(fns, sizeof(AggFunction), 8);
    seg_init(tree, sizeof(AggTreeNode), 10);
    if (!agg_stackmap_init(&x->sm, ar, &ch->h.query, fns, tree)) {
        Arena tmp = ch->h.arena;
        arena_release(&tmp);
        return NULL;
    }
    seg_publish(tree);
    return ch;
}

AggStatus agg_chart_fold(AggChart *ch, const Session *s, const SessionSnapshot *upto,
                         const AggResolver *r, const AggCancel *cancel)
{
    ChartIndex *x = ch->index;
    if (!x->started) {
        x->started = 1;
        ch->h.symbols_generation = r->generation ? r->generation(r->ctx) : 0;
    }
    if (!agg_stackmap_begin(&x->sm, s, upto, r))
        return AGG_NO_SPACE;
    if (upto->threads > x->thcap) {
        uint32_t cap = x->thcap ? x->thcap : 64u;
        while (cap < upto->threads)
            cap *= 2u;
        ChartThread *nt = arena_push(&ch->h.arena, (size_t)cap * sizeof *nt);
        if (!nt)
            return AGG_NO_SPACE;
        memset(nt, 0, (size_t)cap * sizeof *nt);
        if (x->thcap)
            memcpy(nt, x->th, (size_t)x->thcap * sizeof *nt);
        x->th = nt;
        x->thcap = cap;
    }
    AggStatus st;
    if (ch->h.query.mode == QUERY_WAITING) {
        ChartCtx c = { ch, x };
        uint32_t next = ch->h.folded.wait_samples;
        st = agg_wait_scan(s, &ch->h.query, upto, &next, cancel, chart_wait_cb, &c);
        ch->h.folded.wait_samples = next;
    } else {
        st = chart_fold_cpu(ch, x, s, upto, cancel);
    }
    /* an open span ends where its thread's latest sample ended; a later fold
     * extends it */
    for (uint32_t t = 0; t < x->thcap; t++) {
        ChartThread *th = &x->th[t];
        for (uint32_t i = 0; i < th->n; i++)
            ((AggChartSpan *)seg_at(&ch->spans, th->open[i].span))->end_ns = clip_end(ch, th->last_end);
    }
    agg_stackmap_publish(&x->sm);
    seg_publish(&ch->spans);
    uint32_t cpu = ch->h.folded.cpu_samples, wait = ch->h.folded.wait_samples;
    ch->h.folded = *upto;
    ch->h.folded.cpu_samples = cpu;
    ch->h.folded.wait_samples = wait;
    return st;
}

void agg_chart_release(AggChart *ch)
{
    if (!ch)
        return;
    Arena a = ch->h.arena;
    arena_release(&a);
}

/* -------------------------------------------------------------- timeline */

#define TL_WIDTH_MAX 16384u

typedef struct {
    AggTimeline *t;
    uint64_t     start, total;   /* the window */
    uint32_t     W;
    uint64_t    *run_ns;         /* per column, RUNNING time of all lanes */
    AggLane     *lane;
    uint64_t     dur[4];         /* the open column, by state (0 unknown) */
    uint64_t     acc_b, acc_e;
    uint32_t     acc_col;
    bool         acc_on;
    uint32_t     last_span;      /* SESSION_NONE: none in this lane yet */
    bool         last_pure;
    bool         nospace;
} Tl;

/* Start of column c (c <= W): the smallest time with column(time) >= c, so
 * every time x has column floor(x * W / total) and columns tile the window. */
static uint64_t col_start(const Tl *L, uint32_t c)
{
    uint64_t q = L->total / L->W, r = L->total % L->W;
    return L->start + q * c + (r * c + L->W - 1u) / L->W;
}

static uint32_t col_of(const Tl *L, uint64_t x)
{
    uint32_t c = (uint32_t)((double)(x - L->start) * L->W / (double)L->total);
    if (c >= L->W)
        c = L->W - 1u;
    while (c > 0 && col_start(L, c) > x)
        c--;
    while (c + 1u < L->W && col_start(L, c + 1u) <= x)
        c++;
    return c;
}

static void tl_push_pure(Tl *L, uint16_t state, uint64_t b, uint64_t e)
{
    AggTimeline *t = L->t;
    if (L->last_span != SESSION_NONE && L->last_pure) {
        AggLaneSpan *p = seg_at(&t->spans, L->last_span);
        if (p->state == state && p->end_ns == b) {
            p->end_ns = e;
            return;
        }
    }
    AggLaneSpan *sp = seg_push(&t->spans, &t->h.arena);
    if (!sp) {
        L->nospace = true;
        return;
    }
    sp->start_ns = b;
    sp->end_ns = e;
    sp->state = state;
    L->last_span = t->spans.pending - 1u;
    L->last_pure = true;
}

static void tl_flush(Tl *L)
{
    if (!L->acc_on)
        return;
    L->acc_on = false;
    uint32_t nz = 0, only = 0;
    uint64_t sum = 0;
    for (uint32_t i = 0; i < 4; i++)
        if (L->dur[i]) {
            nz++;
            only = i;
            sum += L->dur[i];
        }
    if (nz == 1) {
        tl_push_pure(L, (uint16_t)only, L->acc_b, L->acc_e);
    } else if (nz > 1) {
        AggLaneSpan *sp = seg_push(&L->t->spans, &L->t->h.arena);
        if (!sp) {
            L->nospace = true;
        } else {
            sp->start_ns = L->acc_b;
            sp->end_ns = L->acc_e;
            sp->state = AGG_LANE_MIXED;
            sp->running = (uint16_t)(L->dur[SESSION_STATE_RUNNING] * 65535u / sum);
            sp->waiting = (uint16_t)(L->dur[SESSION_STATE_WAITING] * 65535u / sum);
            sp->preempted = (uint16_t)(L->dur[SESSION_STATE_PREEMPTED] * 65535u / sum);
            L->last_span = L->t->spans.pending - 1u;
            L->last_pure = false;
        }
    }
    memset(L->dur, 0, sizeof L->dur);
}

/* One state interval of the lane, inside the window. */
static void tl_emit(Tl *L, uint32_t st, uint64_t b, uint64_t e)
{
    if (e <= b)
        return;
    AggLane *ln = L->lane;
    if (st == SESSION_STATE_RUNNING)
        ln->running_ns += e - b;
    else if (st == SESSION_STATE_WAITING)
        ln->waiting_ns += e - b;
    else if (st == SESSION_STATE_PREEMPTED)
        ln->preempted_ns += e - b;
    while (b < e && !L->nospace) {
        uint32_t col = col_of(L, b);
        uint64_t cs = col_start(L, col), ce = col_start(L, col + 1u);
        if (b == cs && e >= ce) {
            /* whole columns [col, last) are in this state */
            tl_flush(L);
            uint32_t last = e >= col_start(L, L->W) ? L->W : col_of(L, e);
            if (last <= col)
                last = col + 1u;
            uint64_t eb = col_start(L, last);
            if (st == SESSION_STATE_RUNNING)
                for (uint32_t c = col; c < last; c++)
                    L->run_ns[c] += col_start(L, c + 1u) - col_start(L, c);
            tl_push_pure(L, (uint16_t)st, b, eb);
            b = eb;
            continue;
        }
        uint64_t se = e < ce ? e : ce;
        if (L->acc_on && L->acc_col != col)
            tl_flush(L);
        if (!L->acc_on) {
            L->acc_on = true;
            L->acc_col = col;
            L->acc_b = b;
        }
        L->acc_e = se;
        L->dur[st] += se - b;
        if (st == SESSION_STATE_RUNNING)
            L->run_ns[col] += se - b;
        b = se;
    }
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static bool lane_thread_ok(const SessionQuery *q, const Session *s, uint32_t ti)
{
    const SessionThread *th = session_thread(s, ti);
    if (th->flags & SESSION_THREAD_EXTERNAL)
        return false;
    if (q->thread_count && !agg_in_sorted(q->threads, q->thread_count, ti))
        return false;
    if (q->process_count && !agg_in_sorted(q->processes, q->process_count, th->process))
        return false;
    return true;
}

/* One lane. */
static void build_lane(Tl *L, const Session *s, const SessionSnapshot *at, uint32_t ti,
                       uint64_t win_end)
{
    const SessionThread *th = session_thread(s, ti);
    const SegArray *tr = &th->transitions;
    uint32_t cnt = seg_count(tr);
    while (cnt && ((const SessionTransition *)seg_at(tr, cnt - 1u))->time_ns >= at->time_ns)
        cnt--;   /* binary search not needed: only the tail can be invisible */

    uint64_t lb = th->created_ns;
    if (cnt && ((const SessionTransition *)seg_at(tr, 0))->time_ns < lb)
        lb = ((const SessionTransition *)seg_at(tr, 0))->time_ns;
    uint64_t le = atomic_load_acquire_u64(&th->exited_ns);
    if (le > at->time_ns)
        le = at->time_ns;
    uint64_t lo = lb > L->start ? lb : L->start, hi = le < win_end ? le : win_end;
    if (hi <= lo)
        return;

    AggLane *ln = seg_push(&L->t->lanes, &L->t->h.arena);
    if (!ln) {
        L->nospace = true;
        return;
    }
    ln->thread = ti;
    ln->process = th->process;
    ln->first_span = L->t->spans.pending;
    L->lane = ln;
    L->last_span = SESSION_NONE;
    L->last_pure = false;
    L->acc_on = false;
    memset(L->dur, 0, sizeof L->dur);

    /* the last transition at or before lo gives the state there */
    uint32_t a = 0, b = cnt;
    while (a < b) {
        uint32_t mid = a + (b - a) / 2u;
        if (((const SessionTransition *)seg_at(tr, mid))->time_ns <= lo) a = mid + 1u; else b = mid;
    }
    uint32_t i = a;   /* first transition after lo */
    uint32_t state = i ? ((const SessionTransition *)seg_at(tr, i - 1u))->state : SESSION_STATE_UNKNOWN;
    uint64_t from = lo;
    for (; i < cnt; i++) {
        const SessionTransition *x = seg_at(tr, i);
        if (x->time_ns >= hi)
            break;
        tl_emit(L, state, from, x->time_ns);
        from = x->time_ns;
        state = x->state <= SESSION_STATE_PREEMPTED ? x->state : SESSION_STATE_UNKNOWN;
    }
    tl_emit(L, state, from, hi);
    tl_flush(L);
    ln->span_count = (uint32_t)(L->t->spans.pending - ln->first_span);
    seg_publish(&L->t->spans);
    seg_publish(&L->t->lanes);
}

AggTimeline *agg_timeline_build(const Session *s, const SessionSnapshot *at, const SessionQuery *q,
                                uint64_t serial, uint64_t start_ns, uint64_t end_ns,
                                uint32_t width_px, const AggCancel *c, AggStatus *status)
{
    *status = AGG_DONE;
    Arena a;
    if (!arena_init(&a, AGG_ARENA_RESERVE))
        return NULL;
    AggTimeline *t = arena_push(&a, sizeof *t);
    if (!t) {
        arena_release(&a);
        return NULL;
    }
    memset(t, 0, sizeof *t);
    t->h.arena = a;
    t->h.query = *q;
    t->h.serial = serial;
    t->h.folded = *at;
    t->start_ns = start_ns;
    t->end_ns = end_ns;
    t->width_px = width_px;
    seg_init(&t->lanes, sizeof(AggLane), 6);
    seg_init(&t->spans, sizeof(AggLaneSpan), 8);
    Arena *ar = &t->h.arena;
    if (!copy_query(ar, &t->h.query, q)) {
        Arena tmp = t->h.arena;
        arena_release(&tmp);
        return NULL;
    }
    uint32_t W = width_px > TL_WIDTH_MAX ? TL_WIDTH_MAX : width_px;
    t->cpu.start_ns = start_ns;
    if (end_ns <= start_ns || W == 0) {
        seg_publish(&t->lanes);
        seg_publish(&t->spans);
        return t;
    }
    Tl L;
    memset(&L, 0, sizeof L);
    L.t = t;
    L.start = start_ns;
    L.total = end_ns - start_ns;
    L.W = W;
    L.run_ns = arena_push(ar, (size_t)W * sizeof *L.run_ns);
    t->cpu.cores = arena_push(ar, (size_t)W * sizeof *t->cpu.cores);
    uint64_t *order = arena_push(ar, (size_t)(at->threads ? at->threads : 1u) * sizeof *order);
    if (!L.run_ns || !t->cpu.cores || !order) {
        *status = AGG_NO_SPACE;
        return t;
    }
    memset(L.run_ns, 0, (size_t)W * sizeof *L.run_ns);
    t->cpu.count = W;
    t->cpu.bucket_ns = L.total / W ? L.total / W : 1u;

    uint32_t n = 0;
    for (uint32_t i = 0; i < at->threads; i++)
        if (lane_thread_ok(q, s, i))
            order[n++] = ((uint64_t)session_thread(s, i)->process << 32) | i;
    qsort(order, n, sizeof *order, cmp_u64);

    for (uint32_t k = 0; k < n && !L.nospace; k++) {
        if (agg_cancelled(c)) {
            *status = AGG_CANCELLED;
            break;
        }
        build_lane(&L, s, at, (uint32_t)order[k], end_ns);
    }
    if (L.nospace)
        *status = AGG_NO_SPACE;
    for (uint32_t col = 0; col < W; col++) {
        uint64_t len = col_start(&L, col + 1u) - col_start(&L, col);
        t->cpu.cores[col] = len ? (float)((double)L.run_ns[col] / (double)len) : 0.0f;
    }
    seg_publish(&t->lanes);
    seg_publish(&t->spans);
    return t;
}

void agg_timeline_release(AggTimeline *t)
{
    if (!t)
        return;
    Arena a = t->h.arena;
    arena_release(&a);
}
