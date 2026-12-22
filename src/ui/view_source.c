/* Source view: the selected function's source file with the
 * samples of each line in a heat gutter, or the reason there is nothing to
 * show (nothing selected, no debug information, file missing).
 *
 * CUI gap: cui_code_editor has a line number gutter but no way to put a count
 * or a colour in it, so the text is drawn on a canvas: only the rows in view
 * are drawn (cost does not follow file size), scrolled by the wheel (y, and x
 * for long lines) and by clicking the scroll strip. No syntax colours.
 *
 * Costs per frame are bounded: one symbol lookup for the selected function;
 * the file comes from source_cache (a worker thread reads it, size and line
 * capped, never on the UI thread); the per-address hits are mapped to lines
 * again only when the selection, the symbol generation or the result changes,
 * or at most every 20 frames while the result grows (source_heat_collect, at
 * most SOURCE_HEAT_MAX_HITS lookups). The path in debug information is
 * untrusted: see source_file.h. A screenshot reads no user file: with
 * PROFILER_SOURCE_FIXTURE set it draws a built-in C file with hand-written
 * counts, otherwise only the symbol-derived messages. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "symbols/symbols.h"
#include "ui/func_label.h"
#include "ui/source_cache.h"
#include "ui/source_heat.h"
#include "ui/view.h"

#ifdef _WIN32
#define SRC_NEED_SYMBOLS "Per-line counts need debug symbols (a PDB) that match the binary."
#else
#define SRC_NEED_SYMBOLS "Per-line counts need a dSYM whose UUID matches the binary."
#endif

enum { ROW_H = 18, HEAD_H = 22, STRIP_W = 12, MAX_COLS = 400 };

typedef enum {
    R_NO_SELECTION, R_NOT_FUNCTION, R_PENDING, R_NO_DEBUG, R_PATH_LONG, R_FILE
} Reason;

typedef struct SourceState {
    uint32_t   epoch;
    bool       have_epoch;
    char       file[SRC_MAX_PATH];   /* the file shown (or being fetched) */
    uint32_t   func_line;
    float      scroll;               /* pixels from the top of the text */
    uint32_t   hcol;                 /* first column shown */
    float      view_h;               /* the canvas body's height in the last frame, 0 unknown */
    uint32_t   hover;                /* the line under the pointer in the last frame, 0 none */
    bool       goto_func;            /* scroll to the function at the next paint */
    SourceHeat heat;
    char       heat_file[SRC_MAX_PATH];
    const AggSource *heat_src;
    uint64_t   heat_serial, heat_symgen, heat_folded;
    uint64_t   heat_frame;
    bool       heat_valid;
    /* the screenshot fixture */
    SourceFile fixture;
    bool       fixture_ready;
} SourceState;

static SourceState g_src;

/* ---------------------------------------------------------------- fixture */

static const char k_fixture[] =
    "/* burn.c: the synthetic target's hot loops. */\n"          /* 1 */
    "#include <math.h>\n"                                       /* 2 */
    "#include <stdint.h>\n"                                     /* 3 */
    "\n"                                                        /* 4 */
    "static volatile double sink;\n"                            /* 5 */
    "\n"                                                        /* 6 */
    "/* Spins on sin(): about three quarters of the time. */\n" /* 7 */
    "void burn_sin(uint64_t iterations)\n"                      /* 8 */
    "{\n"                                                       /* 9 */
    "    double x = 0.25;\n"                                    /* 10 */
    "    for (uint64_t i = 0; i < iterations; i++) {\n"         /* 11 */
    "        x = sin(x + (double)i);\n"                         /* 12 */
    "        if (x > 2.0)\n"                                    /* 13 */
    "            x -= 2.0;\n"                                   /* 14 */
    "    }\n"                                                   /* 15 */
    "    sink = x;\n"                                           /* 16 */
    "}\n"                                                       /* 17 */
    "\n"                                                        /* 18 */
    "/* Spins on sqrt(): the other quarter. */\n"               /* 19 */
    "void burn_sqrt(uint64_t iterations)\n"                     /* 20 */
    "{\n"                                                       /* 21 */
    "    double x = 2.0;\n"                                     /* 22 */
    "    for (uint64_t i = 0; i < iterations; i++) {\n"         /* 23 */
    "        x = sqrt(x * 1.0001 + (double)i);\n"               /* 24 */
    "        sink += x;\n"                                      /* 25 */
    "    }\n"                                                   /* 26 */
    "}\n"                                                       /* 27 */
    "\n"                                                        /* 28 */
    "int main(void)\n"                                          /* 29 */
    "{\n"                                                       /* 30 */
    "    for (;;) {\n"                                          /* 31 */
    "        burn_sin(1u << 20);\n"                             /* 32 */
    "        burn_sqrt(1u << 18);\n"                            /* 33 */
    "    }\n"                                                   /* 34 */
    "}\n";                                                      /* 35 */

