/* Timeline view (plan 3.3, 4.7, 4.9): the CPU usage graph above, one lane per
 * thread grouped by process below, drag to select a range. Everything is
 * drawn from the AggTimeline; the only state kept here is the trace view's own
 * zoom, scroll and folded lanes, which belong to the widget. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "ui/view.h"

#define NS 1e9

enum { COL_RUNNING, COL_WAITING, COL_PREEMPTED, COL_UNKNOWN, COL_MIXED, COL_COUNT };

/* A span's color_key is its state + 1 (0 would hash the name); the trace view
 * takes colors[color_key % count], so the table is handed over rotated by one. */
static const cui_color k_colors[COL_COUNT] = {
    CUI_RGB(0x4caf6e), /* running */
    CUI_RGB(0x5b8def), /* waiting */
    CUI_RGB(0xe0a030), /* preempted */
    CUI_RGB(0x555a63), /* unknown */
    CUI_RGB(0x9a86c8), /* mixed */
};

#define FOLD_THREADS 8192u

static cui_trace_view s_view;                 /* zoom, scroll and the measured range */
static uint8_t        s_folded[FOLD_THREADS / 8]; /* lanes the user folded, by thread index */
static bool           s_zoomed;               /* the user zoomed or panned: stop forcing the whole window */
static uint32_t       s_epoch;                /* session epoch the statics belong to */
static uint32_t       s_synced_gen = UINT32_MAX;  /* query_gen the marks were last taken from */

