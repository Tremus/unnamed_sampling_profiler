/* Caller/callee view: the selected function in the
 * middle, the functions that call it above and the functions it calls below,
 * from the aggregate's caller-to-callee edges (all contexts merged). Clicking
 * a neighbour selects it, so the view walks the call graph. It keeps only the
 * split position, the grid cursors and one scratch array of edges. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui/func_label.h"
#include "ui/view.h"

typedef struct Edge {
    uint32_t func;       /* the neighbour */
    uint32_t samples;
    uint64_t ns;
} Edge;

typedef struct CalleeState {
    float ratio;
    int   cursor_up, cursor_down;
    uint32_t cursor_gen;   /* the selection generation the cursors belong to */
    Edge *up, *down;
    uint32_t up_cap, down_cap;
} CalleeState;

static CalleeState g_cc = { .ratio = 0.5f, .cursor_up = -1, .cursor_down = -1 };

static const AggFunction *cc_tfunc(const AggProfile *p, uint32_t i) { return (const AggFunction *)seg_at(&p->functions, i); }
static const AggEdge *tedge(const AggProfile *p, uint32_t i) { return (const AggEdge *)seg_at(&p->edges, i); }

static int edge_cmp(const void *pa, const void *pb)
{
    const Edge *a = pa, *b = pb;
    if (a->ns != b->ns) return a->ns > b->ns ? -1 : 1;
    return a->func < b->func ? -1 : a->func > b->func;
}

static uint32_t collect(const AggProfile *p, uint32_t f, bool callers, Edge **arr, uint32_t *cap)
{
    uint32_t n = 0;
    uint32_t e = callers ? cc_tfunc(p, f)->first_caller : cc_tfunc(p, f)->first_callee;
    for (; e != SESSION_NONE; e = callers ? tedge(p, e)->next_same_callee : tedge(p, e)->next_same_caller) {
        if (n == *cap) {
            uint32_t nc = *cap ? *cap * 2 : 64;
            Edge *t = realloc(*arr, (size_t)nc * sizeof *t);
            if (!t) break;
            *arr = t;
            *cap = nc;
        }
        const AggEdge *ed = tedge(p, e);
        (*arr)[n++] = (Edge){ callers ? ed->caller : ed->callee, ed->samples, ed->ns };
    }
    qsort(*arr, n, sizeof **arr, edge_cmp);
    return n;
}

static bool selectable(const AggFuncKey *k) { return !(k->flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED)); }

static void cc_cell_time(cui_ctx *ui, uint64_t ns, uint64_t whole)
{
    char t[32], b[64];
    view_format_ns(ns, t, sizeof t);
    if (whole) snprintf(b, sizeof b, "%s  %.1f%%", t, 100.0 * (double)ns / (double)whole);
    else snprintf(b, sizeof b, "%s", t);
    cui_data_grid_cell_text(ui, b);
}

/* One grid of neighbours; the share is of the selected function's total. */
static void neighbours(ViewCtx *vc, const char *id, const AggProfile *p, const Edge *e, uint32_t n,
                       uint64_t whole, int *cursor)
{
    cui_ctx *ui = vc->ui;
    static const cui_grid_column cols[] = {
        { "Function", 360, CUI_TEXT_LEFT,  false, false, 0, false },
        { "Time",     150, CUI_TEXT_RIGHT, false, false, 0, false },
        { "Samples",   90, CUI_TEXT_RIGHT, false, false, 1, false },
        { "Module",   160, CUI_TEXT_LEFT,  false, false, 2, false },
    };
    int first, last;
    if (!cui_data_grid_begin(ui, id, cols, 4, (int)n, &first, &last, .cursor = cursor, .row_height = 26, .striped = true))
        return;
    for (int r = first; r < last; r++) {
        const AggFunction *f = cc_tfunc(p, e[r].func);
        char name[200], mod[96], cnt[24];
        view_func_name(vc, &f->key, name, sizeof name);
        view_func_module(vc, &f->key, mod, sizeof mod);
        if (cui_data_grid_row(ui, r) && selectable(&f->key)) view_select(vc->state, &f->key);
        cui_data_grid_cell_text(ui, name);
        cc_cell_time(ui, e[r].ns, whole);
        snprintf(cnt, sizeof cnt, "%u", (unsigned)e[r].samples);
        cui_data_grid_cell_text(ui, cnt);
        cui_data_grid_cell_text(ui, mod);
    }
    cui_data_grid_end(ui);
}

