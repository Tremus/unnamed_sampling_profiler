#include "ui/fmt_ns.h"

#include <stdio.h>

void view_format_ns(uint64_t ns, char *buf, size_t cap)
{
    if (ns >= 10000000000ull) snprintf(buf, cap, "%.1f s", (double)ns / 1e9);
    else if (ns >= 1000000000ull) snprintf(buf, cap, "%.2f s", (double)ns / 1e9);
    else if (ns >= 1000000ull) snprintf(buf, cap, "%.1f ms", (double)ns / 1e6);
    else if (ns >= 1000ull) snprintf(buf, cap, "%.0f us", (double)ns / 1e3);
    else snprintf(buf, cap, "%llu ns", (unsigned long long)ns);
}
