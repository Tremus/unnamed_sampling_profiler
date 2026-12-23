/* Flame graph view: the aggregated flame graph (width is the
 * weight of the samples through a function, built from AggProfile.tree) and,
 * as its second mode, the time-ordered flame chart of one thread (AggChart).
 * cui_flame_graph draws both; this file builds its span arrays and keeps only
 * UI state: the mode, the zoom, the chart's thread and which span the user
 * clicked, never a copy of the model.
 *
 * The graph's boxes are laid out again each frame, bounded: boxes narrower
 * than 1/16384 of the whole are left out and at most GRAPH_CAP are made, so
 * a result with millions of nodes costs the same as a small one. The chart's
 * spans for the chosen thread are cached and rebuilt only when the result
 * changes. Names come from a label cache (one lookup per distinct function,
 * cleared when the symbol generation changes); no comparator ever looks up a
 * symbol. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/atomic.h"
#include "ui/flame_layout.h"
#include "ui/func_label.h"
#include "ui/label_cache.h"
#include "ui/view.h"
#include "ui/view_flame.h"

#define GRAPH_CAP      30000u
#define GRAPH_DIV      16384u   /* boxes narrower than whole / GRAPH_DIV are not made */
#define CHART_CAP      100000u  /* spans of one thread; the most recent when there are more */
#define THREAD_LIST    512u

enum { MODE_GRAPH, MODE_CHART };

typedef struct FlameState {
    int         mode;
    int         cfg_mode;     /* screenshot: the mode to start in */
    uint32_t    epoch;        /* session epoch the state belongs to */
    bool        has_epoch;

    /* label cache */
    LabelCache  labels;
    uint64_t    lab_symgen;

    /* graph */
    cui_flame_view gview;
    int         gsel;
    uint64_t    gsel_path;    /* the box clicked here ... */
    uint32_t    gsel_gen;     /* ... for this selection generation */
    FlameBox   *boxes;
    cui_flame_span *gspans;
    uint32_t   *gname;
    uint32_t    gcap;

    /* chart */
    cui_flame_view cview;
    int         csel;
    uint32_t    thread;       /* chosen thread, SESSION_NONE: the one with most spans */
    uint32_t    cthread;      /* the thread the cache holds */
    uint32_t    c_req;        /* the `thread` it was built for (the fallback may differ) */
    const AggChart *c_ptr;    /* cache key: the result, its fold state, thread */
    uint64_t    c_serial, c_time;
    uint32_t    c_samples, c_waits, c_spans;
    uint32_t    cname_epoch;  /* label epoch the name offsets in cname belong to */
    bool        c_valid;
    FlameRef   *refs;         /* the chart's spans of cthread, trimmed, in drawing order */
    cui_flame_span *cspans;
    uint32_t   *cname;
    uint32_t    cn, ccap;
    bool        c_truncated;
    uint32_t   *counts;       /* spans per thread */
    uint32_t    counts_n;
    uint32_t    csel_gen;     /* selection generation the chart's `csel` was resolved for */
    bool        csel_own;     /* the user clicked a span here for csel_gen */
    uint64_t    csel_start;   /* identity of the clicked span: start and depth */
    uint32_t    csel_depth;
    bool        csel_dirty;
} FlameState;

static FlameState g_fl = { .gsel = -1, .csel = -1, .thread = SESSION_NONE, .cthread = SESSION_NONE };

void view_flame_configure(bool screenshot, const char *mode)
{
    g_fl.cfg_mode = MODE_GRAPH;
    if (screenshot && mode && (mode[0] == 'c' || mode[0] == 'C')) g_fl.cfg_mode = MODE_CHART;
    g_fl.mode = g_fl.cfg_mode;
}

static const AggTreeNode *flame_tnode(const AggProfile *p, uint32_t i) { return (const AggTreeNode *)seg_at(&p->tree, i); }
static const AggFunction *flame_tfunc(const AggProfile *p, uint32_t i) { return (const AggFunction *)seg_at(&p->functions, i); }

