#include "posix_priv.h"

#include <time.h>

#include "base/os_time.h"

static uint64_t clock_ns(clockid_t id)
{
    struct timespec ts;
    clock_gettime(id, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

uint64_t os_mono_ns(void) { return clock_ns(CLOCK_MONOTONIC); }
uint64_t os_mono_ms(void) { return os_mono_ns() / 1000000ull; }
uint64_t os_wall_ns(void) { return clock_ns(CLOCK_REALTIME); }
