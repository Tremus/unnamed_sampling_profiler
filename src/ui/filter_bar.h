#ifndef UI_FILTER_BAR_H
#define UI_FILTER_BAR_H

#include "ui/view.h"

/* The filter bar (plan 3.4, 4.9; T4j): one row under the toolbar that edits the
 * shared query's search text, system-library mode, inlined-frames flag and its
 * thread, process and module lists. The on-CPU or waiting switch is the
 * toolbar's. Draw it once a frame outside any panel. */
void view_filter_bar_draw(ViewCtx *vc);

/* The shared state's filters back to "everything": no thread, process or module
 * list, no search, no system filter, no inlined frames (stub folding stays on).
 * The mode and range are not filters and stay. */
void view_filters_reset(ViewState *vs);

/* Only the thread, process and module lists: their ids are indices of one
 * session epoch and mean nothing in the next. */
void view_filters_reset_lists(ViewState *vs);

#endif
