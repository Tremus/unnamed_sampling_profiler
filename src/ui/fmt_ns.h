#ifndef UI_FMT_NS_H
#define UI_FMT_NS_H

#include <stddef.h>
#include <stdint.h>

/* Nanoseconds as "789 ns", "12 us", "12.3 ms", "1.23 s" (two decimals from 1 s
 * to 10 s) or "12.3 s". Declared again by func_label.h. */
void view_format_ns(uint64_t ns, char *buf, size_t cap);

#endif
