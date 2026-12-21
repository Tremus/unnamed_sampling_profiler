#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui/flame_layout.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "test_flame_layout: %s:%d: %s\n", __FILE__, __LINE__, #c); f++; } } while (0)

typedef struct T { AggTreeNode n[16]; } T;

static const AggTreeNode *at(const void *ctx, uint32_t i) { return &((const T *)ctx)->n[i]; }
static uint64_t kh(const void *ctx, uint32_t i) { (void)ctx; return i * 7u + 1u; }

static void node(T *t, uint32_t i, uint32_t parent, uint64_t total)
{
    AggTreeNode *n = &t->n[i];
    memset(n, 0, sizeof *n);
    n->total_ns = total;
    n->func = i;
    n->parent = parent;
    n->first_child = SESSION_NONE;
    n->next_sibling = SESSION_NONE;
    if (i && parent != SESSION_NONE) {   /* append to the parent's list */
        uint32_t *link = &t->n[parent].first_child;
        while (*link != SESSION_NONE) link = &t->n[*link].next_sibling;
        *link = i;
    }
}

int test_label_cache(void);

int test_flame_layout(void)
{
    int f = 0;
    T t;
    /* root 100: proc1 (60) with a(10) b(40) c(5) ; proc2 (30) with d(30) ; proc3 (0) */
    node(&t, 0, SESSION_NONE, 100);
    node(&t, 1, 0, 60);
    node(&t, 2, 0, 30);
    node(&t, 3, 1, 10);
    node(&t, 4, 1, 40);
    node(&t, 5, 1, 5);
    node(&t, 6, 2, 30);
    node(&t, 7, 0, 0);
    FlameTree ft = { &t, at, kh };
    FlameBox out[16];
    int trunc = 0;
    uint32_t n = flame_graph_layout(&ft, 0, 0, UINT64_MAX, out, 16, &trunc);
    CHECK(n == 6 && !trunc);   /* the zero-weight process is not drawn */
    /* depth 0: heavier first, proc1 at 0..60 then proc2 at 60..90 */
    CHECK(out[0].node == 1 && out[0].start_ns == 0 && out[0].end_ns == 60 && out[0].depth == 0);
    CHECK(out[1].node == 2 && out[1].start_ns == 60 && out[1].end_ns == 90 && out[1].depth == 0);
    /* depth 1: children of proc1 heaviest first, inside it; then proc2's child */
    CHECK(out[2].node == 4 && out[2].start_ns == 0 && out[2].end_ns == 40 && out[2].depth == 1);
    CHECK(out[3].node == 3 && out[3].start_ns == 40 && out[3].end_ns == 50);
    CHECK(out[4].node == 5 && out[4].start_ns == 50 && out[4].end_ns == 55);
    CHECK(out[5].node == 6 && out[5].start_ns == 60 && out[5].end_ns == 90 && out[5].depth == 1);
    /* output is ordered by depth, then start, and one depth never overlaps */
    for (uint32_t i = 1; i < n; i++) {
        CHECK(out[i].depth >= out[i - 1].depth);
        if (out[i].depth == out[i - 1].depth) CHECK(out[i].start_ns >= out[i - 1].end_ns);
    }
    /* the path hash tells equal functions under different parents apart */
    CHECK(out[2].path != out[5].path && out[2].path != out[0].path);

    /* min_ns leaves narrow boxes out and says so; the others keep their place */
    n = flame_graph_layout(&ft, 8, 0, UINT64_MAX, out, 16, &trunc);
    CHECK(trunc == 1 && n == 5);
    CHECK(out[3].node == 3 && out[3].start_ns == 40);

    /* a cap loses the deepest boxes, not the widest */
    n = flame_graph_layout(&ft, 0, 0, UINT64_MAX, out, 3, &trunc);
    CHECK(n == 3 && trunc == 1 && out[0].depth == 0 && out[1].depth == 0 && out[2].depth == 1);

    /* zoomed to 40..60: only boxes touching it (proc2 starts at 60, node 4 ends at 40) */
    n = flame_graph_layout(&ft, 0, 40, 60, out, 16, &trunc);
    CHECK(n == 3 && out[0].node == 1 && out[1].node == 3 && out[2].node == 5 && trunc == 0);
    /* the whole range's cut-off (6) hides the 5 wide box; the cut-off of a zoom (1) keeps it */
    n = flame_graph_layout(&ft, 6, 40, 60, out, 16, &trunc);
    CHECK(n == 2 && trunc == 1);
    n = flame_graph_layout(&ft, 1, 40, 60, out, 16, &trunc);
    CHECK(n == 3 && trunc == 0);

    /* the visible range: no zoom, a zoom, padding, clamping, hostile input */
    uint64_t va, vb;
    flame_visible_range(0, 0, 100000000000ull, &va, &vb);
    CHECK(va == 0 && vb == 100000000000ull);
    flame_visible_range(10.0, 18.0, 100000000000ull, &va, &vb);
    CHECK(va == 9000000000ull && vb == 19000000000ull);
    flame_visible_range(-5.0, 1000.0, 100000000000ull, &va, &vb);
    CHECK(va == 0 && vb == 100000000000ull);
    flame_visible_range(0.0 / 0.0, 5.0, 100ull, &va, &vb);
    CHECK(va == 0 && vb == 100);
    flame_visible_range(1e300, 2e300, 100ull, &va, &vb);
    CHECK(va == 0 && vb == 100);
    flame_visible_range(-1e300, -5, 100ull, &va, &vb);
    CHECK(va == 0 && vb == 100);

    /* a root with no children */
    node(&t, 0, SESSION_NONE, 0);
    n = flame_graph_layout(&ft, 0, 0, UINT64_MAX, out, 16, &trunc);
    CHECK(n == 0);

    CHECK(flame_ns_to_s(1500000000ull) == 1.5);
    CHECK(flame_ns_to_s(0) == 0.0);

    /* chart order: depth, then start, longer first */
    FlameRef r[6] = {
        { 50, 60, 0, 1 }, { 0, 100, 1, 0 }, { 0, 40, 2, 1 }, { 0, 40, 3, 0 }, { 10, 20, 4, 1 }, { 5, 9, 5, 0 },
    };
    flame_ref_sort(r, 6);
    CHECK(r[0].idx == 1 && r[1].idx == 3 && r[2].idx == 5);   /* depth 0: 0..100, 0..40, 5..9 */
    CHECK(r[3].idx == 2 && r[4].idx == 4 && r[5].idx == 0);
    /* trim: at depth 0 the two spans inside 0..100 are dropped, at depth 1 the one inside 0..40 */
    uint32_t k = flame_ref_trim(r, 6);
    CHECK(k == 3);
    CHECK(r[0].idx == 1 && r[1].idx == 2 && r[2].idx == 0);
    /* a partial overlap is cut to start where the previous ended */
    FlameRef q[2] = { { 0, 50, 0, 0 }, { 30, 80, 1, 0 } };
    CHECK(flame_ref_trim(q, 2) == 2 && q[1].start_ns == 50 && q[1].end_ns == 80);
    f += test_label_cache();
    return f;
}

