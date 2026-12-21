#ifndef UI_SOURCE_HEAT_H
#define UI_SOURCE_HEAT_H

#include <stdbool.h>
#include <stdint.h>

#include "session/session.h"
#include "symbols/symbols.h"

/* Per-line sample counts for the Source view (plan 4.9): the per-address hits
 * of one function (AggSource) mapped to lines of one file through symbols.h.
 * Pure data: nothing here touches CUI or the file system. */

enum { SOURCE_HEAT_MAX_HITS = 20000 };   /* addresses mapped in one collection */

typedef struct {
    uint32_t line;            /* 1 based */
    uint32_t self_samples, total_samples;
    uint64_t self_ns, total_ns;
} SourceLine;

typedef struct {
    SourceLine *lines;        /* after source_heat_finish: sorted by line, one entry per line */
    uint32_t    n, cap;
    uint64_t    max_self_ns, max_total_ns;
    uint64_t    sum_self_ns;
    uint32_t    first_line, last_line;  /* lines with counts; 0 when none */
    uint32_t    pending;      /* addresses whose module was still unread: the counts are incomplete */
    uint32_t    other_file;   /* addresses attributed to no line of the shown file */
} SourceHeat;

void source_heat_reset(SourceHeat *h);          /* empties, keeps the storage */
void source_heat_free(SourceHeat *h);
bool source_heat_add(SourceHeat *h, uint32_t line, uint64_t self_ns, uint64_t total_ns,
                     uint32_t self_samples, uint32_t total_samples);
/* Sorts by line, merges equal lines, computes the maxima and the line range. */
void source_heat_finish(SourceHeat *h);
const SourceLine *source_heat_find(const SourceHeat *h, uint32_t line);

/* 0 for no time, else in (0, 1]: the square root of the share of max, so a line
 * with 1% of the hottest line is still visible. */
float source_heat_level(uint64_t ns, uint64_t max_ns);

/* Fills h (reset first) from the hits of src, whose addresses are mapped with
 * symbols->lookup. A hit goes to the line of the first frame of its lookup
 * (innermost first) that is in `file`, so time in an inlined function lands on
 * the call site in this file. Every hit is looked up as a program counter: the
 * builder stores a return address minus 1 (AggAddrHit), so it lands on the
 * line of its call. Never blocks: a pending module counts in h->pending. At
 * most SOURCE_HEAT_MAX_HITS hits are mapped. */
void source_heat_collect(SourceHeat *h, Symbols *sym, const AggSource *src, const char *file);

/* Pure scroll and column maths of the view. Clamp a scroll offset (pixels) to
 * [0, content - view]; NaN and negatives give 0. */
float    source_scroll_clamp(float scroll, float content_h, float view_h);
/* Whole columns of width char_w that fit in width: 0 when none, at most max_cols. */
uint32_t source_cols_fit(float width, float char_w, uint32_t max_cols);

#endif
