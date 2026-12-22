#include <stdio.h>
#include <string.h>

#include "ui/rate_label.h"

static int label(uint32_t hz, const char *want)
{
    char b[16];
    ui_rate_short_label(hz, b, sizeof b);
    if (!strcmp(b, want) && strlen(b) <= 5) return 0;
    fprintf(stderr, "ui_rate_short_label(%u) = \"%s\", want \"%s\"\n", (unsigned)hz, b, want);
    return 1;
}

int test_rate_label(void)
{
    int f = 0;
    f += label(750, "750Hz");
    f += label(8192, "8.2k");
    f += label(1950, "2.0k");
    f += label(8950, "9.0k");
    f += label(8999, "9.0k");
    f += label(8949, "8.9k");
    f += label(5000, "5kHz");
    f += label(10000, "10kHz");
    if (ui_rate_index(10000) != 5 || ui_rate_index(3000) != -1) { fprintf(stderr, "ui_rate_index\n"); f++; }
    if (!ui_rate_is_clamped(10000, 8192, 0) || ui_rate_is_clamped(10000, 10000, 0) ||
        ui_rate_is_clamped(10000, 0, 0) || ui_rate_is_clamped(5000, 1000, 1)) {
        fprintf(stderr, "ui_rate_is_clamped\n");
        f++;
    }
    char t[160];
    ui_rate_tooltip(10000, 8192, t, sizeof t);
    if (strcmp(t, "Asked for 10000Hz; the system's top rate, 8192Hz, was applied")) { fprintf(stderr, "tooltip: %s\n", t); f++; }
    return f;
}