/* ---- label cache ---- */

#include "ui/label_cache.h"

static int g_formats;
static void fmt_key(void *ctx, const AggFuncKey *k, char *buf, size_t cap)
{
    (void)ctx;
    g_formats++;
    snprintf(buf, cap, "fn%llu", (unsigned long long)k->start);
}

int test_label_cache(void)
{
    int f = 0;
    LabelCache c;
    memset(&c, 0, sizeof c);
    enum { N = 140000 };   /* more than one frame's worst case (GRAPH_CAP + CHART_CAP) */
    uint32_t *off = malloc(N * sizeof *off);
    CHECK(off != NULL);
    for (uint32_t i = 0; i < N; i++) {
        AggFuncKey k;
        memset(&k, 0, sizeof k);
        k.start = i + 1;
        off[i] = lc_get(&c, &k, fmt_key, NULL);
        CHECK(off[i] != 0);
    }
    CHECK(c.used == N && g_formats == N);
    /* a second pass hits every key, formats nothing and finds the same text */
    for (uint32_t i = 0; i < N; i++) {
        AggFuncKey k;
        memset(&k, 0, sizeof k);
        k.start = i + 1;
        if (lc_get(&c, &k, fmt_key, NULL) != off[i]) { CHECK(0); break; }
    }
    CHECK(g_formats == N);
    CHECK(strcmp(lc_text(&c, off[5999]), "fn6000") == 0);
    CHECK(strcmp(lc_text(&c, 0), "") == 0);
    /* lc_frame under its limits keeps everything; above them clears, and the epoch tells */
    uint32_t e = c.epoch;
    lc_frame(&c, N, (size_t)1 << 30);
    CHECK(c.epoch == e && c.used == N);
    lc_frame(&c, N - 1, (size_t)1 << 30);
    CHECK(c.epoch == e + 1 && c.used == 0);
    AggFuncKey k;
    memset(&k, 0, sizeof k);
    k.start = 7;
    CHECK(lc_get(&c, &k, fmt_key, NULL) != 0 && c.used == 1);
    free(off);
    lc_free(&c);
    return f;
}