/* Arrays of one count: boxes or refs, the cui spans and the name offsets. */
static bool grow3(void **a, size_t ea, void **b, size_t eb, void **c, size_t ec, uint32_t *cap, uint32_t need)
{
    if (need <= *cap) return true;
    uint32_t nc = *cap ? *cap : 1024;
    while (nc < need) nc *= 2;
    void *na = realloc(*a, (size_t)nc * ea);
    if (na) *a = na;
    void *nb = realloc(*b, (size_t)nc * eb);
    if (nb) *b = nb;
    void *nn = realloc(*c, (size_t)nc * ec);
    if (nn) *c = nn;
    if (!na || !nb || !nn) return false;   /* all three keep their old size (cap too) */
    *cap = nc;
    return true;
}

/* ------------------------------------------------------------ label cache */

static uint64_t flame_mix(uint64_t h, uint64_t v)
{
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h *= 0xff51afd7ed558ccdull;
    return h ^ (h >> 32);
}

static uint64_t flame_key_hash(const AggFuncKey *k)
{
    uint64_t h = flame_mix(0x1234567ull, k->flags);
    h = flame_mix(h, k->module);
    h = flame_mix(h, k->start);
    h = flame_mix(h, k->inl_line);
    h = flame_mix(h, (uint64_t)(uintptr_t)k->inl_name);
    h = flame_mix(h, (uint64_t)(uintptr_t)k->inl_file);
    return h;
}

static void label_format(void *ctx, const AggFuncKey *key, char *buf, size_t cap)
{
    view_func_name((const ViewCtx *)ctx, key, buf, cap);
}

static uint32_t label_off(FlameState *s, const ViewCtx *vc, const AggFuncKey *key)
{
    return lc_get(&s->labels, key, label_format, (void *)vc);
}

/* Before a frame builds anything. The limits are above what one frame can add
 * (GRAPH_CAP + CHART_CAP keys of at most LABEL_TEXT_MAX bytes), so a clear
 * never repeats on the next frame. */
static void label_frame(FlameState *s, const ViewCtx *vc)
{
    uint64_t gen = vc->symbols->ops->generation(vc->symbols);
    if (gen != s->lab_symgen) {
        lc_clear(&s->labels);
        s->lab_symgen = gen;
    }
    lc_frame(&s->labels, 2u * (GRAPH_CAP + CHART_CAP), (size_t)(GRAPH_CAP + CHART_CAP) * (LABEL_TEXT_MAX + 1) * 2);
}

/* ------------------------------------------------------------------ reset */

static void state_reset(FlameState *s)
{
    memset(&s->gview, 0, sizeof s->gview);
    memset(&s->cview, 0, sizeof s->cview);
    s->gsel = s->csel = -1;
    s->gsel_gen = 0;
    s->gsel_path = 0;
    s->thread = SESSION_NONE;
    s->cthread = SESSION_NONE;
    s->c_valid = false;
    s->c_ptr = NULL;
    s->cn = 0;
    s->counts_n = 0;
    s->csel_own = false;
    s->csel_dirty = true;
    lc_clear(&s->labels);
}

/* ------------------------------------------------------------------ graph */

typedef struct TreeCtx { const AggProfile *p; } TreeCtx;
static const AggTreeNode *tree_at(const void *ctx, uint32_t n) { return flame_tnode(((const TreeCtx *)ctx)->p, n); }
static uint64_t tree_key_hash(const void *ctx, uint32_t n)
{
    const AggProfile *p = ((const TreeCtx *)ctx)->p;
    return flame_key_hash(&flame_tfunc(p, flame_tnode(p, n)->func)->key);
}

static const AggFuncKey *box_key(const AggProfile *p, const FlameBox *b)
{
    return &flame_tfunc(p, flame_tnode(p, b->node)->func)->key;
}

static char g_line[320];

static void describe_key(const ViewCtx *vc, const AggFuncKey *key, char *name, size_t cap)
{
    char mod[96];
    view_func_name(vc, key, name, cap);
    view_func_module(vc, key, mod, sizeof mod);
    if (mod[0]) {
        size_t n = strlen(name);
        snprintf(name + n, cap - n, "  (%s)", mod);
    }
}

