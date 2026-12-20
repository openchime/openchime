/* What keeps the daemon busy (activity.h): idle only when no kind of work is
 * under way, idleSince stamped on going idle and cleared on going busy, a
 * request counting for a minute on the held clock, nextWakeAt the earliest
 * timed source, the watcher called on each change, and the report's body. */

#include "check.h"
#include "ocd/activity.h"
#include "ocs/clock.h"

#include <stdio.h>
#include <string.h>

static int g_changes;
static void count_change(void *ctx) { (void)ctx; g_changes++; }

static void start(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    ocd_activity_start(OCD_DEPLOY_MANAGED);
    g_changes = 0;
    ocd_activity_watch(count_change, NULL);
}

static void test_idle_and_busy(void) {
    start();
    ocd_activity_snap s;
    ocd_activity_snapshot(&s);
    CHECK(s.idle && s.idle_since_ms == OC_TEST_WALL_MS && s.next_wake_ms == 0);

    /* Each kind but requests, on its own: busy while under way, idle after. */
    for (int k = 0; k < OCD_BUSY_KINDS; k++) {
        if (k == OCD_BUSY_REQUESTS) continue;
        int before = g_changes;
        ocd_activity_begin((ocd_busy_kind)k);
        ocd_activity_snapshot(&s);
        CHECK(!s.idle && s.idle_since_ms == 0 && s.busy[k] == 1);
        ocs_clock_advance(1000);
        ocd_activity_end((ocd_busy_kind)k);
        ocd_activity_snapshot(&s);
        CHECK(s.idle && s.busy[k] == 0 && s.idle_since_ms == ocs_clock_wall_ms());
        CHECK(g_changes == before + 2);
    }

    /* Two of a kind: busy until the last ends; an end with none started is ignored. */
    ocd_activity_begin(OCD_BUSY_SESSIONS);
    ocd_activity_begin(OCD_BUSY_SESSIONS);
    ocd_activity_end(OCD_BUSY_SESSIONS);
    ocd_activity_snapshot(&s);
    CHECK(!s.idle && s.busy[OCD_BUSY_SESSIONS] == 1);
    ocd_activity_end(OCD_BUSY_SESSIONS);
    ocd_activity_end(OCD_BUSY_SESSIONS);
    ocd_activity_snapshot(&s);
    CHECK(s.idle && s.busy[OCD_BUSY_SESSIONS] == 0);

    /* Work starting while already busy is no change. */
    int before = g_changes;
    ocd_activity_begin(OCD_BUSY_CALLS);
    ocd_activity_begin(OCD_BUSY_EXPORTS);
    ocd_activity_end(OCD_BUSY_CALLS);
    CHECK(g_changes == before + 1);
    ocd_activity_end(OCD_BUSY_EXPORTS);
    CHECK(g_changes == before + 2);
    ocs_clock_release();
}

static void test_requests_window(void) {
    start();
    ocd_activity_snap s;
    CHECK(ocd_activity_quiet_at_ms() == UINT64_MAX);
    ocd_activity_request();
    ocd_activity_request();
    ocd_activity_snapshot(&s);
    CHECK(!s.idle && s.busy[OCD_BUSY_REQUESTS] == 2 && g_changes == 1);
    CHECK(ocd_activity_quiet_at_ms() == OC_TEST_MONO_MS + OCD_ACTIVITY_REQUEST_WINDOW_MS);

    /* Still busy just under a minute on; idle once the minute is over. */
    ocs_clock_advance(OCD_ACTIVITY_REQUEST_WINDOW_MS - 1);
    ocd_activity_snapshot(&s);
    CHECK(!s.idle && s.busy[OCD_BUSY_REQUESTS] == 2);
    ocs_clock_advance(1);
    ocd_activity_snapshot(&s);
    CHECK(s.idle && s.busy[OCD_BUSY_REQUESTS] == 0 && g_changes == 2);
    CHECK(s.idle_since_ms == OC_TEST_WALL_MS + OCD_ACTIVITY_REQUEST_WINDOW_MS);
    CHECK(ocd_activity_quiet_at_ms() == UINT64_MAX);
    ocs_clock_release();
}

