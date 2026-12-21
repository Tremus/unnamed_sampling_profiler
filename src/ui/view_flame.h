#ifndef UI_VIEW_FLAME_H
#define UI_VIEW_FLAME_H

#include <stdbool.h>

/* The flame view's channel to the app: called once before the first frame.
 * screenshot: a run with no pointer, which selects the busiest function so the
 * highlight shows. mode: "chart" starts in the flame chart, anything else (or
 * NULL) in the aggregated flame graph. */
void view_flame_configure(bool screenshot, const char *mode);

#endif