/* line, self ms, total ms, samples: hand-written, for burn_sqrt (lines 20 to 27) */
static const struct { uint32_t line, self_ms, total_ms, samples; } k_fixture_hits[] = {
    { 20, 0, 36, 36 }, { 22, 1, 1, 1 }, { 23, 3, 36, 3 }, { 24, 29, 29, 29 }, { 25, 3, 3, 3 },
};

static void fixture_init(SourceState *s)
{
    if (s->fixture_ready) return;
    s->fixture_ready = true;
    source_file_from_memory(k_fixture, sizeof k_fixture - 1, &s->fixture);
    source_heat_reset(&s->heat);
    for (size_t i = 0; i < sizeof k_fixture_hits / sizeof k_fixture_hits[0]; i++)
        source_heat_add(&s->heat, k_fixture_hits[i].line, (uint64_t)k_fixture_hits[i].self_ms * 1000000u,
                        (uint64_t)k_fixture_hits[i].total_ms * 1000000u, k_fixture_hits[i].samples,
                        k_fixture_hits[i].samples);
    source_heat_finish(&s->heat);
}

/* ---------------------------------------------------------------- painter */

typedef struct {
    const SourceFile *file;
    const SourceHeat *heat;
    float    scroll;          /* pixels */
    uint32_t hcol;
    uint32_t func_line;
    uint32_t hover_line;
    uint32_t digits;
    bool     has_counts;
    float    size, char_w;
    cui_id   wheel;
} PaintData;

static uint32_t digits_of(uint32_t n)
{
    uint32_t d = 1;
    while (n >= 10) { n /= 10; d++; }
    return d;
}

/* One line's text for drawing: tabs to 4 columns, from column hcol, at most
 * maxcols columns and the buffer. UTF-8 sequences count one column. */
static size_t line_text(const char *t, uint32_t len, uint32_t hcol, uint32_t maxcols, char *out, size_t cap)
{
    size_t o = 0;
    uint32_t col = 0;
    for (uint32_t i = 0; i < len && col < hcol + maxcols && i < SRC_MAX_LINE; ) {
        unsigned char c = (unsigned char)t[i];
        if (c == '\t') {
            uint32_t n = 4 - (col % 4);
            for (uint32_t k = 0; k < n; k++, col++)
                if (col >= hcol && col < hcol + maxcols && o + 1 < cap) out[o++] = ' ';
            i++;
            continue;
        }
        uint32_t l = c < 0x80 ? 1u : c >= 0xF0 ? 4u : c >= 0xE0 ? 3u : 2u;
        if (i + l > len) l = len - i;
        if (col >= hcol && o + l < cap) { memcpy(out + o, t + i, l); o += l; }
        col++;
        i += l;
    }
    out[o] = 0;
    return o;
}

