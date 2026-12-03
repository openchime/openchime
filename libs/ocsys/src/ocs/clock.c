/* The one clock -- see clock.h. The real clocks are the platform's
 * (clock.<platform>.c): on POSIX clock_gettime, on Windows GetTickCount64 and
 * the system time. */
#include "ocs/clock.h"
#include "ocs/clock.priv.h"

/* What is held: nothing, both clocks (ocs_clock_hold), or the wall clock alone
 * (ocs_clock_hold_wall). */
enum { HELD_NONE, HELD_BOTH, HELD_WALL };
static int      g_held;
static uint64_t g_mono_ms, g_wall_ms;

int ocs_clock_held(void) { return __atomic_load_n(&g_held, __ATOMIC_ACQUIRE); }

uint64_t ocs_clock_mono_ms(void) {
    return __atomic_load_n(&g_held, __ATOMIC_ACQUIRE) == HELD_BOTH ? __atomic_load_n(&g_mono_ms, __ATOMIC_ACQUIRE)
                                                                : ocs_clock_real_mono_ms();
}

uint64_t ocs_clock_wall_ms(void) {
    return ocs_clock_held() ? __atomic_load_n(&g_wall_ms, __ATOMIC_ACQUIRE) : ocs_clock_real_wall_ms();
}

time_t ocs_clock_wall_s(void) { return (time_t)(ocs_clock_wall_ms() / 1000u); }

void ocs_clock_hold(uint64_t mono_ms, uint64_t wall_ms) {
    __atomic_store_n(&g_mono_ms, mono_ms, __ATOMIC_RELEASE);
    __atomic_store_n(&g_wall_ms, wall_ms, __ATOMIC_RELEASE);
    __atomic_store_n(&g_held, HELD_BOTH, __ATOMIC_RELEASE);
}

void ocs_clock_hold_wall(uint64_t wall_ms) {
    __atomic_store_n(&g_wall_ms, wall_ms, __ATOMIC_RELEASE);
    __atomic_store_n(&g_held, HELD_WALL, __ATOMIC_RELEASE);
}

void ocs_clock_advance(uint64_t ms) {
    if (__atomic_load_n(&g_held, __ATOMIC_ACQUIRE) == HELD_BOTH) __atomic_add_fetch(&g_mono_ms, ms, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&g_wall_ms, ms, __ATOMIC_ACQ_REL);
}

void ocs_clock_set_wall(uint64_t wall_ms) { __atomic_store_n(&g_wall_ms, wall_ms, __ATOMIC_RELEASE); }

void ocs_clock_release(void) { __atomic_store_n(&g_held, HELD_NONE, __ATOMIC_RELEASE); }
