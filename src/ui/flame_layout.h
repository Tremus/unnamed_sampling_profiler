#ifndef UI_FLAME_LAYOUT_H
#define UI_FLAME_LAYOUT_H

#include <stddef.h>
#include <stdint.h>

#include "session/session.h"

/* Pure layout for the flame graph view (plan 4.9): no CUI types, no symbols.
 * The view turns these into cui_flame_span arrays and names them. */

/* Nanoseconds as the seconds cui_flame_graph takes. */
double flame_ns_to_s(uint64_t ns);

/* ------------------------------------------------------------ flame graph */

/* One box of the aggregated graph. x is the cumulative weight of the heavier
 * siblings before it, so width is total_ns. Output is ordered by depth, then
 * start (what cui_flame_graph needs, without cui_flame_sort). */
typedef struct FlameBox {
    uint64_t start_ns;
    uint64_t end_ns;       /* start_ns + total_ns of the node */
    uint32_t node;         /* AggTreeNode index */
    uint32_t depth;        /* 0: a process node */
    uint64_t path;         /* hash of the function keys down from the root, supplied by the caller's key hash */
} FlameBox;

/* The tree is read through at(); key_hash(ctx, node) names a node's function,
 * for the path hash. */
typedef struct FlameTree {
    const void *ctx;
    const AggTreeNode *(*at)(const void *ctx, uint32_t node);
    uint64_t (*key_hash)(const void *ctx, uint32_t node);
} FlameTree;

/* Lays out tree[0]'s descendants breadth first: siblings heaviest first (ties by
 * index), nodes lighter than min_ns left out (their width stays empty), at most
 * cap boxes (the deepest levels are what is lost). Boxes that end at or before
 * vis_start or start at or after vis_end are left out with their subtrees (no
 * flag: they are not in view); pass 0 and UINT64_MAX for everything. Returns the
 * count; *truncated is set when a box that is in view was left out for width or cap. Cost is bounded by cap and the sibling
 * counts of the boxes kept. */
uint32_t flame_graph_layout(const FlameTree *t, uint64_t min_ns, uint64_t vis_start, uint64_t vis_end,
                            FlameBox *out, uint32_t cap, int *truncated);

/* The visible x range, in ns of cumulative weight, from a zoom in seconds
 * (view_start .. view_end; end <= start means everything is visible). Widened by
 * an eighth each side for the animation's lag, clamped to [0, whole]; every
 * input may be NaN, negative or huge. min_ns for the layout is then
 * (vis_end - vis_start) / divisor. */
void flame_visible_range(double view_start, double view_end, uint64_t whole, uint64_t *vis_start, uint64_t *vis_end);

/* -------------------------------------------------------------- flame chart */

typedef struct FlameRef {
    uint64_t start_ns;
    uint64_t end_ns;
    uint32_t idx;          /* index of the chart span */
    uint32_t depth;
} FlameRef;

/* Sorts by depth, then start, longer first on a tie. */
void flame_ref_sort(FlameRef *r, uint32_t n);

/* After the sort: makes spans of one depth not overlap (a span starting before
 * the previous one at its depth ended starts there; one left empty is dropped).
 * Order is kept; returns the new count. */
uint32_t flame_ref_trim(FlameRef *r, uint32_t n);

#endif
