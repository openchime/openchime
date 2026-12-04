/* The one clock (libs/ocsys/src/ocs/clock.c): real, it moves on its own; held, it reads
 * exactly what the test set and moves only when the test moves it, both clocks
 * together, the wall clock alone when set; released, it is real again. This
 * suite reads the real clocks too, the one place they are checked against time
 * passing: it spins until a real reading changes, and no longer. */

#include "ocs/clock.h"
#include "check.h"

#include <stdint.h>
#include <time.h>

/* The real clocks move: the monotonic one turns to its next millisecond, and
 * the wall clock is past 2020 and agrees with time(). */
static void test_real(void) {
    CHECK(!ocs_clock_held());
    uint64_t m0 = ocs_clock_mono_ms(), n0 = ocs_clock_real_ns();
    while (ocs_clock_mono_ms() == m0) { }              /* until the reading changes */
    CHECK(ocs_clock_mono_ms() > m0);
    CHECK(ocs_clock_real_ns() > n0);
    uint64_t w = ocs_clock_wall_ms();
    CHECK(w > 1577836800000ull);                       /* 2020-01-01 */
    time_t t = time(NULL);
    CHECK(ocs_clock_wall_s() >= t - 1 && ocs_clock_wall_s() <= t + 1);
}

static void test_held(void) {
    ocs_clock_hold(5000, 1700000000000ull);
    CHECK(ocs_clock_held());
    /* Until a real millisecond has turned: a reading that was not held would
     * have moved with it. */
    uint64_t n0 = ocs_clock_real_ns();
    while (ocs_clock_real_ns() / 1000000u == n0 / 1000000u) { }
    CHECK(ocs_clock_mono_ms() == 5000);                 /* contract: held, it does not move */
    CHECK(ocs_clock_wall_ms() == 1700000000000ull);
    CHECK(ocs_clock_wall_s() == 1700000000);
    ocs_clock_advance(1500);
    CHECK(ocs_clock_mono_ms() == 6500);                 /* contract: an advance moves both */
    CHECK(ocs_clock_wall_ms() == 1700000001500ull);
    ocs_clock_set_wall(1600000000000ull);               /* the wall clock stepped back alone */
    CHECK(ocs_clock_wall_ms() == 1600000000000ull);
    CHECK(ocs_clock_mono_ms() == 6500);
    CHECK(ocs_clock_real_ns() > n0);                    /* contract: how long work took stays real */
    ocs_clock_release();
    CHECK(!ocs_clock_held());
    CHECK(ocs_clock_wall_ms() > 1700000001500ull);      /* contract: real again */
}

/* The wall clock alone held: the dates are the test's and move only when it
 * moves them, while the monotonic clock keeps real time for every timer. */
static void test_held_wall(void) {
    ocs_clock_hold_wall(1700000000000ull);
    CHECK(ocs_clock_held());
    uint64_t m0 = ocs_clock_mono_ms();
    uint64_t n0 = ocs_clock_real_ns();
    while (ocs_clock_real_ns() / 1000000u == n0 / 1000000u) { }
    CHECK(ocs_clock_wall_ms() == 1700000000000ull);     /* contract: held, the date does not move */
    while (ocs_clock_mono_ms() == m0) { }               /* contract: the monotonic clock is real */
    ocs_clock_advance(1500);
    CHECK(ocs_clock_wall_ms() == 1700000001500ull);     /* contract: an advance moves the date alone */
    ocs_clock_release();
    CHECK(!ocs_clock_held());
    CHECK(ocs_clock_wall_ms() > 1700000001500ull);
}

int run_clock_tests(void) {
    printf("test_clock: the real clocks move; held, only the test moves them, or the date alone; released, real again\n");
    test_real();
    test_held();
    test_held_wall();
    return failures;
}