static void draw_graph(ViewCtx *vc, FlameState *s, const AggProfile *p)
{
    cui_ctx *ui = vc->ui;
    ViewState *vs = vc->state;
    uint64_t whole = flame_tnode(p, 0)->total_ns;
    if (seg_count(&p->tree) < 2 || whole == 0) {
        cui_text(ui, "No samples in this range.", .color = CUI_COLOR_TEXT_MUTED);
        return;
    }
    if (!grow3((void **)&s->boxes, sizeof *s->boxes, (void **)&s->gspans, sizeof *s->gspans,
               (void **)&s->gname, sizeof *s->gname, &s->gcap, GRAPH_CAP)) return;
    TreeCtx tc = { p };
    FlameTree ft = { &tc, tree_at, tree_key_hash };
    int truncated = 0;
    /* the cut-off follows the zoom: boxes under 1/GRAPH_DIV of the visible range are left out,
     * and boxes outside it are not made, so zooming in reveals detail at the same cost */
    uint64_t vis_a, vis_b;
    flame_visible_range(s->gview.start, s->gview.end, whole, &vis_a, &vis_b);
    uint32_t n = flame_graph_layout(&ft, (vis_b - vis_a) / GRAPH_DIV, vis_a, vis_b, s->boxes, GRAPH_CAP, &truncated);

    for (uint32_t i = 0; i < n; i++) {
        const FlameBox *b = &s->boxes[i];
        s->gname[i] = label_off(s, vc, box_key(p, b));
        s->gspans[i] = (cui_flame_span){ NULL, flame_ns_to_s(b->start_ns), flame_ns_to_s(b->end_ns), (int)b->depth, 0 };
    }
    for (uint32_t i = 0; i < n; i++) s->gspans[i].name = lc_text(&s->labels, s->gname[i]);

    /* The selected box: the one clicked here while the selection is still that click,
     * else the heaviest use of the shared selected function (selected elsewhere, or
     * the clicked key changed identity when symbols arrived). */
    s->gsel = -1;
    if (vs->has_selected) {
        bool own = s->gsel_gen == vs->selection_gen;
        for (uint32_t i = 0; own && i < n; i++)
            if (s->boxes[i].path == s->gsel_path && memcmp(box_key(p, &s->boxes[i]), &vs->selected, sizeof vs->selected) == 0) {
                s->gsel = (int)i;
                break;
            }
        uint64_t best = 0;
        bool found = s->gsel >= 0;
        for (uint32_t i = 0; !found && i < n; i++) {
            uint64_t w = s->boxes[i].end_ns - s->boxes[i].start_ns;
            if (w > best && memcmp(box_key(p, &s->boxes[i]), &vs->selected, sizeof vs->selected) == 0) {
                best = w;
                s->gsel = (int)i;   /* not the first: the heaviest */
            }
        }
    }

    cui_flame_result r = cui_flame_graph(ui, "flame_graph", s->gspans, (int)n, &s->gview, &s->gsel);
    if (r.selection_changed) {
        if (s->gsel >= 0 && (uint32_t)s->gsel < n) {
            const AggFuncKey *k = box_key(p, &s->boxes[s->gsel]);
            if (k->flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED)) view_deselect(vs);
            else view_select(vs, k);
            s->gsel_path = s->boxes[s->gsel].path;
        } else view_deselect(vs);
        s->gsel_gen = vs->selection_gen;
    }

    /* Details of the box under the pointer, else the selected one. */
    int show = r.hovered >= 0 && (uint32_t)r.hovered < n ? r.hovered : s->gsel;
    if (show >= 0 && (uint32_t)show < n) {
        const FlameBox *b = &s->boxes[show];
        const AggTreeNode *tn = flame_tnode(p, b->node);
        char name[320], tot[32], self[32];
        describe_key(vc, box_key(p, b), name, sizeof name);
        view_format_ns(tn->total_ns, tot, sizeof tot);
        view_format_ns(tn->self_ns, self, sizeof self);
        snprintf(g_line, sizeof g_line, "%s: total %s (%.1f%%), self %s, %u samples", name, tot,
                 100.0 * (double)tn->total_ns / (double)whole, self, (unsigned)tn->total_samples);
    } else if (vs->has_selected && s->gsel < 0) {
        char name[320];
        describe_key(vc, &vs->selected, name, sizeof name);
        snprintf(g_line, sizeof g_line, "Selected %s: no box of it is shown here (outside the zoom, or too narrow%s).", name,
                 truncated ? "; zoom in" : "");
    } else {
        char tot[32];
        view_format_ns(whole, tot, sizeof tot);
        snprintf(g_line, sizeof g_line, "%s over %u samples%s. Click a box to select its function.", tot,
                 (unsigned)flame_tnode(p, 0)->total_samples, truncated ? "; narrow boxes are left out, zoom in for them" : "");
    }
    cui_muted(ui, g_line);
}