static void paint(cui_ctx *ui, cui_rect r, void *user)
{
    const PaintData *d = user;
    const SourceFile *f = d->file;
    cui_wheel_region(ui, d->wheel, r);
    cui_color bg = cui_color_of(ui, CUI_COLOR_SURFACE);
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    cui_color dim = cui_color_of(ui, CUI_COLOR_TEXT_MUTED);
    cui_color hot_a = cui_color_of(ui, CUI_COLOR_WARNING), hot_b = cui_color_of(ui, CUI_COLOR_DANGER);
    cui_color accent = cui_color_of(ui, CUI_COLOR_ACCENT);
    cui_color border = cui_color_of(ui, CUI_COLOR_BORDER);
    cui_draw_rect(ui, r, CUI_CORNERS(0), bg);

    float cw = d->char_w, pad = 6.0f;
    float self_w = cw * 8 + pad * 2, total_w = cw * 8 + pad * 2, num_w = cw * (float)(d->digits + 1) + pad * 2;
    float x_self = r.x, x_total = x_self + self_w, x_num = x_total + total_w, x_code = x_num + num_w + 4;
    float body_y = r.y + HEAD_H, body_h = r.h - HEAD_H;
    if (body_h <= 0) return;

    /* column heads */
    cui_draw_rect(ui, (cui_rect){ r.x, r.y, r.w, HEAD_H }, CUI_CORNERS(0), cui_color_of(ui, CUI_COLOR_SURFACE_MUTED));
    float ty = r.y + (HEAD_H - d->size) / 2 - 1;
    cui_draw_text(ui, CUI_FONT_MEDIUM, 11.5f, (cui_vec2){ x_self + pad, ty }, dim, "Self", -1);
    cui_draw_text(ui, CUI_FONT_MEDIUM, 11.5f, (cui_vec2){ x_total + pad, ty }, dim, "Total", -1);
    cui_draw_text(ui, CUI_FONT_MEDIUM, 11.5f, (cui_vec2){ x_num + pad, ty }, dim, "Line", -1);
    cui_draw_text(ui, CUI_FONT_MEDIUM, 11.5f, (cui_vec2){ x_code, ty }, dim, "Source", -1);

    cui_push_clip(ui, (cui_rect){ r.x, body_y, r.w, body_h });
    float sc = source_scroll_clamp(d->scroll, (float)f->lines * ROW_H, body_h);   /* the caller clamped too; never trust it */
    uint32_t first = (uint32_t)(sc / ROW_H);                      /* 0 based, sc >= 0 */
    float off = sc - (float)first * ROW_H;
    uint32_t rows = (uint32_t)(body_h / ROW_H) + 2;
    uint32_t maxcols = source_cols_fit(r.w - (x_code - r.x) - STRIP_W, cw, MAX_COLS);
    for (uint32_t k = 0; k < rows; k++) {
        uint32_t ln = first + k + 1;
        if (ln > f->lines) break;
        float y = body_y + (float)k * ROW_H - off;
        const SourceLine *sl = d->has_counts ? source_heat_find(d->heat, ln) : NULL;
        if (ln == d->hover_line) cui_draw_rect(ui, (cui_rect){ x_code - 4, y, r.w - (x_code - r.x) + 4, ROW_H }, CUI_CORNERS(0), cui_color_of(ui, CUI_COLOR_HOVER));
        if (sl) {
            float ls = source_heat_level(sl->self_ns, d->heat->max_self_ns);
            float lt = source_heat_level(sl->total_ns, d->heat->max_total_ns);
            if (ls > 0) cui_draw_rect(ui, (cui_rect){ x_self, y, self_w, ROW_H }, CUI_CORNERS(0), cui_alpha(cui_mix(hot_a, hot_b, ls), 0.20f + 0.70f * ls));
            if (lt > 0) cui_draw_rect(ui, (cui_rect){ x_total, y, total_w, ROW_H }, CUI_CORNERS(0), cui_alpha(accent, 0.10f + 0.45f * lt));
            char b[32];
            if (sl->self_ns) {
                view_format_ns(sl->self_ns, b, sizeof b);
                cui_draw_text(ui, CUI_FONT_MONO, d->size, (cui_vec2){ x_self + self_w - pad - cw * (float)strlen(b), y + 2 }, fg, b, -1);
            }
            if (sl->total_ns) {
                view_format_ns(sl->total_ns, b, sizeof b);
                cui_draw_text(ui, CUI_FONT_MONO, d->size, (cui_vec2){ x_total + total_w - pad - cw * (float)strlen(b), y + 2 }, fg, b, -1);
            }
        }
        char nb[16];
        snprintf(nb, sizeof nb, "%u", (unsigned)ln);
        cui_draw_text(ui, CUI_FONT_MONO, d->size, (cui_vec2){ x_num + num_w - pad - cw * (float)strlen(nb), y + 2 },
                      ln == d->func_line ? accent : dim, nb, -1);
        const char *lt; uint32_t ll;
        if (source_file_line(f, ln, &lt, &ll)) {
            char text[MAX_COLS * 4 + 8];
            size_t n = line_text(lt, ll, d->hcol, maxcols, text, sizeof text);
            if (n) cui_draw_text(ui, CUI_FONT_MONO, d->size, (cui_vec2){ x_code, y + 2 }, fg, text, (int)n);
        }
    }
    cui_pop_clip(ui);
    cui_draw_rect(ui, (cui_rect){ x_num + num_w, body_y, 1, body_h }, CUI_CORNERS(0), border);

    /* scroll strip */
    float content = (float)f->lines * ROW_H;
    if (content > body_h) {
        float th = body_h * body_h / content;
        if (th < 20) th = 20;
        float ty0 = body_y + (body_h - th) * (sc / (content - body_h));
        cui_draw_rect(ui, (cui_rect){ r.x + r.w - STRIP_W + 3, ty0, 6, th }, CUI_CORNERS(3), cui_alpha(dim, 0.55f));
    }
}

