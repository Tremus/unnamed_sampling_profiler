#ifndef BASE_OS_TIME_H
#define BASE_OS_TIME_H

#include <stdint.h>

/* Clocks. Both may be called from any thread and cannot fail.
 *
 * These are for the GUI, the helper's own timing and tests. Sample timestamps
 * are the backend's business (mach_absolute_time, the ETW clock) and do not
 * come from here. */

/* Nanoseconds on a clock that never goes back: CLOCK_MONOTONIC on POSIX,
 * QueryPerformanceCounter on Windows. The origin is arbitrary; only
 * differences mean anything. Whether it counts while the machine sleeps
 * differs by OS; no caller depends on it. */
uint64_t os_mono_ns(void);

/* Milliseconds on the same clock (os_mono_ns() / 1000000). */
uint64_t os_mono_ms(void);

/* Nanoseconds since 1970-01-01 00:00 UTC (CLOCK_REALTIME,
 * GetSystemTimePreciseAsFileTime). Can jump when the clock is set. */
uint64_t os_wall_ns(void);

#endif
