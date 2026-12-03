/* The address report (address_report.h, AUTH.md §3.6): what each answer means,
 * the address read from central's reply, and the report itself against a
 * stand-in for central -- where it goes, that it is signed, that {} is sent as
 * it is, that no answer, 422, 429 and 5xx are tried again, that a refusal ends
 * it, and that a round follows a recorded one. */

#include "check.h"
#include "ocd/address_report.h"
#include "ocd/enroll.h"
#include "ocs/clock.h"
#include "fakehttp.h"

#include <mbedtls/base64.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_disposition(void) {
    CHECK(ocd_address_report_disposition(1, 200) == OCD_ADDRESS_RECORDED);
    CHECK(ocd_address_report_disposition(1, 204) == OCD_ADDRESS_RECORDED);
    CHECK(ocd_address_report_disposition(0, 0) == OCD_ADDRESS_RETRY);      /* no answer at all */
    CHECK(ocd_address_report_disposition(1, 422) == OCD_ADDRESS_RETRY);    /* central could not check it */
    CHECK(ocd_address_report_disposition(1, 429) == OCD_ADDRESS_RETRY);
    CHECK(ocd_address_report_disposition(1, 500) == OCD_ADDRESS_RETRY);
    CHECK(ocd_address_report_disposition(1, 503) == OCD_ADDRESS_RETRY);
    static const int REFUSED[] = { 400, 401, 403, 404, 409 };
    for (size_t i = 0; i < sizeof REFUSED / sizeof REFUSED[0]; i++)
        CHECK(ocd_address_report_disposition(1, REFUSED[i]) == OCD_ADDRESS_REFUSED);
}

static void test_recorded(void) {
    char a[300];
    CHECK(ocd_address_report_recorded("{\"address\":\"203.0.113.7\"}", a, sizeof a) == 0 &&
          strcmp(a, "203.0.113.7") == 0);
    CHECK(ocd_address_report_recorded("{\"ok\":true,\"address\":\"chat.acme.example\"}", a, sizeof a) == 0 &&
          strcmp(a, "chat.acme.example") == 0);
    /* No address in the reply: the log says "the address this server is reached at". */
    CHECK(ocd_address_report_recorded("", a, sizeof a) != 0);
    CHECK(ocd_address_report_recorded("{}", a, sizeof a) != 0);
    CHECK(ocd_address_report_recorded("{\"address\":7}", a, sizeof a) != 0);
    /* What is logged is printable: a reply cannot write control bytes into the log. */
    CHECK(ocd_address_report_recorded("{\"address\":\"a\\nb\"}", a, sizeof a) != 0);
    CHECK(ocd_address_report_recorded("{\"address\":\"203.0.113.7\"}", a, 5) != 0);
}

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

/* Milliseconds for seconds: retries from 5 ms doubling to 20, a ten-second
 * round, and a round every 100 ms. */
static const ocd_address_report_timing FAST_T = { 5, 20, 10000, 100 };

/* When each request was made, in ms from the first, and how many rounds the
 * hook saw. */
static uint64_t g_at[FAKE_HTTP_MAX];
static int g_rounds;

static void count_round(void *ctx) { (void)ctx; g_rounds++; }

/* Report `body` against central answering `statuses` in turn (a 200 with the
 * address it recorded), driven on this thread on the held clock, each step
 * when the report said the next thing is due, until nothing is left or `steps`
 * steps are done. Returns how many requests central saw; `*next` is when the
 * report would act next, in ms from the first request, or UINT64_MAX. */
static int run_report(fake_http *f, const int *statuses, int n, const char *body, const char *pk,
                      const char *aud, const ocd_address_report_timing *t, int hook, int steps,
                      uint64_t *next) {
    static const char REPLY[] = "{\"address\":\"203.0.113.7\"}";
    fake_http_answer a[FAKE_HTTP_MAX];
    for (int i = 0; i < n && i < FAKE_HTTP_MAX; i++)
        a[i] = (fake_http_answer){ statuses[i], NULL, statuses[i] == 200 ? REPLY : NULL };
    fake_http_install(f, a, n, (fake_http_answer){ 200, NULL, REPLY });
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    g_rounds = 0;
    /* The enrollment URL's path is not where the report goes: its origin is. */
    ocd_address_report *r = ocd_address_report_new("https://central.example/v1/workspace/machine/enroll/claim",
                                                  aud, pk, body, t, hook ? count_round : NULL, NULL);
    CHECK(r != NULL);
    uint64_t start = ocs_clock_mono_ms(), now = start, due = start;
    for (int k = 0; k < steps && due != UINT64_MAX; k++) {
        if (due > now) { ocs_clock_advance(due - now); now = due; }
        int seen = f->seen;
        due = ocd_address_report_step(r, now);
        if (f->seen > seen && seen < FAKE_HTTP_MAX) g_at[seen] = now - start;
    }
    *next = due == UINT64_MAX ? UINT64_MAX : due - start;
    ocd_address_report_stop(r);
    ocs_clock_release();
    fake_http_remove();
    return f->seen;
}

