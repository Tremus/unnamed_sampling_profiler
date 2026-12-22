#ifndef SESSION_AGG_STACK_H
#define SESSION_AGG_STACK_H

/* Shared by the wait table and the flame chart (aggregate_time.c): maps a
 * sample's stack to a node of a private top-down tree, with the link-register
 * splice (agg_splice, docs/research/leaf-unwind.md), stub folding, inlined expansion, system
 * hiding or collapsing and the module and name filters, the same way
 * aggregate_tree.c does for AggProfile. Private to src/session. */
#include "session/agg_table.h"
#include "session/session.h"

#define AGG_KEYS_MAX 16u

typedef struct {
    uint32_t tree;     /* result tree node of this session node, SESSION_NONE */
    uint32_t bits;
    uint32_t sys;      /* the node's last frame is a system frame (hide/collapse) */
} AggNodeInfo;

typedef struct {
    uint32_t last_child;
} AggTreeMeta;

typedef struct {
    const Session         *s;
    const SessionSnapshot *upto;
    const AggResolver     *r;
    const SessionQuery    *q;      /* the result's own copy */
    Arena                 *a;
    SegArray              *functions; /* AggFunction, only key is meaningful */
    SegArray              *tree;      /* AggTreeNode: [0] root, then a process level, then frames */
    SegArray               meta;      /* AggTreeMeta, parallel to tree */
    Table                  ftab;      /* AggFuncKey -> function */
    Table                  ttab;      /* (parent, func) -> node */
    AggNodeInfo           *ninfo;     /* per session node */
    uint32_t               ncap;
    uint32_t               rflags;
    uint32_t              *chain;     /* scratch */
    AggSplice              splice;
    bool                   stubs, hide, collapse, filtered;
} AggStackMap;

/* Creates the root (tree node 0). False when the arena cannot hold it. functions
 * and tree must be seg_init'ed by the caller with the element sizes of AggFunction
 * and AggTreeNode. q must outlive the map. */
bool agg_stackmap_init(AggStackMap *m, Arena *a, const SessionQuery *q,
                       SegArray *functions, SegArray *tree);
/* Before each fold: the snapshot and resolver in use. False when no space. */
bool agg_stackmap_begin(AggStackMap *m, const Session *s, const SessionSnapshot *upto,
                        const AggResolver *r);
/* Thread and process filters of the query. */
bool agg_stackmap_thread_ok(const AggStackMap *m, uint32_t thread);
/* 1: *node is the tree node of the sample's stack (the process level when
 * the sample has no frames); 0: dropped by the module filter or the name
 * search, or a leaf the snapshot does not hold; -1: no space. */
int  agg_stackmap_map(AggStackMap *m, uint32_t leaf, uint64_t lr, uint64_t time_ns, uint32_t *node);
void agg_stackmap_publish(AggStackMap *m);

/* On-CPU weight: 1e9 / the rate in effect at time_ns (the latest mark at or
 * before it; the session's rate when there is none). Samples must be asked in
 * time order. */
typedef struct {
    uint32_t mark_cur;
    uint32_t rate_hz;
} AggRate;
uint64_t agg_rate_period(AggRate *r, const Session *s, const SessionSnapshot *upto, uint64_t time_ns);

/* Wait samples in the query (overlap rule, aggregate_time.c), from *next up to upto:
 * fn gets each with its weight (the overlap; 0 for an unknown-duration wait).
 * fn returns 1 to go on, <0 to stop with AGG_NO_SPACE. *next is set to where the
 * next fold starts. */
typedef int (*AggWaitFn)(void *ctx, const SessionWaitSample *w, uint64_t weight);
AggStatus agg_wait_scan(const Session *s, const SessionQuery *q, const SessionSnapshot *upto,
                        uint32_t *next, const AggCancel *cancel, AggWaitFn fn, void *ctx);

/* The wait's interval clipped to the query range; false when it has none
 * (including an unknown-duration wait). */
bool agg_wait_clip(const SessionWaitSample *w, const SessionQuery *q, uint64_t *b, uint64_t *e);

#endif
