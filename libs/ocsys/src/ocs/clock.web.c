/* The platform's clocks in a browser: clock_gettime, as Emscripten gives it
 * (clock.h, clock.priv.h). */
#include "ocs/clock.h"
#include "ocs/clock.priv.h"

static uint64_t ms_of(clockid_t clock) {
    struct timespec ts;
    clock_gettime(clock, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint64_t ns_of(clockid_t clock) {
    struct timespec ts;
    clock_gettime(clock, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

uint64_t ocs_clock_real_mono_ms(void) { return ms_of(CLOCK_MONOTONIC); }
uint64_t ocs_clock_real_wall_ms(void) { return ms_of(CLOCK_REALTIME); }
uint64_t ocs_clock_real_ns(void) { return ns_of(CLOCK_MONOTONIC); }

/* A thread's own time, where the C library has a clock for it. */
uint64_t ocs_clock_cpu_ns(void) {
#ifdef CLOCK_THREAD_CPUTIME_ID
    return ns_of(CLOCK_THREAD_CPUTIME_ID);
#else
    return 0;
#endif
}

void ocs_clock_real_ts(struct timespec *ts) { clock_gettime(CLOCK_MONOTONIC, ts); }

void ocs_clock_deadline(struct timespec *ts, clockid_t clock, uint64_t in_ms) {
    clock_gettime(clock, ts);
    ts->tv_sec += (time_t)(in_ms / 1000u);
    ts->tv_nsec += (long)(in_ms % 1000u) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) { ts->tv_sec++; ts->tv_nsec -= 1000000000L; }
}