/* ------------------------------------------------------------------ view */

static void reset(SourceState *s)
{
    source_heat_reset(&s->heat);
    s->file[0] = 0;
    s->heat_file[0] = 0;
    s->heat_valid = false;
    s->heat_src = NULL;
    s->func_line = 0;
    s->scroll = 0;
    s->hcol = 0;
    s->hover = 0;
    s->view_h = 0;
    s->goto_func = false;
    s->fixture_ready = false;   /* the fixture's counts are refilled after a Clear */
}

static void header(ViewCtx *vc, const char *name, const char *mod, const char *sub)
{
    cui_ctx *ui = vc->ui;
    cui_row(ui, .gap = 8, .pad_x = 10, .pad_y = 6) {
        cui_label(ui, name);
        if (mod[0]) cui_text(ui, mod, .color = CUI_COLOR_TEXT_MUTED);
    }
    if (sub && sub[0]) cui_row(ui, .pad_x = 10) { cui_text(ui, sub, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY); }
}

static void message(ViewCtx *vc, const char *title, const char *l1, const char *l2)
{
    cui_ctx *ui = vc->ui;
    cui_column(ui, .pad = 12, .gap = 4) {
        cui_label(ui, title);
        if (l1 && l1[0]) cui_text(ui, l1, .color = CUI_COLOR_TEXT_MUTED);
        if (l2 && l2[0]) cui_text(ui, l2, .color = CUI_COLOR_TEXT_MUTED);
    }
}

/* When the file cannot be shown: the function's totals from its AggSource
 * so the counts are visible without lines. Nothing when there is no
 * result for this very function. */
static void counts_line(ViewCtx *vc, const AggFuncKey *key)
{
    const AggSource *src = vc->source;
    if (!src || memcmp(&src->func, key, sizeof *key) != 0) return;
    char self[32], total[32], line[200];
    view_format_ns(src->self_ns, self, sizeof self);
    view_format_ns(src->total_ns, total, sizeof total);
    snprintf(line, sizeof line, "Without lines: %u samples in this function (%s), %u of them in its own code (%s), at %u address%s.",
             (unsigned)src->total_samples, total, (unsigned)src->self_samples, self, (unsigned)seg_count(&src->hits),
             seg_count(&src->hits) == 1 ? "" : "es");
    cui_row(vc->ui, .pad_x = 12) { cui_text(vc->ui, line, .color = CUI_COLOR_TEXT_SECONDARY); }
}

