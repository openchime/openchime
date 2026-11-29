/* The one clock -- see clock.h. The real clocks are the platform's: on POSIX
 * clock_gettime, on Windows GetTickCount64 and the system time (mingw has no
 * clock_gettime without linking winpthread). */
#include "clock.h"

#ifdef _WIN32
#include <windows.h>
#endif

static int      g_held;
static uint64_t g_mono_ms, g_wall_ms;

static uint64_t real_mono_ms(void) {
#ifdef _WIN32
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

static uint64_t real_wall_ms(void) {
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;   /* 100 ns since 1601 */
    return (t - 116444736000000000ull) / 10000u;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

uint64_t oc_clock_real_ns(void) {
#ifdef _WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart / (uint64_t)f.QuadPart * 1000000000u +
           (uint64_t)c.QuadPart % (uint64_t)f.QuadPart * 1000000000u / (uint64_t)f.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
#endif
}

uint64_t oc_clock_cpu_ns(void) {
#if defined(_WIN32) || !defined(CLOCK_THREAD_CPUTIME_ID)
    return 0;
#else
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
#endif
}

#ifndef _WIN32
void oc_clock_real_ts(struct timespec *ts) { clock_gettime(CLOCK_MONOTONIC, ts); }

void oc_clock_deadline(struct timespec *ts, clockid_t clock, uint64_t in_ms) {
    clock_gettime(clock, ts);
    ts->tv_sec += (time_t)(in_ms / 1000u);
    ts->tv_nsec += (long)(in_ms % 1000u) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) { ts->tv_sec++; ts->tv_nsec -= 1000000000L; }
}
#endif

int oc_clock_held(void) { return __atomic_load_n(&g_held, __ATOMIC_ACQUIRE); }

uint64_t oc_clock_mono_ms(void) {
    return oc_clock_held() ? __atomic_load_n(&g_mono_ms, __ATOMIC_ACQUIRE) : real_mono_ms();
}

uint64_t oc_clock_wall_ms(void) {
    return oc_clock_held() ? __atomic_load_n(&g_wall_ms, __ATOMIC_ACQUIRE) : real_wall_ms();
}

time_t oc_clock_wall_s(void) { return (time_t)(oc_clock_wall_ms() / 1000u); }

void oc_clock_hold(uint64_t mono_ms, uint64_t wall_ms) {
    __atomic_store_n(&g_mono_ms, mono_ms, __ATOMIC_RELEASE);
    __atomic_store_n(&g_wall_ms, wall_ms, __ATOMIC_RELEASE);
    __atomic_store_n(&g_held, 1, __ATOMIC_RELEASE);
}

void oc_clock_advance(uint64_t ms) {
    __atomic_add_fetch(&g_mono_ms, ms, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&g_wall_ms, ms, __ATOMIC_ACQ_REL);
}

void oc_clock_set_wall(uint64_t wall_ms) { __atomic_store_n(&g_wall_ms, wall_ms, __ATOMIC_RELEASE); }

void oc_clock_release(void) { __atomic_store_n(&g_held, 0, __ATOMIC_RELEASE); }
