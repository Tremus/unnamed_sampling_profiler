#include <stdio.h>
#include <string.h>

#include "ui/fmt_ns.h"

static int check(uint64_t ns, const char *want)
{
    char b[32];
    view_format_ns(ns, b, sizeof b);
    if (strcmp(b, want) == 0) return 0;
    fprintf(stderr, "view_format_ns(%llu) = \"%s\", want \"%s\"\n", (unsigned long long)ns, b, want);
    return 1;
}

int test_fmt_ns(void)
{
    int f = 0;
    f += check(0, "0 ns");
    f += check(999, "999 ns");
    f += check(12000, "12 us");
    f += check(108000000ull, "108.0 ms");
    f += check(999000000ull, "999.0 ms");
    f += check(1000000000ull, "1.00 s");
    f += check(4560000000ull, "4.56 s");
    f += check(9990000000ull, "9.99 s");
    f += check(12300000000ull, "12.3 s");
    return f;
}
