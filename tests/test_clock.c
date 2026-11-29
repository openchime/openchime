/* The one clock (shared/clock.c): real, it moves on its own; held, it reads
 * exactly what the test set and moves only when the test moves it, both clocks
 * together, the wall clock alone when set; released, it is real again; and
 * advances from several threads at once all count. This suite reads the real
 * clocks too, the one place they are checked against time passing. */

#include "clock.h"
#include "check.h"

#include <pthread.h>
#include <stdint.h>

/* The real clocks move: the monotonic one within a second of spinning, and the
 * wall clock is past 2020 and agrees with time(). */
static void test_real(void) {
    CHECK(!oc_clock_held());
    uint64_t m0 = oc_clock_mono_ms(), n0 = oc_clock_real_ns();
    while (oc_clock_mono_ms() == m0 && oc_clock_real_ns() - n0 < 1000000000u) { }
    CHECK(oc_clock_mono_ms() > m0);
    CHECK(oc_clock_real_ns() > n0);
    uint64_t w = oc_clock_wall_ms();
    CHECK(w > 1577836800000ull);                       /* 2020-01-01 */
    time_t t = time(NULL);
    CHECK(oc_clock_wall_s() >= t - 1 && oc_clock_wall_s() <= t + 1);
}

static void test_held(void) {
    oc_clock_hold(5000, 1700000000000ull);
    CHECK(oc_clock_held());
    uint64_t n0 = oc_clock_real_ns();
    while (oc_clock_real_ns() - n0 < 20000000u) { }   /* 20 ms of real time */
    CHECK(oc_clock_mono_ms() == 5000);                 /* contract: held, it does not move */
    CHECK(oc_clock_wall_ms() == 1700000000000ull);
    CHECK(oc_clock_wall_s() == 1700000000);
    oc_clock_advance(1500);
    CHECK(oc_clock_mono_ms() == 6500);                 /* contract: an advance moves both */
    CHECK(oc_clock_wall_ms() == 1700000001500ull);
    oc_clock_set_wall(1600000000000ull);               /* the wall clock stepped back alone */
    CHECK(oc_clock_wall_ms() == 1600000000000ull);
    CHECK(oc_clock_mono_ms() == 6500);
    CHECK(oc_clock_real_ns() > n0);                    /* contract: how long work took stays real */
    oc_clock_release();
    CHECK(!oc_clock_held());
    CHECK(oc_clock_wall_ms() > 1700000001500ull);      /* contract: real again */
}

#define ADVANCERS 4
#define ADVANCES  10000
static void *advancer(void *arg) {
    (void)arg;
    for (int i = 0; i < ADVANCES; i++) {
        oc_clock_advance(1);
        (void)oc_clock_mono_ms();
    }
    return NULL;
}

static void test_threads(void) {
    oc_clock_hold(1000, 2000);
    pthread_t t[ADVANCERS];
    int started = 0;
    for (int i = 0; i < ADVANCERS; i++) started += pthread_create(&t[i], NULL, advancer, NULL) == 0;
    CHECK(started == ADVANCERS);
    for (int i = 0; i < started; i++) pthread_join(t[i], NULL);
    CHECK(oc_clock_mono_ms() == 1000u + (uint64_t)started * ADVANCES);   /* contract: no advance lost */
    CHECK(oc_clock_wall_ms() == 2000u + (uint64_t)started * ADVANCES);
    oc_clock_release();
}

int run_clock_tests(void) {
    printf("test_clock: the real clocks move; held, only the test moves them; released, real again; concurrent advances\n");
    test_real();
    test_held();
    test_threads();
    return failures;
}