/* ------------------------------------------------------------------ chart */

static const AggChartSpan *cspan(const AggChart *c, uint32_t i) { return (const AggChartSpan *)seg_at(&c->spans, i); }

/* The thread with most spans; lowest index on a tie; SESSION_NONE when none. */
static uint32_t busiest(const FlameState *s)
{
    uint32_t best = SESSION_NONE;
    for (uint32_t i = 0; i < s->counts_n; i++)
        if (s->counts[i] && (best == SESSION_NONE || s->counts[i] > s->counts[best])) best = i;
    return best;
}

static const char *thread_text(const ViewCtx *vc, uint32_t t, char *buf, size_t cap)
{
    const SessionThread *th = session_thread(vc->session, t);
    uint32_t name = atomic_load_acquire_u32(&th->name);
    const SessionString *str = name && name < vc->snap->strings ? session_string(vc->session, name) : NULL;
    if (str && str->ptr[0]) snprintf(buf, cap, "%s (%llu)", str->ptr, (unsigned long long)th->tid);
    else snprintf(buf, cap, "thread %llu", (unsigned long long)th->tid);
    return buf;
}

/* Rebuilds the cached spans of the effective thread when the result, its fold
 * state, the thread or the label cache changed. One pass over the chart's spans
 * to count per thread, one more to collect the thread's most recent CHART_CAP. */
static void chart_cache(ViewCtx *vc, FlameState *s, const AggChart *ch)
{
    uint32_t nspans = seg_count(&ch->spans);
    bool same = s->c_valid && s->c_ptr == ch && s->c_serial == ch->h.serial && s->c_time == ch->h.folded.time_ns &&
                s->c_samples == ch->h.folded.cpu_samples && s->c_waits == ch->h.folded.wait_samples &&
                s->c_spans == nspans && s->c_req == s->thread;
    if (same) return;

    uint32_t nthreads = vc->snap->threads;
    if (nthreads > s->counts_n) {
        uint32_t *q = realloc(s->counts, (size_t)nthreads * sizeof *q);
        if (!q) return;
        s->counts = q;
    }
    s->counts_n = nthreads;
    memset(s->counts, 0, (size_t)nthreads * sizeof *s->counts);
    for (uint32_t i = 0; i < nspans; i++) {
        uint32_t t = cspan(ch, i)->thread;
        if (t < nthreads) s->counts[t]++;
    }
    uint32_t th = s->thread;
    if (th == SESSION_NONE || th >= nthreads || !s->counts[th]) th = busiest(s);

    s->cn = 0;
    s->c_truncated = false;
    if (th != SESSION_NONE) {
        uint32_t want = s->counts[th] < CHART_CAP ? s->counts[th] : CHART_CAP;
        s->c_truncated = s->counts[th] > CHART_CAP;
        if (grow3((void **)&s->refs, sizeof *s->refs, (void **)&s->cspans, sizeof *s->cspans,
                  (void **)&s->cname, sizeof *s->cname, &s->ccap, want)) {
            {
                uint32_t k = 0;
                for (uint32_t i = nspans; i-- > 0 && k < want;) {   /* newest first, so a cap drops the oldest */
                    const AggChartSpan *sp = cspan(ch, i);
                    if (sp->thread != th || sp->end_ns <= sp->start_ns) continue;
                    s->refs[k++] = (FlameRef){ sp->start_ns, sp->end_ns, i, sp->depth };
                }
                flame_ref_sort(s->refs, k);
                k = flame_ref_trim(s->refs, k);
                for (uint32_t i = 0; i < k; i++) {
                    const AggChartSpan *sp = cspan(ch, s->refs[i].idx);
                    s->cname[i] = label_off(s, vc, &sp->key);
                    s->cspans[i] = (cui_flame_span){ NULL, flame_ns_to_s(s->refs[i].start_ns), flame_ns_to_s(s->refs[i].end_ns),
                                                     (int)s->refs[i].depth, 0 };
                }
                s->cn = k;
            }
        }
    }
    s->cthread = th;
    s->c_req = s->thread;
    s->c_ptr = ch;
    s->c_serial = ch->h.serial;
    s->c_time = ch->h.folded.time_ns;
    s->c_samples = ch->h.folded.cpu_samples;
    s->c_waits = ch->h.folded.wait_samples;
    s->c_spans = nspans;
    s->cname_epoch = s->labels.epoch;
    s->c_valid = true;
    s->csel_dirty = true;   /* the indices changed */
}

