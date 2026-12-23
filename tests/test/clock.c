/* The one clock (libs/ocsys/src/ocs/clock.c): real, it moves on its own; held, it reads
 * exactly what the test set and moves only when the test moves it, both clocks
 * together, the wall clock alone when set; released, it is real again. This
 * suite reads the real clocks too, the one place they are checked against time
 * passing: it spins until a real reading changes, and no longer. */

#include <stdatomic.h>
#include "ocv/media.h"
#include "ocs/thread.h"
#include "ocs/clock.h"

#include <errno.h>
#include <pthread.h>
#include <string.h>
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

/* A wait on the held clock (ocs_clock_wait_until), driven as its steps on this
 * thread: a time the held clock has reached is due at once, and one ahead of
 * it becomes due only when an advance brings the clock there -- an advance
 * short of it leaves it ahead. (A thread asleep in the wait woken by the
 * advance is the nightly suite's: the daemon's timers, moved by
 * CLOCK_ADVANCE.) */
static void test_held_waits(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_mutex_init(&mu, NULL);
    pthread_cond_init(&cv, NULL);
    uint64_t due = OC_TEST_MONO_MS + 1000;
    pthread_mutex_lock(&mu);
    CHECK(ocs_clock_wait_until(&cv, &mu, CLOCK_REALTIME, OC_TEST_MONO_MS) == ETIMEDOUT);   /* contract: due now, at once */
    pthread_mutex_unlock(&mu);
    ocs_clock_advance(999);                                    /* short of it */
    CHECK(ocs_clock_mono_ms() < due);
    ocs_clock_advance(1);                                      /* to it */
    pthread_mutex_lock(&mu);
    CHECK(ocs_clock_wait_until(&cv, &mu, CLOCK_REALTIME, due) == ETIMEDOUT);              /* contract: due once reached */
    pthread_mutex_unlock(&mu);
    ocs_clock_release();
    pthread_cond_destroy(&cv);
    pthread_mutex_destroy(&mu);
}

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* A worker asleep until a held time: woken by the advance that brings it, it
 * does its step and waits again; an exempt one first takes `gate`, as the
 * certificate worker needs the loop that advances the clock. */
typedef struct {
    pthread_mutex_t mu, gate;
    pthread_cond_t cv;
    uint64_t due;
    int exempt, ready, done, stop;
} settle_worker;

static void *settle_run(void *arg) {
    settle_worker *w = arg;
    if (w->exempt) ocs_clock_settle_exempt_harness();
    pthread_mutex_lock(&w->mu);
    w->ready = 1;
    while (ocs_clock_wait_until(&w->cv, &w->mu, CLOCK_REALTIME, w->due) != ETIMEDOUT && !w->stop) { }
    if (w->exempt) {
        pthread_mutex_unlock(&w->mu);
        pthread_mutex_lock(&w->gate);                          /* what the advancing side holds */
        pthread_mutex_unlock(&w->gate);
        pthread_mutex_lock(&w->mu);
    }
    w->done = 1;
    while (!w->stop) ocs_clock_wait_until(&w->cv, &w->mu, CLOCK_REALTIME, UINT64_MAX);
    pthread_mutex_unlock(&w->mu);
    return NULL;
}

static int settle_start(settle_worker *w, pthread_t *th, int exempt) {
    memset(w, 0, sizeof *w);
    pthread_mutex_init(&w->mu, NULL);
    pthread_mutex_init(&w->gate, NULL);
    pthread_cond_init(&w->cv, NULL);
    w->due = ocs_clock_mono_ms() + 1000;
    w->exempt = exempt;
    if (pthread_create(th, NULL, settle_run, w) != 0) return -1;
    /* Waiting once it said so under the lock: the wait is what lets it go. */
    for (int r = 0; !r; ) { pthread_mutex_lock(&w->mu); r = w->ready; pthread_mutex_unlock(&w->mu); }
    return 0;
}

static int settle_done(settle_worker *w) {
    pthread_mutex_lock(&w->mu);
    int d = w->done;
    pthread_mutex_unlock(&w->mu);
    return d;
}

static void settle_end(settle_worker *w, pthread_t th) {
    pthread_mutex_lock(&w->mu);
    w->stop = 1;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
    pthread_join(th, NULL);
    pthread_cond_destroy(&w->cv);
    pthread_mutex_destroy(&w->gate);
    pthread_mutex_destroy(&w->mu);
}

/* Settling (the harness and test builds): an advance returns only once the
 * worker it woke has done its step and waits again; an exempt worker is not
 * waited for, so an advance returns while that worker is still held by what
 * the advancing side holds -- the certificate worker, whose CA dials back
 * into the loop that is advancing the clock. */
static void test_settle(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    ocs_clock_settle_harness(1);
    settle_worker w;
    pthread_t th;
    CHECK(settle_start(&w, &th, 0) == 0);
    ocs_clock_advance(999);                                    /* short of it: not woken to work */
    CHECK(!settle_done(&w));
    ocs_clock_advance(1);
    CHECK(settle_done(&w));                                    /* contract: done when the advance returns */
    settle_end(&w, th);

    CHECK(settle_start(&w, &th, 1) == 0);
    pthread_mutex_lock(&w.gate);
    ocs_clock_advance(1000);                                   /* contract: returns, the worker still held */
    CHECK(!settle_done(&w));
    pthread_mutex_unlock(&w.gate);
    for (int d = 0; !d; ) d = settle_done(&w);                 /* and then it goes on */
    settle_end(&w, th);
    ocs_clock_settle_harness(0);
    ocs_clock_release();
}
#endif

/* Two media threads, the second taking what the first makes: once a step has
 * settled, both have done all that fell due in it, whatever the scheduler did,
 * and one that ended is waited for no more. */
static atomic_int g_made, g_taken, g_media_stop;
static int64_t    g_media_from;
static void *media_maker(void *arg) {
    int64_t due = g_media_from;
    while (!atomic_load(&g_media_stop))
        if (ocv_media_clock_wait_until(due, 100)) { atomic_fetch_add(&g_made, 1); due += 10000; }
    return arg;
}
static void *media_taker(void *arg) {
    while (!atomic_load(&g_media_stop)) {
        if (atomic_load(&g_taken) < atomic_load(&g_made)) atomic_fetch_add(&g_taken, 1);
        else ocv_media_idle_harness();
    }
    return arg;
}
static void test_media_settle_harness(void) {
    ocs_thread a, b;
    ocv_media_clock_hold();
    g_media_from = ocv_media_clock_us();
    CHECK(ocv_media_thread_create(&b, media_taker, NULL) == 0 && ocv_media_thread_create(&a, media_maker, NULL) == 0);
    ocv_media_clock_settle_harness();
    CHECK(atomic_load(&g_made) == 1 && atomic_load(&g_taken) == 1);
    for (int i = 1; i <= 20; i++) {
        ocv_media_clock_advance_us(100000);
        ocv_media_clock_settle_harness();
        CHECK(atomic_load(&g_made) == 1 + 10 * i && atomic_load(&g_taken) == 1 + 10 * i);
    }
    atomic_store(&g_media_stop, 1);
    ocs_thread_join(a);
    ocs_thread_join(b);
    ocv_media_clock_settle_harness();
    ocv_media_clock_advance_us(0);
}

int run_clock_tests(void) {
    printf("test_clock: the real clocks move; held, only the test moves them, or the date alone; released, real again; "
           "an advance settles the workers it woke, but not an exempt one\n");
    test_real();
    test_held();
    test_held_wall();
    test_held_waits();
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    test_settle();
#endif
    test_media_settle_harness();
    return failures;
}
