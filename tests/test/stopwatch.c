/* The stop watch (stopwatch.h), on the held clock: a stop that never finishes
 * calls the overdue hook once, when its time is up, naming the stage still
 * stopping; a stop that finishes in time never calls it; and the daemon's own
 * times fit inside the host's. */

#include "check.h"
#include "ocd/stopwatch.h"
#include "ocs/clock.h"

#include <stdio.h>
#include <string.h>

static int g_calls;
static char g_stage[64];

static void on_overdue(void *ctx, const char *stage) {
    (void)ctx;
    g_calls++;
    snprintf(g_stage, sizeof g_stage, "%s", stage);
}

static void test_overdue(void) {
    g_calls = 0;
    g_stage[0] = '\0';
    ocd_stopwatch *w = ocd_stopwatch_new(500, on_overdue, NULL);
    CHECK(w != NULL);
    if (!w) return;
    /* Not begun: nothing to watch. */
    CHECK(ocd_stopwatch_step(w, 10000) == UINT64_MAX && g_calls == 0);
    ocd_stopwatch_begin(w, 1000);
    ocd_stopwatch_begin(w, 1200);            /* a second begin does not move the time */
    ocd_stopwatch_stage(w, "the mail workers");
    CHECK(ocd_stopwatch_step(w, 1499) == 1500 && g_calls == 0);
    CHECK(ocd_stopwatch_step(w, 1500) == UINT64_MAX && g_calls == 1);
    CHECK(strcmp(g_stage, "the mail workers") == 0);
    /* Once only, and never after a later done. */
    CHECK(ocd_stopwatch_step(w, 5000) == UINT64_MAX && g_calls == 1);
    ocd_stopwatch_done(w);
    CHECK(ocd_stopwatch_step(w, 6000) == UINT64_MAX && g_calls == 1);
    ocd_stopwatch_free(w);
}

static void test_in_time(void) {
    g_calls = 0;
    ocd_stopwatch *w = ocd_stopwatch_new(500, on_overdue, NULL);
    CHECK(w != NULL);
    if (!w) return;
    ocd_stopwatch_begin(w, 1000);
    ocd_stopwatch_stage(w, "the database writer");
    CHECK(ocd_stopwatch_step(w, 1400) == 1500);
    ocd_stopwatch_done(w);
    CHECK(ocd_stopwatch_step(w, 2000) == UINT64_MAX && g_calls == 0);
    ocd_stopwatch_free(w);

    /* Armed, triggered by the stop and done before its time: its thread ends
     * and the hook is never called. Armed and never triggered: freed cleanly. */
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    w = ocd_stopwatch_new(OCD_STOP_WATCH_SECS * 1000ull, on_overdue, NULL);
    CHECK(w != NULL && ocd_stopwatch_arm(w) == 0);
    ocd_stopwatch_trigger(w);
    ocd_stopwatch_done(w);
    ocd_stopwatch_free(w);
    w = ocd_stopwatch_new(OCD_STOP_WATCH_SECS * 1000ull, on_overdue, NULL);
    CHECK(w != NULL && ocd_stopwatch_arm(w) == 0);
    ocd_stopwatch_free(w);
    ocs_clock_release();
    CHECK(g_calls == 0);

    CHECK(ocd_stopwatch_new(500, NULL, NULL) == NULL);
    ocd_stopwatch_free(NULL);
}

static void test_times(void) {
    /* Out within 110 s, the writer's grace included, inside the host's 120. */
    CHECK(OCD_STOP_SECS == 110 && OCD_STOP_HOST_SECS == 120);
    CHECK(OCD_STOP_WATCH_SECS + OCD_STOP_WRITER_GRACE_SECS == OCD_STOP_SECS);
    CHECK(OCD_STOP_SECS < OCD_STOP_HOST_SECS);
}

int run_stopwatch_tests(void) {
    printf("test_stopwatch: a stop that never finishes calls the overdue hook once, naming the stage "
           "still stopping; one that finishes in time never does; out within 110 s of the host's 120\n");
    test_overdue();
    test_in_time();
    test_times();
    return failures;
}
