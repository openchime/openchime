/* Shared assertion macro for the OpenChime test binary. Each test translation
 * unit includes this, accumulates into its own file-local `failures`, and
 * returns that count from its run_<suite>_tests() entry point; tests/nightly/main.c
 * sums them. A non-zero total fails `make test` and CI. */

#ifndef OC_TEST_CHECK_H
#define OC_TEST_CHECK_H

#include "ocs/random.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* A flow's limit: none of its waits has one of its own, so a state that never
 * comes would hold the run to the job's end with nothing said. A flow still
 * running after this many seconds -- the longest takes about 190 -- is
 * stopped: the runner prints the flow, the trace's last lines and every
 * thread's stack, and the run fails (tests/nightly/main.c, on_fatal). */
#define OC_FLOW_SECONDS 600
/* The flow running, for that report (tests/nightly/main.c). */
extern const char *volatile oc_flow_name;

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

/* Where the last CHECK that passed is, for the runner's crash report
 * (tests/nightly/main.c). Weak, so every unit's copy is the one symbol. */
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

/* ---- Skips: counted, printed, and failures -----------------------------------
 *
 * A check that cannot run here -- a tool not installed, IPv6 not configured --
 * says so on a SKIP line and fails: a check that silently stops running is a
 * check that passes while what it covered regresses. What a machine needs to
 * run every check is TESTING.md §1, "Prerequisites". */
extern int oc_test_skips;   /* tests/nightly/main.c */

#define SKIP(why)                                                            \
    do {                                                                     \
        oc_test_skips++;                                                     \
        printf("  SKIP %s:%d  %s\n", __FILE__, __LINE__, (why));             \
        failures++;                                                          \
    } while (0)

/* ---- Flows: counted, for the runner's report -------------------------------
 *
 * A nightly suite runs its flows, each a `static void test_<flow>(void)`, with
 * FLOW(<flow>): the runner prints how many each suite ran and how long it took
 * (tests/nightly/main.c). */
extern int oc_flows_run;   /* tests/nightly/main.c */
extern int oc_test_ports, oc_test_starts;   /* likewise: from the first again at each flow (testenv.h) */

/* One flow, named on its own line as it starts so a failure or a stall is
 * placed; OC_TEST_FLOW, when set, runs only the flow of that name. Its ports and
 * its random bytes are its own, the same alone as among the others. */
#define FLOW(name)                                                           \
    do {                                                                     \
        const char *only_ = getenv("OC_TEST_FLOW");                          \
        if (!only_ || !*only_ || !strcmp(only_, #name)) {                    \
            printf("-- %s\n", #name);                                        \
            fflush(stdout);                                                  \
            oc_flows_run++;                                                  \
            oc_test_ports = oc_test_starts = 0;                              \
            ocs_random_seed_harness(#name);                                  \
            oc_flow_name = #name;                                            \
            alarm(OC_FLOW_SECONDS);                                          \
            test_##name();                                                   \
            alarm(0);                                                        \
        }                                                                    \
    } while (0)

/* The instant a test holds the clock at (ocs_clock_hold, docs/details/WRITING-TESTS.md
 * §3): noon UTC on 1 June 2026 on the wall, and a monotonic reading a day from
 * zero -- fixed, so nothing a test checks depends on the date or the uptime it
 * runs at. */
#define OC_TEST_WALL_MS 1780315200000ull
#define OC_TEST_MONO_MS 86400000ull

#endif /* OC_TEST_CHECK_H */
