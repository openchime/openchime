/* The platform's clocks on Windows: GetTickCount64, the system time and the
 * performance counter (clock.h, clock.priv.h). mingw has no clock_gettime
 * without linking winpthread. */
#include "ocs/clock.h"
#include "ocs/clock.priv.h"

#include <windows.h>

uint64_t ocs_clock_real_mono_ms(void) { return (uint64_t)GetTickCount64(); }

uint64_t ocs_clock_real_wall_ms(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;   /* 100 ns since 1601 */
    return (t - 116444736000000000ull) / 10000u;
}

uint64_t ocs_clock_real_ns(void) {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart / (uint64_t)f.QuadPart * 1000000000u +
           (uint64_t)c.QuadPart % (uint64_t)f.QuadPart * 1000000000u / (uint64_t)f.QuadPart;
}

/* A thread's own time is not read here. */
uint64_t ocs_clock_cpu_ns(void) { return 0; }
