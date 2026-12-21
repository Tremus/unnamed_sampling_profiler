#ifndef UI_ARGS_H
#define UI_ARGS_H

#include <stdbool.h>

/* A whole-argument, finite number of seconds, 0 to 1e9. False otherwise. */
bool ui_parse_seconds(const char *s, double *out);

/* --from and --at together need from < at. */
bool ui_range_args_ok(bool has_from, double from_s, bool has_at, double at_s);

#endif
