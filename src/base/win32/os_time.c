#include "base/os_time.h"

#include <windows.h>

uint64_t os_mono_ns(void)
{
    static volatile LONGLONG freq;   /* benign race: every thread stores the same value */
    LONGLONG f = freq;
    LARGE_INTEGER c;
    if (f == 0) {
        LARGE_INTEGER q;
        QueryPerformanceFrequency(&q);
        f = q.QuadPart;
        freq = f;
    }
    QueryPerformanceCounter(&c);
    uint64_t n = (uint64_t)c.QuadPart, hz = (uint64_t)f;
    return (n / hz) * 1000000000ull + (n % hz) * 1000000000ull / hz;
}

uint64_t os_mono_ms(void) { return os_mono_ns() / 1000000ull; }

uint64_t os_wall_ns(void)
{
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;   /* 100 ns since 1601 */
    return (t - 116444736000000000ull) * 100ull;
}