static void draw_chart(ViewCtx *vc, FlameState *s, const AggChart *ch)
{
    cui_ctx *ui = vc->ui;
    ViewState *vs = vc->state;
    chart_cache(vc, s, ch);

    /* the thread picker: threads with spans, the effective one shown */
    uint32_t list[THREAD_LIST];
    uint32_t nl = 0;
    int cur = 0;
    for (uint32_t t = 0; t < s->counts_n && nl < THREAD_LIST; t++)
        if (s->counts[t]) list[nl++] = t;
    if (s->cthread != SESSION_NONE) {
        bool in = false;
        for (uint32_t i = 0; i < nl; i++) if (list[i] == s->cthread) { in = true; cur = (int)i; }
        if (!in && nl) { list[nl - 1] = s->cthread; cur = (int)nl - 1; }
    }
    if (nl) {
        const char **items = cui_frame_alloc(ui, sizeof *items * nl);
        if (items) {
            for (uint32_t i = 0; i < nl; i++) {
                char *b = cui_frame_alloc(ui, 96);
                items[i] = b ? thread_text(vc, list[i], b, 96) : "thread";
            }
            int pick = cur;
            if (cui_select(ui, "flame_thread", items, (int)nl, &pick, .width = CUI_PX(240), .searchable = true) && pick != cur && pick >= 0 && (uint32_t)pick < nl) {
                s->thread = list[pick];
                s->csel = -1;
                memset(&s->cview, 0, sizeof s->cview);
                chart_cache(vc, s, ch);
            }
        }
    }

    if (s->cn == 0) {
        cui_text(ui, "No spans in this range.", .color = CUI_COLOR_TEXT_MUTED);
        return;
    }
    uint32_t n = s->cn;
    if (s->cname_epoch != s->labels.epoch) {   /* names cleared (symbols moved on): resolve again, the spans stay */
        for (uint32_t i = 0; i < n; i++) s->cname[i] = label_off(s, vc, &cspan(ch, s->refs[i].idx)->key);
        s->cname_epoch = s->labels.epoch;
    }
    for (uint32_t i = 0; i < n; i++) s->cspans[i].name = lc_text(&s->labels, s->cname[i]);

    /* Resolve the selected span when the indices or the selection changed: the
     * span the user clicked, else the longest use of the shared selected function. */
    if (s->csel_dirty || s->csel_gen != vs->selection_gen) {
        s->csel = -1;
        if (vs->has_selected) {
            bool own = s->csel_own && s->csel_gen == vs->selection_gen;
            for (uint32_t i = 0; own && i < n; i++)
                if (s->refs[i].depth == s->csel_depth && cspan(ch, s->refs[i].idx)->start_ns == s->csel_start &&
                    memcmp(&cspan(ch, s->refs[i].idx)->key, &vs->selected, sizeof vs->selected) == 0) {
                    s->csel = (int)i;
                    break;
                }
            uint64_t best = 0;
            bool found = s->csel >= 0;
            for (uint32_t i = 0; !found && i < n; i++) {
                uint64_t w = s->refs[i].end_ns - s->refs[i].start_ns;
                if (w > best && memcmp(&cspan(ch, s->refs[i].idx)->key, &vs->selected, sizeof vs->selected) == 0) {
                    best = w;
                    s->csel = (int)i;
                }
            }
        }
        s->csel_dirty = false;
        s->csel_gen = vs->selection_gen;
    }

    cui_flame_result r = cui_flame_graph(ui, "flame_chart", s->cspans, (int)n, &s->cview, &s->csel);
    if (r.selection_changed) {
        if (s->csel >= 0 && (uint32_t)s->csel < n) {
            const AggChartSpan *sp = cspan(ch, s->refs[s->csel].idx);
            if (sp->key.flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED)) view_deselect(vs);
            else view_select(vs, &sp->key);
            s->csel_start = sp->start_ns;
            s->csel_depth = s->refs[s->csel].depth;
            s->csel_own = true;
        } else {
            view_deselect(vs);
            s->csel_own = false;
        }
        s->csel_gen = vs->selection_gen;
    }

    int show = r.hovered >= 0 && (uint32_t)r.hovered < n ? r.hovered : s->csel;
    if (show >= 0 && (uint32_t)show < n) {
        const AggChartSpan *sp = cspan(ch, s->refs[show].idx);
        char name[320], dur[32];
        describe_key(vc, &sp->key, name, sizeof name);
        view_format_ns(s->refs[show].end_ns - s->refs[show].start_ns, dur, sizeof dur);   /* as drawn, after trimming */
        snprintf(g_line, sizeof g_line, "%s: %s, depth %u", name, dur, (unsigned)s->refs[show].depth);
    } else {
        snprintf(g_line, sizeof g_line, "%u spans of one thread, time runs left to right%s. Click a span to select its function.",
                 (unsigned)n, s->c_truncated ? "; only the most recent are shown" : "");
    }
    cui_muted(ui, g_line);
}

