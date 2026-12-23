#include "ui/flame_layout.h"

#include <stdlib.h>

double flame_ns_to_s(uint64_t ns)
{
    return (double)ns / 1e9;
}

void flame_visible_range(double a, double b, uint64_t whole, uint64_t *vs, uint64_t *ve)
{
    *vs = 0;
    *ve = whole;
    if (!(b > a)) return;   /* also false for NaN: everything */
    double w = (double)whole;
    double lo = a * 1e9, hi = b * 1e9, pad = (hi - lo) / 8;
    lo -= pad;
    hi += pad;
    if (!(lo > 0)) lo = 0;
    if (!(hi < w)) hi = w;
    if (!(hi > lo)) return;   /* wholly outside: show everything rather than nothing */
    *vs = (uint64_t)lo;
    *ve = (uint64_t)hi;
}

typedef struct FlSib { uint64_t total; uint32_t node; } FlSib;

static int sib_cmp(const void *a, const void *b)
{
    const FlSib *x = a, *y = b;
    if (x->total != y->total) return x->total > y->total ? -1 : 1;
    return x->node < y->node ? -1 : x->node > y->node;
}

uint32_t flame_graph_layout(const FlameTree *t, uint64_t min_ns, uint64_t vis_start, uint64_t vis_end,
                            FlameBox *out, uint32_t cap, int *truncated)
{
    uint32_t n = 0, head = 0;
    *truncated = 0;
    if (min_ns == 0) min_ns = 1;   /* a zero-width box is never drawn */
    FlSib *sib = NULL;
    uint32_t sib_cap = 0;
    /* The queue is out itself: box head's children are appended behind. The root
     * is not a box; it is handled as a pseudo parent at position -1. */
    uint32_t parent = 0;
    uint64_t pstart = 0, ppath = 0;
    uint32_t pdepth = 0;
    for (int root = 1;; root = 0) {
        if (!root) {
            if (head >= n) break;
            parent = out[head].node;
            pstart = out[head].start_ns;
            ppath = out[head].path;
            pdepth = out[head].depth + 1;
            head++;
        }
        uint32_t k = 0;
        for (uint32_t c = t->at(t->ctx, parent)->first_child; c != SESSION_NONE; c = t->at(t->ctx, c)->next_sibling) {
            if (k == sib_cap) {
                uint32_t nc = sib_cap ? sib_cap * 2 : 64;
                FlSib *s2 = realloc(sib, (size_t)nc * sizeof *s2);
                if (!s2) { *truncated = 1; break; }
                sib = s2;
                sib_cap = nc;
            }
            sib[k].total = t->at(t->ctx, c)->total_ns;
            sib[k].node = c;
            k++;
        }
        if (k > 1) qsort(sib, k, sizeof *sib, sib_cmp);
        uint64_t x = pstart;
        for (uint32_t i = 0; i < k; i++) {
            if (x + sib[i].total <= vis_start || x >= vis_end) {
                /* not in view: no box, no children */
            } else if (sib[i].total >= min_ns) {
                if (n == cap) { *truncated = 1; x += sib[i].total; continue; }
                out[n].start_ns = x;
                out[n].end_ns = x + sib[i].total;
                out[n].node = sib[i].node;
                out[n].depth = pdepth;
                uint64_t h = t->key_hash(t->ctx, sib[i].node);
                out[n].path = (ppath ^ (h + 0x9e3779b97f4a7c15ull + (ppath << 6) + (ppath >> 2))) * 0xff51afd7ed558ccdull;
                n++;
            } else if (sib[i].total) *truncated = 1;
            x += sib[i].total;
        }
    }
    free(sib);
    return n;
}

static int ref_cmp(const void *pa, const void *pb)
{
    const FlameRef *a = pa, *b = pb;
    if (a->depth != b->depth) return a->depth < b->depth ? -1 : 1;
    if (a->start_ns != b->start_ns) return a->start_ns < b->start_ns ? -1 : 1;
    if (a->end_ns != b->end_ns) return a->end_ns > b->end_ns ? -1 : 1;
    return a->idx < b->idx ? -1 : a->idx > b->idx;
}

void flame_ref_sort(FlameRef *r, uint32_t n)
{
    if (n > 1) qsort(r, n, sizeof *r, ref_cmp);
}

uint32_t flame_ref_trim(FlameRef *r, uint32_t n)
{
    uint32_t w = 0;
    uint32_t depth = UINT32_MAX;
    uint64_t prev_end = 0;
    for (uint32_t i = 0; i < n; i++) {
        FlameRef f = r[i];
        if (f.depth != depth) { depth = f.depth; prev_end = 0; }
        if (f.start_ns < prev_end) f.start_ns = prev_end;
        if (f.end_ns <= f.start_ns) continue;
        prev_end = f.end_ns;
        r[w++] = f;
    }
    return w;
}
