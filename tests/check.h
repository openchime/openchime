/* Shared assertion macro for the OpenChime test binary. Each test translation
 * unit includes this, accumulates into its own file-local `failures`, and
 * returns that count from its run_<suite>_tests() entry point; tests/main.c
 * sums them. A non-zero total fails `make test` and CI. */

#ifndef OC_TEST_CHECK_H
#define OC_TEST_CHECK_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

/* GCC and clang both spell it this way; a compiler without it loses only the
 * suppression, which is why this is a fallback rather than a hard error. */
#if defined(__GNUC__)
#define OC_UNUSED __attribute__((unused))
#else
#define OC_UNUSED
#endif

/* Each translation unit keeps its own counter, so a unit that includes this
 * header for the macro without ever running a CHECK has one that is never
 * touched. That is intended, not an oversight -- the alternative is a shared
 * symbol and a link order to reason about -- so it is marked as such rather
 * than left for -Wunused-variable to report in every such unit forever. */
static int failures OC_UNUSED = 0;

/* Where the last CHECK that passed is, for the runner's hang report
 * (tests/main.c). Weak, so every unit's copy is the one symbol. */
__attribute__((weak)) const char *oc_check_last_file;
__attribute__((weak)) int oc_check_last_line;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);         \
            failures++;                                                      \
        } else {                                                             \
            __atomic_store_n(&oc_check_last_file, __FILE__, __ATOMIC_RELAXED); \
            __atomic_store_n(&oc_check_last_line, __LINE__, __ATOMIC_RELAXED); \
        }                                                                    \
    } while (0)

/* Under ThreadSanitizer, which slows code five to fifteen times and unevenly. A
 * verdict never depends on how fast code runs, here or anywhere: a test asserts
 * the mechanism (the work done, a count, a bound), on a clock it injects and
 * moves, or by waiting on an outcome it can observe (docs/details/TESTING.md §2.3). */
#if defined(__SANITIZE_THREAD__)
#define OC_UNDER_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define OC_UNDER_TSAN 1
#endif
#endif
#ifndef OC_UNDER_TSAN
#define OC_UNDER_TSAN 0
#endif

/* A loop's count: the full count in the ordinary build, a tenth (at least 2)
 * under ThreadSanitizer, where a race needs the threads interleaved, not the
 * volume, and every turn costs five to fifteen times as much. */
#define TSAN_FEW(n) (OC_UNDER_TSAN ? ((n) / 10 > 2 ? (n) / 10 : 2) : (n))

/* ---- Waiting: on events, never on time --------------------------------------
 *
 * A test waits for an outcome it can observe -- a callback's counter, a model's
 * field, a stat, a frame -- for as long as it takes, and then checks it. It
 * never gives up at a deadline (on a loaded machine the deadline passes first,
 * and the test fails with nothing wrong), never sleeps a fixed time and then
 * asserts, and never counts iterations. A wait that would never end is a hang,
 * and the runner stops a suite that hangs, naming it and the last check it
 * passed (tests/main.c, OC_TEST_HANG_S). This is the one place in tests/ that
 * sleeps (scripts/test/suite/tests_lint.sh holds every other file to it). */

/* Milliseconds on CLOCK_MONOTONIC, for measuring and printing how long
 * something took: never a verdict. */
static inline uint64_t oc_test_mono_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

/* One brief pause between looks at what another thread is doing. */
static inline void oc_test_nap(void) {
    struct timespec ts = { 0, 2 * 1000000L };
    nanosleep(&ts, NULL);
}

/* Poll `cond` until it holds; its value is 1. */
#define WAIT_UNTIL(cond)                                                     \
    __extension__({                                                          \
        while (!(cond)) oc_test_nap();                                       \
        1;                                                                   \
    })

/* The same, running `step` before each look -- ticking a client, pumping a
 * relay -- for a wait whose outcome only appears when something is driven. */
#define WAIT_UNTIL_DO(step, cond)                                            \
    __extension__({                                                          \
        do { step; } while (!(cond) && (oc_test_nap(), 1));                  \
        1;                                                                   \
    })

/* ---- Skips: counted, printed, and failures in CI -------------------------------
 *
 * A check that cannot run here -- a tool not installed, IPv6 not configured --
 * says so on a SKIP line and is counted (tests/main.c prints the total). Where
 * CI is set, as GitHub Actions sets it, the runner is supposed to have
 * everything, so a skip there is a failure: a check that silently stops running
 * is a check that passes while what it covered regresses. */
extern int oc_test_skips;   /* tests/main.c */

static inline int oc_test_in_ci(void) {
    const char *ci = getenv("CI");
    return ci && ci[0] && ci[0] != '0';
}

#define SKIP(why)                                                            \
    do {                                                                     \
        oc_test_skips++;                                                     \
        printf("  SKIP %s:%d  %s\n", __FILE__, __LINE__, (why));             \
        if (oc_test_in_ci()) {                                               \
            printf("  FAIL %s:%d  skipped in CI: %s\n", __FILE__, __LINE__, (why)); \
            failures++;                                                      \
        }                                                                    \
    } while (0)

#endif /* OC_TEST_CHECK_H */