/* Draws the file with its counts. */
static void body(ViewCtx *vc, SourceState *s, const SourceFile *f, bool has_counts, const char *what)
{
    cui_ctx *ui = vc->ui;
    cui_id wheel = cui_make_id(ui, "source wheel");
    float size = 12.5f;
    float cw = cui_measure_text(ui, CUI_FONT_MONO, size, "0", 1).width;
    if (!(cw > 1.0f)) cw = 7.5f;

    uint32_t digits = digits_of(f->lines ? f->lines : 1);
    cui_vec2 wh;
    if (cui_wheel_take(ui, wheel, &wh)) {
        float dy = wh.y, dx = wh.x;
        if (!(dy == dy) || !(dx == dx)) { dy = 0; dx = 0; }
        if (dy > 50) dy = 50;
        if (dy < -50) dy = -50;
        if (dx > 50) dx = 50;
        if (dx < -50) dx = -50;
        s->scroll -= dy * ROW_H * 3;
        float h = (float)s->hcol - dx * 4;
        if (h < 0) h = 0;
        if (h > 2000) h = 2000;
        s->hcol = (uint32_t)h;
    }
    {   /* last frame's canvas gives the view height; clamp before anything is copied for painting */
        float vh = s->view_h > 0 ? s->view_h : 400.0f;
        s->scroll = source_scroll_clamp(s->scroll, (float)f->lines * ROW_H, vh);
    }
    PaintData d = { f, &s->heat, s->scroll, s->hcol, s->func_line, s->hover, digits, has_counts, size, cw, wheel };
    cui_canvas_result c = cui_canvas(ui, "source-text", CUI_FILL, CUI_FILL, paint, &d, sizeof d);

    /* what the canvas was last frame, clamped before any conversion */
    float view_h = c.rect.h > HEAD_H ? c.rect.h - HEAD_H : 400.0f;
    float content = (float)f->lines * ROW_H;
    float max_scroll = content > view_h ? content - view_h : 0.0f;
    if (s->goto_func && c.rect.h > 0) {
        float want = ((float)(s->func_line > 3 ? s->func_line - 3 : 0)) * ROW_H;
        s->scroll = want;
        s->goto_func = false;
    }
    if (c.pressed && c.rect.w > STRIP_W && c.mouse.x >= c.rect.w - STRIP_W && c.rect.h > HEAD_H && max_scroll > 0) {
        float t = (c.mouse.y - HEAD_H) / view_h;
        if (!(t == t)) t = 0;
        if (t < 0) t = 0;
        if (t > 1) t = 1;
        s->scroll = t * max_scroll;
    }
    s->view_h = c.rect.h > HEAD_H ? c.rect.h - HEAD_H : 0.0f;
    s->scroll = source_scroll_clamp(s->scroll, content, view_h);
    (void)max_scroll;

    /* the hovered line, for the detail row below the next frame's header */
    uint32_t hover = 0;
    if (c.hovered && c.mouse.x < c.rect.w - STRIP_W && c.mouse.y >= HEAD_H) {
        float row = (c.mouse.y - HEAD_H + s->scroll) / ROW_H;
        if (row >= 0 && row < (float)f->lines) hover = (uint32_t)row + 1;
    }
    s->hover = hover;
    (void)what;
}