/* ------------------------------------------------------------------- draw */

void view_flame_draw(ViewCtx *vc)
{
    cui_ctx *ui = vc->ui;
    FlameState *s = &g_fl;

    if (vc->stale || !s->has_epoch || s->epoch != vc->snap->epoch) {
        state_reset(s);   /* a clear: thread indices, times and node paths start over */
        if (!vc->stale) { s->epoch = vc->snap->epoch; s->has_epoch = true; }
    }
    if (vc->stale) {
        view_placeholder(vc, "Flame graph", "Clearing.");
        return;
    }
    label_frame(s, vc);

    static const char *const modes[] = { "Flame graph", "Flame chart" };
    cui_column(ui, .gap = 4, .pad = 6) {
        cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
            int m = s->mode;
            if (cui_segmented(ui, "flame_mode", modes, 2, &m)) s->mode = m;
            if (s->mode == MODE_GRAPH) {
                const AggProfile *p = vc->profile;
                cui_muted(ui, p ? (vc->state->query.mode == QUERY_WAITING ? "Width is time waited." : "Width is time on CPU.")
                                : "");
            }
        }
        if (s->mode == MODE_GRAPH) {
            if (!vc->profile) cui_text(ui, "Waiting for samples.", .color = CUI_COLOR_TEXT_MUTED);
            else draw_graph(vc, s, vc->profile);
        } else {
            if (!vc->chart) cui_text(ui, "Waiting for samples.", .color = CUI_COLOR_TEXT_MUTED);
            else draw_chart(vc, s, vc->chart);
        }
    }

    /* screenshots have no pointer: show the selected-function highlight on the busiest function */
    if (vc->screenshot && !vc->state->has_selected && vc->profile && seg_count(&vc->profile->functions) > 1) {
        const AggProfile *p = vc->profile;
        const AggFunction *best = NULL;
        for (uint32_t i = 0; i < seg_count(&p->functions); i++) {
            const AggFunction *f = flame_tfunc(p, i);
            if (f->key.flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED)) continue;
            if (!best || f->self_ns > best->self_ns) best = f;
        }
        if (best && best->self_ns) view_select(vc->state, &best->key);
    }
}