static void test_next_wake(void) {
    start();
    ocd_activity_snap s;
    ocd_activity_wake_at(OCD_WAKE_FEEDS, OC_TEST_WALL_MS + 900000);
    ocd_activity_wake_at(OCD_WAKE_REMINDERS, OC_TEST_WALL_MS + 300000);
    ocd_activity_wake_at(OCD_WAKE_CERTS, OC_TEST_WALL_MS + 86400000);
    ocd_activity_snapshot(&s);
    CHECK(s.idle && s.next_wake_ms == OC_TEST_WALL_MS + 300000);
    /* A source with nothing due no longer counts; timed work is not busy. */
    ocd_activity_wake_at(OCD_WAKE_REMINDERS, 0);
    ocd_activity_snapshot(&s);
    CHECK(s.idle && s.next_wake_ms == OC_TEST_WALL_MS + 900000);
    for (int w = 0; w < OCD_WAKE_KINDS; w++) ocd_activity_wake_at((ocd_wake_kind)w, 0);
    ocd_activity_snapshot(&s);
    CHECK(s.next_wake_ms == 0 && g_changes == 0);
    ocs_clock_release();
}

/* A self-hosted box keeps none of it: whatever starts, it stays idle with
 * nothing counted and nothing due, and nobody is told of a change. */
static void test_self_hosted(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    ocd_activity_start(OCD_DEPLOY_SELF_HOSTED);
    g_changes = 0;
    ocd_activity_watch(count_change, NULL);
    CHECK(!ocd_activity_on());
    for (int k = 0; k < OCD_BUSY_KINDS; k++) ocd_activity_begin((ocd_busy_kind)k);
    ocd_activity_request();
    ocd_activity_wake_at(OCD_WAKE_REMINDERS, OC_TEST_WALL_MS + 300000);
    ocd_activity_snap s;
    ocd_activity_snapshot(&s);
    CHECK(s.idle && s.next_wake_ms == 0 && g_changes == 0);
    for (int k = 0; k < OCD_BUSY_KINDS; k++) CHECK(s.busy[k] == 0);
    CHECK(ocd_activity_quiet_at_ms() == UINT64_MAX);
    /* Managed: kept, from nothing. */
    ocd_activity_start(OCD_DEPLOY_MANAGED);
    CHECK(ocd_activity_on());
    ocd_activity_begin(OCD_BUSY_CALLS);
    ocd_activity_snapshot(&s);
    CHECK(!s.idle && s.busy[OCD_BUSY_CALLS] == 1 && s.busy[OCD_BUSY_SESSIONS] == 0);
    ocd_activity_end(OCD_BUSY_CALLS);
    ocs_clock_release();
}

static void test_body(void) {
    char b[512];
    ocd_activity_snap s;
    memset(&s, 0, sizeof s);
    s.idle = 1;
    s.idle_since_ms = OC_TEST_WALL_MS;                       /* 2026-06-01T12:00:00Z */
    s.next_wake_ms = OC_TEST_WALL_MS + 3600000;              /* an hour on */
    CHECK(ocd_activity_body(&s, b, sizeof b) > 0);
    CHECK(strcmp(b, "{\"version\":1,\"idle\":true,\"idleSince\":\"2026-06-01T12:00:00Z\","
                    "\"busy\":{\"sessions\":0,\"requests\":0,\"calls\":0,\"callWork\":0,\"outgoing\":0,"
                    "\"imports\":0,\"exports\":0,\"appJobs\":0},\"nextWakeAt\":\"2026-06-01T13:00:00Z\"}") == 0);

    s.idle = 0;
    s.idle_since_ms = 0;
    s.next_wake_ms = 0;
    s.busy[OCD_BUSY_SESSIONS] = 3;
    s.busy[OCD_BUSY_OUTGOING] = 12;
    CHECK(ocd_activity_body(&s, b, sizeof b) > 0);
    CHECK(strcmp(b, "{\"version\":1,\"idle\":false,\"idleSince\":null,"
                    "\"busy\":{\"sessions\":3,\"requests\":0,\"calls\":0,\"callWork\":0,\"outgoing\":12,"
                    "\"imports\":0,\"exports\":0,\"appJobs\":0},\"nextWakeAt\":null}") == 0);

    /* Too small a buffer: refused, never cut. */
    CHECK(ocd_activity_body(&s, b, 40) == -1);
    CHECK(ocd_activity_body(NULL, b, sizeof b) == -1);
}

int run_activity_tests(void) {
    printf("test_activity: idle only when nothing is under way, idleSince on going idle, a request "
           "busy for a minute, nextWakeAt the earliest timed source, the watcher on each change, "
           "nothing kept on a self-hosted box, and the report's body\n");
    test_idle_and_busy();
    test_requests_window();
    test_next_wake();
    test_self_hosted();
    test_body();
    ocd_activity_start(OCD_DEPLOY_SELF_HOSTED);   /* as every other suite expects */
    return failures;
}