/* The detail line: the hovered line's counts, else what the file holds. */
static void detail(ViewCtx *vc, SourceState *s, bool has_counts, const SourceFile *f)
{
    char b[240], t1[32], t2[32];
    if (!has_counts) return;
    const SourceLine *sl = s->hover ? source_heat_find(&s->heat, s->hover) : NULL;
    if (sl) {
        view_format_ns(sl->self_ns, t1, sizeof t1);
        view_format_ns(sl->total_ns, t2, sizeof t2);
        snprintf(b, sizeof b, "Line %u: self %s (%u samples), total %s (%u samples)", (unsigned)sl->line, t1,
                 (unsigned)sl->self_samples, t2, (unsigned)sl->total_samples);
    } else {
        view_format_ns(s->heat.sum_self_ns, t1, sizeof t1);
        snprintf(b, sizeof b, "%u lines with samples, %s of self time in this file%s%s", (unsigned)s->heat.n, t1,
                 s->heat.pending ? " (some modules still being read)" : "",
                 f->truncated ? "; file cut at the size limit" : "");
    }
    cui_row(vc->ui, .pad_x = 10, .pad_y = 2) { cui_text(vc->ui, b, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY); }
}

void view_source_draw(ViewCtx *vc)
{
    SourceState *s = &g_src;
    cui_ctx *ui = vc->ui;
    ViewState *vs = vc->state;

    uint32_t epoch = vc->session ? session_epoch(vc->session) : 0;
    if (vc->stale || !s->have_epoch || s->epoch != epoch) {
        reset(s);
        s->epoch = epoch;
        s->have_epoch = !vc->stale;
    }
    if (vc->stale) { view_placeholder(vc, "Source", "Waiting for samples."); return; }

    if (vc->screenshot) {
        if (getenv("PROFILER_SOURCE_FIXTURE")) {
            fixture_init(s);
            s->func_line = 20;
            if (!s->file[0]) { snprintf(s->file, sizeof s->file, "/fixture/burn.c"); s->goto_func = true; }
            header(vc, "burn_sqrt", "target", "/fixture/burn.c  (fixture: hand-written counts)");
            detail(vc, s, true, &s->fixture);
            body(vc, s, &s->fixture, true, "fixture");
            return;
        }
        /* otherwise the first function with samples, as Caller/callee does, and no file is read below */
        if (!vs->has_selected && vc->profile) {
            const AggProfile *p = vc->profile;
            uint32_t best = SESSION_NONE;
            for (uint32_t i = 0; i < seg_count(&p->functions); i++) {
                const AggFunction *fn = (const AggFunction *)seg_at(&p->functions, i);
                if (fn->key.flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED)) continue;
                if (best == SESSION_NONE || fn->self_ns > ((const AggFunction *)seg_at(&p->functions, best))->self_ns) best = i;
            }
            if (best != SESSION_NONE) view_select(vs, &((const AggFunction *)seg_at(&p->functions, best))->key);
        }
    }

    if (!vs->has_selected) {
        view_placeholder(vc, "Source", "Select a function in the call tree, the function list or the flame graph.");
        return;
    }
    const AggFuncKey *key = &vs->selected;
    char name[200], mod[96];
    view_func_name(vc, key, name, sizeof name);
    view_func_module(vc, key, mod, sizeof mod);

    /* where the function's code is: one lookup of its first address */
    Reason why = R_NO_DEBUG;
    char file[SRC_MAX_PATH];
    file[0] = 0;
    uint32_t func_line = 0;
    SymModuleInfo mi;
    bool have_mi = false;
    if (key->flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED | AGG_FUNC_NO_MODULE)) {
        why = R_NOT_FUNCTION;
    } else {
        have_mi = key->module && vc->symbols->ops->module_info(vc->symbols, key->module, &mi);
        if ((key->flags & AGG_FUNC_INLINED) && key->inl_file && key->inl_file[0]) {
            snprintf(file, sizeof file, "%s", key->inl_file);
            func_line = key->inl_line;
            why = R_FILE;
        } else {
            SymLookup lk;
            SymStatus st = vc->symbols->ops->lookup(vc->symbols, key->module, key->start, 0, &lk);
            if (st == SYM_PENDING) why = R_PENDING;
            else if (st == SYM_RESOLVED && lk.count > 0) {
                const SymFrame *fr = &lk.frames[lk.count - 1];
                if ((fr->flags & SYM_FRAME_HAS_LINE) && fr->file && fr->file_len >= sizeof file) why = R_PATH_LONG;
                else if ((fr->flags & SYM_FRAME_HAS_LINE) && fr->file && fr->file_len) {
                    memcpy(file, fr->file, fr->file_len);
                    file[fr->file_len] = 0;
                    func_line = fr->line;
                    why = R_FILE;
                }
            }
        }
    }

    if (why == R_NOT_FUNCTION) {
        message(vc, name, "This entry is a process or a truncated stack, not a function with source.", NULL);
        return;
    }
    if (why == R_PATH_LONG) {
        message(vc, name, "The debug information names a source path of 1024 bytes or more; it is not opened.", mod);
        return;
    }
    if (why == R_PENDING) {
        message(vc, name, "Reading symbols for this module...", mod);
        cui_request_redraw(ui);
        return;
    }
    if (why == R_NO_DEBUG) {
        char l1[256], l2[320];
        snprintf(l1, sizeof l1, "No debug information for %s: its line table is missing, so there is no source to show.",
                 mod[0] ? mod : "this module");
        snprintf(l2, sizeof l2, "%s%s", have_mi && mi.error && mi.error[0] ? "Reason: " : SRC_NEED_SYMBOLS,
                 have_mi && mi.error && mi.error[0] ? mi.error : "");
        message(vc, name, l1, l2);
        counts_line(vc, key);
        return;
    }

    /* a different file or function line: forget the old heat and go to the function */
    if (strcmp(file, s->file) != 0 || func_line != s->func_line) {
        bool new_file = strcmp(file, s->file) != 0;
        snprintf(s->file, sizeof s->file, "%s", file);
        s->func_line = func_line;
        s->goto_func = true;
        if (new_file) { s->hcol = 0; s->heat_valid = false; source_heat_reset(&s->heat); }
    }

    if (vc->screenshot) {   /* no user file is read in a screenshot */
        message(vc, name, "Source files are not read in screenshot mode.", s->file);
        counts_line(vc, key);
        return;
    }
    const SourceFile *f = NULL;
    SourceStatus fst = SRC_OK;
    SourceCacheState cs = source_cache_get(s->file, &f, &fst);
    if (cs == SRC_CACHE_LOADING) {
        message(vc, name, "Loading the source file...", s->file);
        cui_request_redraw(ui);
        return;
    }
    if (cs == SRC_CACHE_FAILED) {
        char l1[SRC_MAX_PATH + 40];
        snprintf(l1, sizeof l1, "Source file not shown: %s", s->file);
        message(vc, name, l1, source_status_text(fst));
        return;
    }

    /* counts: only from the Source aggregate of this very function */
    bool has_counts = false;
    const AggSource *src = vc->source;
    if (src && memcmp(&src->func, key, sizeof *key) == 0) {
        uint64_t symgen = vc->symbols->ops->generation(vc->symbols);
        uint64_t folded = (uint64_t)src->h.folded.cpu_samples + src->h.folded.wait_samples;
        bool changed = !s->heat_valid || s->heat_src != src || s->heat_serial != src->h.serial
            || s->heat_symgen != symgen || strcmp(s->heat_file, s->file) != 0;
        if (changed || (folded != s->heat_folded && vc->frame - s->heat_frame >= 20)) {
            source_heat_collect(&s->heat, vc->symbols, src, s->file);
            snprintf(s->heat_file, sizeof s->heat_file, "%s", s->file);
            s->heat_src = src;
            s->heat_serial = src->h.serial;
            s->heat_symgen = symgen;
            s->heat_folded = folded;
            s->heat_frame = vc->frame;
            s->heat_valid = true;
        }
        has_counts = s->heat_valid;
    }

    char sub[SRC_MAX_PATH + 64];
    if (has_counts) snprintf(sub, sizeof sub, "%s:%u", s->file, (unsigned)s->func_line);
    else snprintf(sub, sizeof sub, "%s:%u  (no per-line counts: the Source aggregate is not running)", s->file, (unsigned)s->func_line);
    header(vc, name, mod, sub);
    detail(vc, s, has_counts, f);
    body(vc, s, f, has_counts, "file");
}
