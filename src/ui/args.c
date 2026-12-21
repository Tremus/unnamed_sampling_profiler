#include "ui/args.h"

#include <math.h>
#include <stdlib.h>

bool ui_parse_seconds(const char *s, double *out)
{
    char *end;
    if (!*s) return false;
    double v = strtod(s, &end);
    if (*end || !isfinite(v) || v < 0 || v > 1e9) return false;
    *out = v;
    return true;
}

bool ui_range_args_ok(bool has_from, double from_s, bool has_at, double at_s)
{
    return !(has_from && has_at && from_s >= at_s);
}