static void test_report(void) {
    char pk[1024], aud[128];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    fake_http *f = calloc(1, sizeof *f);
    CHECK(f != NULL);
    if (!f) return;
    uint64_t next = 0;

    /* No name: {} as it is. No answer, then 422, 429 and 503 are each tried
     * again, the pause doubling from 5 ms to 20; the 200 ends the round; the
     * next round, 100 ms on, is refused, and nothing follows the refusal.
     * Every request is the same body, signed. */
    {
        static const int S[] = { 0, 422, 429, 503, 200, 403 };
        CHECK(run_report(f, S, 6, "{}", pk, aud, &FAST_T, 0, 16, &next) == 6);
        CHECK(next == UINT64_MAX);
        CHECK(g_at[0] == 0 && g_at[1] == 5 && g_at[2] == 15 && g_at[3] == 35 && g_at[4] == 55);
        CHECK(g_at[5] == 155);
        for (int i = 0; i < 6 && i < f->seen; i++) {
            CHECK(strcmp(f->path[i], OCD_ADDRESS_REPORT_PATH) == 0);
            CHECK(strcmp(f->aud[i], aud) == 0);
            CHECK(strcmp(f->body[i], "{}") == 0);
            CHECK(strcmp(f->ver[i], "2") == 0);
            CHECK(signature_holds(pk, f->path[i], aud, f->ts[i], f->body[i], f->sig[i]));
        }
        CHECK(!signature_holds(pk, f->path[0], aud, f->ts[0], "{\"address\":\"x.example\"}", f->sig[0]));
    }

    /* A name: its body as built, and recorded rounds repeating until a refusal. */
    {
        static const int S[] = { 200, 200, 404 };
        CHECK(run_report(f, S, 3, "{\"address\":\"chat.acme.example\"}", pk, aud, &FAST_T, 0, 16, &next) == 3);
        CHECK(next == UINT64_MAX && g_at[1] == 100 && g_at[2] == 200);
        for (int i = 0; i < 3 && i < f->seen; i++)
            CHECK(strcmp(f->body[i], "{\"address\":\"chat.acme.example\"}") == 0);
    }

    /* A refusal at once is the only request. */
    {
        static const int S[] = { 400 };
        CHECK(run_report(f, S, 1, "{}", pk, aud, &FAST_T, 0, 16, &next) == 1);
        CHECK(next == UINT64_MAX);
    }

    /* With a round hook, the rounds go on after a refusal for the hook alone,
     * a round apart, with no request. */
    {
        static const int S[] = { 403 };
        CHECK(run_report(f, S, 1, "{}", pk, aud, &FAST_T, 1, 3, &next) == 1);
        CHECK(g_rounds == 3 && next == 300);
    }

    /* Production's pace: one recorded round, then the next two hours on. */
    {
        CHECK(run_report(f, NULL, 0, "{}", pk, aud, NULL, 0, 1, &next) == 1);
        CHECK(next == OCD_ADDRESS_REPEAT_SECS * 1000ull);
    }

    /* Nothing to report with: no report, never a crash. */
    CHECK(ocd_address_report_new(NULL, aud, pk, "{}", NULL, NULL, NULL) == NULL);
    CHECK(ocd_address_report_new("https://central.example", aud, pk, NULL, NULL, NULL, NULL) == NULL);
    ocd_address_report_stop(NULL);
    free(f);
}

int run_address_report_tests(void) {
    printf("test_address_report: what each answer means, the address read from central's "
           "reply, and the report against a stand-in central ({} and a name as sent, signed, "
           "retried on no answer, 422, 429 and 5xx, ended by a refusal, repeated after a "
           "recorded round, the round hook after each round and after a refusal)\n");
    test_disposition();
    test_recorded();
    test_report();
    return failures;
}