static const char *base_name(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static bool folded(uint32_t thread)
{ return thread < FOLD_THREADS && (s_folded[thread >> 3] >> (thread & 7)) & 1; }

static void set_folded(uint32_t thread, bool on)
{
    if (thread >= FOLD_THREADS) return;
    if (on) s_folded[thread >> 3] |= (uint8_t)(1u << (thread & 7));
    else    s_folded[thread >> 3] &= (uint8_t)~(1u << (thread & 7));
}

static const char *string_at(const ViewCtx *vc, uint32_t idx)
{
    if (idx == 0 || idx >= vc->snap->strings) return NULL;
    const char *p = session_string(vc->session, idx)->ptr;
    return p && *p ? p : NULL;
}

static char *fmt_frame(cui_ctx *ui, const char *fmt, ...) CUI_PRINTF(2, 3);
static char *fmt_frame(cui_ctx *ui, const char *fmt, ...)
{
    char tmp[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    return cui_frame_strdup(ui, tmp);
}

/* The measured range follows the query when something else changed it. */
static void sync_marks(const ViewCtx *vc, uint64_t base)
{
    const ViewState *vs = vc->state;
    if (vs->query_gen == s_synced_gen) return;
    s_synced_gen = vs->query_gen;
    bool ranged = vs->query.start_ns > base || vs->query.end_ns != SESSION_TIME_OPEN;
    if (!ranged) { s_view.mark_start = s_view.mark_end = 0; return; }
    uint64_t s = vs->query.start_ns > base ? vs->query.start_ns : base;
    uint64_t e = vs->query.end_ns == SESSION_TIME_OPEN ? vc->snap->time_ns : vs->query.end_ns;
    s_view.mark_start = (double)(s - base) / NS;
    s_view.mark_end   = e > s ? (double)(e - base) / NS : 0;
}

/* The user changed the measured range: it becomes the query's range. */
static void take_marks(ViewCtx *vc, const AggTimeline *tl, double old_s, double old_e)
{
    if (s_view.mark_start == old_s && s_view.mark_end == old_e) return;
    ViewState *vs = vc->state;
    uint64_t s, e;
    if (view_marks_to_range(s_view.mark_start, s_view.mark_end, tl->start_ns, tl->end_ns, &s, &e))
        view_set_range(vs, s, e);
    else
        view_set_range(vs, 0, SESSION_TIME_OPEN);
    s_synced_gen = vs->query_gen;
}

static void controls(ViewCtx *vc, uint64_t base)
{
    cui_ctx *ui = vc->ui;
    ViewState *vs = vc->state;
    cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
        if (cui_button(ui, vs->follow ? "Following" : "Frozen", .selected = vs->follow,
                       .tooltip = "Follow the present, or freeze the range at now"))
            view_set_follow(vs, !vs->follow, vc->snap->time_ns);
        if (cui_button(ui, "Clear selection", .disabled = vs->query.start_ns <= base && vs->follow)) {
            view_set_range(vs, 0, SESSION_TIME_OPEN);
            s_view.mark_start = s_view.mark_end = 0;
            s_synced_gen = vs->query_gen;
        }
        double s = vs->query.start_ns > base ? (double)(vs->query.start_ns - base) / NS : 0.0;
        if (vs->query.end_ns == SESSION_TIME_OPEN)
            cui_text(ui, fmt_frame(ui, "%.3f s to now", s), .color = CUI_COLOR_TEXT_MUTED);
        else
            cui_text(ui, fmt_frame(ui, "%.3f s to %.3f s", s, (double)(vs->query.end_ns - base) / NS),
                     .color = CUI_COLOR_TEXT_MUTED);
        cui_text(ui, "Shift+drag selects a range, Esc clears.", .color = CUI_COLOR_TEXT_MUTED);
    }
}

void view_timeline_draw(ViewCtx *vc)
{
    cui_ctx *ui = vc->ui;
    ViewState *vs = vc->state;
    const AggTimeline *tl = vc->timeline;
    if (vc->stale || !tl) {
        cui_column(ui, .pad = 12) cui_text(ui, "Waiting for data.", .color = CUI_COLOR_TEXT_MUTED);
        return;
    }
    if (vc->snap->epoch != s_epoch) { /* a clear: thread indices and times start over */
        s_epoch = vc->snap->epoch;
        memset(&s_view, 0, sizeof s_view);
        memset(s_folded, 0, sizeof s_folded);
        s_zoomed = false;
        s_synced_gen = UINT32_MAX;
    }
    uint64_t base = tl->start_ns;
    sync_marks(vc, base);

    /* The panel's own size, from the previous frame's layout, sets the pixel
     * width the next timeline is built for and the lanes' height. */
    cui_box root_opts = { .id = "timeline_root", .width = CUI_FILL, .height = CUI_FILL, .gap = 4, .pad = 6 };
    cui_column_begin(ui, &root_opts);
    cui_rect pr = cui_get_rect(ui, cui_make_id(ui, "timeline_root"));
    /* The lanes' plot is the panel less its padding, the name column and the
     * plot's own insets (CUI's trace view: 150 or, under 560 wide, 96 name
     * column, 8 inset each side, 1 border). */
    float inner_w = pr.w - 12;
    float gutter = inner_w < 560 ? 96 : 150;
    float plot_w = inner_w - gutter - 1 - 16;
    if (pr.w > 0) vs->timeline_px = plot_w >= 1 ? (uint32_t)plot_w : 1;

    controls(vc, base);

    uint32_t nlanes = seg_count(&tl->lanes);
    uint32_t nspans = seg_count(&tl->spans);

    float chart_h = 0;
    if (tl->cpu.count > 0) {
        chart_h = pr.h > 0 ? pr.h * 0.22f : 64;
        if (chart_h < 40) chart_h = 40;
        if (chart_h > 64) chart_h = 64;
        cui_series ser = { .name = "CPUs in use", .values = tl->cpu.cores, .count = (int)tl->cpu.count,
                           .color = k_colors[COL_RUNNING] };
        /* Indented so its plot starts where the lanes' plot does. The chart's own
         * axis labels take about 16 points and 10 of padding, so this is
         * approximate to a few points. */
        cui_row(ui, .width = CUI_FILL, .pad_left = pr.w > 0 ? gutter + 8 - 26 : 0, .pad_right = 7) {
            cui_line_chart(ui, "cpu", &ser, 1, .width = CUI_FILL, .height = chart_h, .area = true,
                           .no_legend = true, .format = "%.1f");
        }
    }

    /* Tracks: a header lane per process, then its threads. */
    cui_trace_track *tracks = cui_frame_alloc(ui, sizeof *tracks * (2u * nlanes + 1u));
    uint32_t *track_thread = cui_frame_alloc(ui, sizeof *track_thread * (2u * nlanes + 1u));
    cui_trace_span *spans = cui_frame_alloc(ui, sizeof *spans * (nspans + 3u));
    if (!tracks || !track_thread || !spans) { cui_box_end(ui); return; }

    int ntracks = 0, nsp = 0;
    /* Zero-width anchors at both ends of the window on the first lane: CUI clamps
     * the visible range to the spans' extent, so without them a late-starting or
     * early-ending capture would shrink the range and look zoomed. */
    double win_len = (double)(tl->end_ns - tl->start_ns) / NS;
    if (nlanes > 0) { /* track 0 is the first process's header, which has no spans */
        spans[nsp++] = (cui_trace_span){ "", 0, 0, 0, 0, COL_UNKNOWN + 1u };
        spans[nsp++] = (cui_trace_span){ "", win_len, win_len, 0, 0, COL_UNKNOWN + 1u };
    }
    uint32_t cur_process = SESSION_NONE;
    for (uint32_t li = 0; li < nlanes; li++) {
        const AggLane *ln = seg_at(&tl->lanes, li);
        if (ln->process != cur_process) {
            cur_process = ln->process;
            const char *name = NULL;
            uint32_t pid = 0;
            if (ln->process < vc->snap->processes) {
                const SessionProcess *p = session_process(vc->session, ln->process);
                pid = p->pid;
                name = string_at(vc, atomic_load_acquire_u32(&p->name));
            }
            tracks[ntracks] = (cui_trace_track){ name ? fmt_frame(ui, "%s (pid %u)", base_name(name), pid)
                                                      : fmt_frame(ui, "pid %u", pid), false };
            track_thread[ntracks] = SESSION_NONE;
            ntracks++;
        }
        const char *tname = NULL;
        uint64_t tid = 0;
        if (ln->thread < vc->snap->threads) {
            const SessionThread *t = session_thread(vc->session, ln->thread);
            tid = t->tid;
            tname = string_at(vc, atomic_load_acquire_u32(&t->name));
        }
        tracks[ntracks] = (cui_trace_track){ tname ? fmt_frame(ui, "   %s (%llu)", tname, (unsigned long long)tid)
                                                   : fmt_frame(ui, "   thread %llu", (unsigned long long)tid),
                                             folded(ln->thread) };
        track_thread[ntracks] = ln->thread;
        int track = ntracks++;
        for (uint32_t k = 0; k < ln->span_count; k++) {
            const AggLaneSpan *sp = seg_at(&tl->spans, ln->first_span + k);
            if (sp->end_ns <= sp->start_ns) continue;
            const char *label;
            int col;
            switch (sp->state) {
            case SESSION_STATE_UNKNOWN:   label = "no data";   col = COL_UNKNOWN;   break;
            case SESSION_STATE_RUNNING:   label = "running";   col = COL_RUNNING;   break;
            case SESSION_STATE_WAITING:   label = "waiting";   col = COL_WAITING;   break;
            case SESSION_STATE_PREEMPTED: label = "preempted"; col = COL_PREEMPTED; break;
            default:
                col = COL_MIXED;
                label = fmt_frame(ui, "mixed: %.0f%% running, %.0f%% waiting, %.0f%% preempted",
                                  sp->running * 100.0 / 65535, sp->waiting * 100.0 / 65535,
                                  sp->preempted * 100.0 / 65535);
                break;
            }
            spans[nsp++] = (cui_trace_span){ label, (double)(sp->start_ns - base) / NS,
                                             (double)(sp->end_ns - base) / NS, track, 0, (uint32_t)col + 1u };
        }
    }

    /* what is left of the panel, less the 3 rows above taken by the chart and controls */
    float h = pr.h > 0 ? pr.h - 12 - 40 - (tl->cpu.count > 0 ? chart_h + 8 : 0) : 160;
    if (h < 60) h = 60;
    cui_color rotated[COL_COUNT];
    for (int i = 0; i < COL_COUNT; i++) rotated[(i + 1) % COL_COUNT] = k_colors[i];
    /* Until the user zooms or pans, the visible range is the whole window, so
     * the ruler starts at the capture start and not at the first span. */
    if (!s_zoomed || s_view.end <= s_view.start) { s_view.start = 0; s_view.end = win_len; s_zoomed = false; }
    double old_s = s_view.mark_start, old_e = s_view.mark_end;
    cui_trace_result r = cui_trace_view(ui, "lanes", tracks, ntracks, spans, nsp, &s_view, NULL,
                                        .width = CUI_FILL, .height = h, .row_height = 18,
                                        .colors = rotated, .color_count = COL_COUNT);
    if (r.view_changed && s_view.end > s_view.start && !view_range_is_fit(s_view.start, s_view.end, win_len)) s_zoomed = true;
    for (int t = 0; t < ntracks; t++)
        if (track_thread[t] != SESSION_NONE) set_folded(track_thread[t], tracks[t].collapsed);
    take_marks(vc, tl, old_s, old_e);
    cui_box_end(ui);
}
