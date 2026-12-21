#include "ui/source_heat.h"

#include <stdlib.h>
#include <string.h>

void source_heat_reset(SourceHeat *h)
{
    SourceLine *keep = h->lines;
    uint32_t cap = h->cap;
    memset(h, 0, sizeof *h);
    h->lines = keep;
    h->cap = cap;
}

void source_heat_free(SourceHeat *h)
{
    free(h->lines);
    memset(h, 0, sizeof *h);
}

bool source_heat_add(SourceHeat *h, uint32_t line, uint64_t self_ns, uint64_t total_ns,
                     uint32_t self_samples, uint32_t total_samples)
{
    if (line == 0) return false;
    if (h->n == h->cap) {
        uint32_t nc = h->cap ? h->cap * 2 : 256;
        SourceLine *t = realloc(h->lines, (size_t)nc * sizeof *t);
        if (!t) return false;
        h->lines = t;
        h->cap = nc;
    }
    h->lines[h->n++] = (SourceLine){ line, self_samples, total_samples, self_ns, total_ns };
    return true;
}

static int line_cmp(const void *pa, const void *pb)
{
    uint32_t a = ((const SourceLine *)pa)->line, b = ((const SourceLine *)pb)->line;
    return a < b ? -1 : a > b;
}

static uint64_t sat_add(uint64_t a, uint64_t b) { return a > UINT64_MAX - b ? UINT64_MAX : a + b; }
static uint32_t sat_add32(uint32_t a, uint32_t b) { return a > UINT32_MAX - b ? UINT32_MAX : a + b; }

void source_heat_finish(SourceHeat *h)
{
    h->max_self_ns = h->max_total_ns = h->sum_self_ns = 0;
    h->first_line = h->last_line = 0;
    if (h->n == 0) return;
    qsort(h->lines, h->n, sizeof *h->lines, line_cmp);
    uint32_t w = 0;
    for (uint32_t r = 0; r < h->n; r++) {
        if (w && h->lines[w - 1].line == h->lines[r].line) {
            SourceLine *d = &h->lines[w - 1];
            d->self_ns = sat_add(d->self_ns, h->lines[r].self_ns);
            d->total_ns = sat_add(d->total_ns, h->lines[r].total_ns);
            d->self_samples = sat_add32(d->self_samples, h->lines[r].self_samples);
            d->total_samples = sat_add32(d->total_samples, h->lines[r].total_samples);
        } else {
            h->lines[w++] = h->lines[r];
        }
    }
    h->n = w;
    for (uint32_t i = 0; i < w; i++) {
        if (h->lines[i].self_ns > h->max_self_ns) h->max_self_ns = h->lines[i].self_ns;
        if (h->lines[i].total_ns > h->max_total_ns) h->max_total_ns = h->lines[i].total_ns;
        h->sum_self_ns = sat_add(h->sum_self_ns, h->lines[i].self_ns);
    }
    h->first_line = h->lines[0].line;
    h->last_line = h->lines[w - 1].line;
}

const SourceLine *source_heat_find(const SourceHeat *h, uint32_t line)
{
    uint32_t lo = 0, hi = h->n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (h->lines[mid].line < line) lo = mid + 1;
        else hi = mid;
    }
    return lo < h->n && h->lines[lo].line == line ? &h->lines[lo] : NULL;
}

float source_heat_level(uint64_t ns, uint64_t max_ns)
{
    if (ns == 0 || max_ns == 0) return 0.0f;
    if (ns >= max_ns) return 1.0f;
    double x = (double)ns / (double)max_ns, v = 0.5 + x / 2;   /* Newton, no libm needed */
    for (int i = 0; i < 8; i++) v = 0.5 * (v + x / v);
    if (v < 0.05) v = 0.05;   /* a counted line is never invisible */
    return (float)v;
}

void source_heat_collect(SourceHeat *h, Symbols *sym, const AggSource *src, const char *file)
{
    source_heat_reset(h);
    if (!sym || !src || !file) return;
    size_t flen = strlen(file);
    uint32_t n = seg_count(&src->hits);
    if (n > SOURCE_HEAT_MAX_HITS) n = SOURCE_HEAT_MAX_HITS;
    for (uint32_t i = 0; i < n; i++) {
        const AggAddrHit *hit = (const AggAddrHit *)seg_at(&src->hits, i);
        SymLookup lk;
        /* offsets are pc-like: a return address is already stored minus 1 (AggAddrHit) */
        SymStatus st = sym->ops->lookup(sym, src->func.module, hit->offset, 0, &lk);
        if (st == SYM_PENDING) { h->pending++; continue; }
        if (st != SYM_RESOLVED) { h->other_file++; continue; }
        uint32_t line = 0;
        for (uint32_t j = 0; j < lk.count; j++) {
            const SymFrame *f = &lk.frames[j];
            if ((f->flags & SYM_FRAME_HAS_LINE) && f->file && f->line && f->file_len == flen
                && memcmp(f->file, file, flen) == 0) {
                line = f->line;
                break;
            }
        }
        if (!line || !source_heat_add(h, line, hit->self_ns, hit->total_ns, hit->self_samples, hit->total_samples))
            h->other_file++;
    }
    source_heat_finish(h);
}

float source_scroll_clamp(float scroll, float content_h, float view_h)
{
    float max = content_h > view_h ? content_h - view_h : 0.0f;
    if (!(scroll >= 0.0f)) return 0.0f;   /* also NaN */
    return scroll > max ? max : scroll;
}

uint32_t source_cols_fit(float width, float char_w, uint32_t max_cols)
{
    if (!(width > 0.0f) || !(char_w > 0.5f)) return 0;
    float n = width / char_w;
    if (!(n >= 1.0f)) return 0;
    return n >= (float)max_cols ? max_cols : (uint32_t)n;
}
