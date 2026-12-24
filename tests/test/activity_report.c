/* The activity report (activity_report.h, AUTH.md §3.6) against a stand-in for
 * central, on the held clock: where it goes, that it is signed, its body, one
 * at start and one each interval, one at once on going busy or idle (a request
 * ceasing to count included), no answer, 429 and 5xx tried again with the
 * waits doubling, and a refusal ending it. */

#include "check.h"
#include "ocd/activity.h"
#include "ocd/activity_report.h"
#include "ocd/enroll.h"
#include "ocs/clock.h"
#include "ocw/central.h"
#include "fakehttp.h"

#include <mbedtls/base64.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Does `sig_b64` verify over central's canonical string for `body`? */
static int signature_holds(const char *pk_pem, const char *path, const char *aud, long ts, const char *body,
                           const char *sig_b64) {
    uint8_t sig[160]; size_t siglen = 0;
    if (mbedtls_base64_decode(sig, sizeof sig, &siglen, (const unsigned char *)sig_b64,
                              strlen(sig_b64)) != 0) return 0;
    mbedtls_pk_context kp;
    mbedtls_pk_init(&kp);
    int ok = 0;
    if (mbedtls_pk_parse_key(&kp, (const unsigned char *)pk_pem, strlen(pk_pem) + 1,
                             NULL, 0, NULL, NULL) == 0) {
        uint8_t bh[32];
        mbedtls_sha256((const unsigned char *)body, strlen(body), bh, 0);
        char hex[65];
        for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", bh[i]);
        char canon[640];
        int cn = snprintf(canon, sizeof canon, "openchime-machine-v2|POST|%s|%s|%ld|%s", path, aud, ts, hex);
        uint8_t h[32];
        mbedtls_sha256((const unsigned char *)canon, (size_t)cn, h, 0);
        ok = mbedtls_pk_verify(&kp, MBEDTLS_MD_SHA256, h, sizeof h, sig, siglen) == 0;
    }
    mbedtls_pk_free(&kp);
    return ok;
}

/* Milliseconds for seconds: a report every 100 ms, retries from 5 ms doubling to 20. */
static const ocd_activity_report_timing FAST_T = { 100, 5, 20 };

static char g_pk[1024], g_aud[128];
static fake_http *g_f;
static uint64_t g_start, g_now;
static uint64_t g_at[FAKE_HTTP_MAX];    /* when each request was made, in ms from the start */

/* A fresh report against central answering `statuses` in turn, then 200. */
static ocd_activity_report *begin(const int *statuses, int n, const ocd_activity_report_timing *t) {
    fake_http_answer a[FAKE_HTTP_MAX];
    for (int i = 0; i < n && i < FAKE_HTTP_MAX; i++) a[i] = (fake_http_answer){ statuses[i], NULL, NULL };
    fake_http_install(g_f, a, n, (fake_http_answer){ 200, NULL, NULL });
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    ocd_activity_start(OCD_DEPLOY_MANAGED);
    g_start = g_now = ocs_clock_mono_ms();
    ocd_activity_report *r = ocd_activity_report_new("https://central.example/v1/workspace/machine/enroll/claim",
                                                    g_aud, g_pk, t);
    CHECK(r != NULL);
    return r;
}

/* Move the clock to `at` ms from the start and step; the next due, in ms from the start. */
static uint64_t step_at(ocd_activity_report *r, uint64_t at) {
    if (g_start + at > g_now) { ocs_clock_advance(g_start + at - g_now); g_now = g_start + at; }
    int seen = g_f->seen;
    uint64_t due = ocd_activity_report_step(r, g_now);
    for (int i = seen; i < g_f->seen && i < FAKE_HTTP_MAX; i++) g_at[i] = at;
    return due == UINT64_MAX ? UINT64_MAX : due - g_start;
}

static void end(ocd_activity_report *r) {
    ocd_activity_report_stop(r);
    ocd_activity_start(OCD_DEPLOY_SELF_HOSTED);
    ocs_clock_release();
    fake_http_remove();
}