void view_caller_callee_draw(ViewCtx *vc)
{
    cui_ctx *ui = vc->ui;
    CalleeState *s = &g_cc;
    const AggProfile *p = vc->stale ? NULL : vc->profile;
    ViewState *vs = vc->state;

    if (!p) {
        view_placeholder(vc, "Caller/callee", "Waiting for samples.");
        return;
    }
    uint32_t fn_n = seg_count(&p->functions);

    /* A screenshot has no pointer: with nothing selected it picks the function
     * with the most self time, as a click in the Functions view would. */
    if (vc->screenshot && !vs->has_selected) {
        uint32_t best = SESSION_NONE;
        for (uint32_t i = 0; i < fn_n; i++) {
            const AggFunction *f = cc_tfunc(p, i);
            if (!selectable(&f->key)) continue;
            if (best == SESSION_NONE || f->self_ns > cc_tfunc(p, best)->self_ns) best = i;
        }
        if (best != SESSION_NONE) view_select(vs, &cc_tfunc(p, best)->key);
    }
    if (!vs->has_selected) {
        view_placeholder(vc, "Caller/callee", "Select a function in the call tree or the function list.");
        return;
    }

    uint32_t sel = SESSION_NONE;   /* the selected function in this result, if the query still holds it */
    for (uint32_t i = 0; i < fn_n; i++)
        if (memcmp(&cc_tfunc(p, i)->key, &vs->selected, sizeof vs->selected) == 0) { sel = i; break; }

    char name[200], mod[96];
    if (sel == SESSION_NONE) {
        view_placeholder(vc, "Caller/callee", "The selected function has no samples in this range.");
        return;
    }
    const AggFunction *f = cc_tfunc(p, sel);
    view_func_name(vc, &f->key, name, sizeof name);
    view_func_module(vc, &f->key, mod, sizeof mod);
    if (s->cursor_gen != vs->selection_gen) {
        s->cursor_gen = vs->selection_gen;
        s->cursor_up = s->cursor_down = -1;
    }
    uint32_t nup = collect(p, sel, true, &s->up, &s->up_cap);
    uint32_t ndown = collect(p, sel, false, &s->down, &s->down_cap);

    cui_split(ui, "cc_split", &s->ratio, .vertical = true, .min_first = 0.15f, .min_second = 0.25f) {
        cui_column(ui, .gap = 2) {
            cui_row(ui, .gap = 8, .pad = 6) {
                cui_label(ui, "Callers");
                char c[48];
                snprintf(c, sizeof c, "%u", (unsigned)nup);
                cui_muted(ui, c);
            }
            if (nup) neighbours(vc, "cc_callers", p, s->up, nup, f->total_ns, &s->cursor_up);
            else cui_muted(ui, "No callers: a root of the stack.");
        }
        cui_split_next(ui);
        cui_column(ui, .gap = 2) {
            cui_row(ui, .gap = 10, .pad = 6, .align = CUI_ALIGN_CENTER) {
                char t[32], se[32], line[160];
                view_format_ns(f->total_ns, t, sizeof t);
                view_format_ns(f->self_ns, se, sizeof se);
                cui_label(ui, name);
                snprintf(line, sizeof line, "total %s, self %s, %u samples%s%s", t, se,
                         (unsigned)f->total_samples, mod[0] ? ", " : "", mod);
                cui_muted(ui, line);
            }
            cui_row(ui, .gap = 8, .pad = 6) {
                cui_label(ui, "Callees");
                char c[48];
                snprintf(c, sizeof c, "%u", (unsigned)ndown);
                cui_muted(ui, c);
            }
            if (ndown) neighbours(vc, "cc_callees", p, s->down, ndown, f->total_ns, &s->cursor_down);
            else cui_muted(ui, "No callees: all of its time is its own.");
        }
    }
}