static void test_cadence_and_body(void) {
    ocd_activity_report *r = begin(NULL, 0, &FAST_T);
    if (!r) return;
    /* At start, at once, then each interval. */
    CHECK(step_at(r, 0) == 100 && g_f->seen == 1);
    CHECK(step_at(r, 50) == 100 && g_f->seen == 1);
    CHECK(step_at(r, 100) == 200 && g_f->seen == 2);
    CHECK(strcmp(g_f->method[0], "POST") == 0);
    CHECK(strcmp(g_f->path[0], OCW_CENTRAL_ACTIVITY) == 0);
    CHECK(strcmp(OCW_CENTRAL_ACTIVITY, "/v1/workspace/machine/activity") == 0);
    CHECK(strcmp(g_f->aud[0], g_aud) == 0 && strcmp(g_f->ver[0], "2") == 0);
    CHECK(signature_holds(g_pk, g_f->path[0], g_aud, g_f->ts[0], g_f->body[0], g_f->sig[0]));
    CHECK(strcmp(g_f->body[0], "{\"version\":1,\"idle\":true,\"idleSince\":\"2026-06-01T12:00:00Z\","
                               "\"busy\":{\"sessions\":0,\"requests\":0,\"calls\":0,\"callWork\":0,"
                               "\"outgoing\":0,\"imports\":0,\"exports\":0,\"appJobs\":0},"
                               "\"nextWakeAt\":null}") == 0);

    /* Going busy reports at once, and the interval counts from it. */
    ocs_clock_advance(30); g_now += 30;
    ocd_activity_begin(OCD_BUSY_CALLS);
    ocd_activity_wake_at(OCD_WAKE_REMINDERS, OC_TEST_WALL_MS + 3600000);
    CHECK(step_at(r, 130) == 230 && g_f->seen == 3 && g_at[2] == 130);
    CHECK(strcmp(g_f->body[2], "{\"version\":1,\"idle\":false,\"idleSince\":null,"
                               "\"busy\":{\"sessions\":0,\"requests\":0,\"calls\":1,\"callWork\":0,"
                               "\"outgoing\":0,\"imports\":0,\"exports\":0,\"appJobs\":0},"
                               "\"nextWakeAt\":\"2026-06-01T13:00:00Z\"}") == 0);
    /* More of what keeps it busy is no change; going idle reports at once. */
    ocd_activity_begin(OCD_BUSY_SESSIONS);
    CHECK(step_at(r, 150) == 230 && g_f->seen == 3);
    ocd_activity_end(OCD_BUSY_SESSIONS);
    ocd_activity_end(OCD_BUSY_CALLS);
    CHECK(step_at(r, 160) == 260 && g_f->seen == 4);
    CHECK(strstr(g_f->body[3], "\"idle\":true") != NULL);
    end(r);
}

static void test_request_window(void) {
    /* A long interval: the report wakes when the last request stops counting. */
    static const ocd_activity_report_timing LONG_T = { 600000, 5, 20 };
    ocd_activity_report *r = begin(NULL, 0, &LONG_T);
    if (!r) return;
    ocd_activity_request();
    CHECK(step_at(r, 0) == OCD_ACTIVITY_REQUEST_WINDOW_MS && g_f->seen == 1);
    CHECK(strstr(g_f->body[0], "\"idle\":false") != NULL && strstr(g_f->body[0], "\"requests\":1") != NULL);
    CHECK(step_at(r, OCD_ACTIVITY_REQUEST_WINDOW_MS) == OCD_ACTIVITY_REQUEST_WINDOW_MS + 600000);
    CHECK(g_f->seen == 2 && strstr(g_f->body[1], "\"idle\":true") != NULL);
    end(r);
}

static void test_retries_and_refusal(void) {
    /* No answer, 503 and 429 tried again after 5, 10 and 20 ms; the 200 puts it back on the interval. */
    static const int S[] = { 0, 503, 429, 200 };
    ocd_activity_report *r = begin(S, 4, &FAST_T);
    if (!r) return;
    CHECK(step_at(r, 0) == 5);
    /* A change while a retry waits does not send early. */
    ocd_activity_begin(OCD_BUSY_EXPORTS);
    CHECK(step_at(r, 2) == 5 && g_f->seen == 1);
    CHECK(step_at(r, 5) == 15);
    CHECK(step_at(r, 15) == 35);
    CHECK(step_at(r, 35) == 135 && g_f->seen == 4);
    CHECK(g_at[1] == 5 && g_at[2] == 15 && g_at[3] == 35);
    /* The retry carries the activity as it is when sent. */
    CHECK(strstr(g_f->body[3], "\"exports\":1") != NULL);
    end(r);

    /* A refusal ends it: nothing more, whatever changes. */
    static const int R[] = { 200, 403 };
    r = begin(R, 2, &FAST_T);
    if (!r) return;
    CHECK(step_at(r, 0) == 100);
    CHECK(step_at(r, 100) == UINT64_MAX && g_f->seen == 2);
    ocd_activity_begin(OCD_BUSY_IMPORTS);
    CHECK(step_at(r, 500) == UINT64_MAX && g_f->seen == 2);
    end(r);

    /* Nothing to report with: no report, never a crash. */
    CHECK(ocd_activity_report_new(NULL, g_aud, g_pk, NULL) == NULL);
    CHECK(ocd_activity_report_new("https://central.example", g_aud, NULL, NULL) == NULL);
    ocd_activity_report_stop(NULL);
}

int run_activity_report_tests(void) {
    printf("test_activity_report: the activity report against a stand-in central (the route, signed, "
           "its body, at start and each interval, at once on going busy or idle, a request ceasing to "
           "count, retried on no answer, 429 and 5xx, ended by a refusal)\n");
    CHECK(ocd_enroll_generate(g_pk, sizeof g_pk, g_aud, sizeof g_aud) == 0);
    g_f = calloc(1, sizeof *g_f);
    CHECK(g_f != NULL);
    if (!g_f) return failures;
    test_cadence_and_body();
    test_request_window();
    test_retries_and_refusal();
    free(g_f);
    return failures;
}
