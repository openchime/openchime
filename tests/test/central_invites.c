/* The invitations central queues (central_invites.h, ARCH-85): a take's answer
 * read, a report's exact body, the waits between takes, and the worker against a
 * stand-in for central -- what it takes, that each invitation is handed over to be
 * made, that the outcomes are reported signed, that a failed report is repeated
 * with the same ids, and that a take that fails is asked again after a wait. */
#include "check.h"
#include "ocd/central_invites.h"
#include "ocd/enroll.h"
#include "ocs/clock.h"
#include "fakehttp.h"
#include <mbedtls/base64.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char ID1[] = "0123456789abcdef0123456789abcdef";
static const char ID2[] = "fedcba9876543210fedcba9876543210";

static void test_parse(void) {
    char ids[4][OCD_CENTRAL_INVITES_ID_LEN + 1], addrs[4][OCD_CENTRAL_INVITES_ADDR];
    const char *body =
        "{\"invitations\":[{\"id\":\"0123456789abcdef0123456789abcdef\",\"address\":\"alex@example.com\"},"
        "{\"address\":\"sam@example.com\",\"id\":\"fedcba9876543210fedcba9876543210\",\"extra\":[1,{\"x\":2}]}]}";
    CHECK(ocd_central_invites_parse(body, strlen(body), ids, addrs, 4) == 2);
    CHECK(strcmp(ids[0], ID1) == 0 && strcmp(addrs[0], "alex@example.com") == 0);
    CHECK(strcmp(ids[1], ID2) == 0 && strcmp(addrs[1], "sam@example.com") == 0);

    /* None waiting is an answer too. */
    CHECK(ocd_central_invites_parse("{\"invitations\":[]}", 18, ids, addrs, 4) == 0);

    /* An entry with an id not central's shape, or no address, is skipped. */
    const char *odd = "{\"invitations\":[{\"id\":\"XYZ\",\"address\":\"a@b.example\"},"
                      "{\"id\":\"0123456789abcdef0123456789abcdef\",\"address\":\"\"},"
                      "{\"id\":\"fedcba9876543210fedcba9876543210\",\"address\":\"c@d.example\"}]}";
    CHECK(ocd_central_invites_parse(odd, strlen(odd), ids, addrs, 4) == 1);
    CHECK(strcmp(ids[0], ID2) == 0);

    /* At most `max`. */
    CHECK(ocd_central_invites_parse(body, strlen(body), ids, addrs, 1) == 1);

    /* Not the shape at all. */
    CHECK(ocd_central_invites_parse("[]", 2, ids, addrs, 4) == -1);
    CHECK(ocd_central_invites_parse("{\"other\":[]}", 12, ids, addrs, 4) == -1);
    CHECK(ocd_central_invites_parse("not json", 8, ids, addrs, 4) == -1);
}

static void test_report_body(void) {
    char out[512];
    const char *ids[] = { ID1, ID2 };
    const int made[] = { 1, 0 };
    const char *why[] = { "", "already a \"member\"" };
    CHECK(ocd_central_invites_report_body(ids, made, why, 2, out, sizeof out) == 0);
    /* contract: the report's wire shape, which central's report route reads */
    CHECK(strcmp(out, "{\"outcomes\":[{\"id\":\"0123456789abcdef0123456789abcdef\",\"made\":true,\"reason\":null},"
                      "{\"id\":\"fedcba9876543210fedcba9876543210\",\"made\":false,"
                      "\"reason\":\"already a \\\"member\\\"\"}]}") == 0);
    /* Too small a buffer is a failure, never a truncated body. */
    CHECK(ocd_central_invites_report_body(ids, made, why, 2, out, 60) == -1);
}

static void test_wait(void) {
    const ocd_central_invites_timing *t = &ocd_central_invites_production;
    /* Central's pace, when it names one; an hour when it does not. */
    CHECK(ocd_central_invites_wait_ms(1, 30, 0, t) == 30000u);
    CHECK(ocd_central_invites_wait_ms(1, 0, 0, t) == 3600u * 1000u);
    /* A minute after a failure, doubling, to a day. */
    CHECK(ocd_central_invites_wait_ms(0, 0, 1, t) == 60u * 1000u);
    CHECK(ocd_central_invites_wait_ms(0, 0, 2, t) == 120u * 1000u);
    CHECK(ocd_central_invites_wait_ms(0, 0, 3, t) == 240u * 1000u);
    CHECK(ocd_central_invites_wait_ms(0, 0, 40, t) == 24ull * 3600u * 1000u);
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

/* What the worker handed over to be made. */
typedef struct {
    pthread_mutex_t mu;
    int  n;
    char id[4][OCD_CENTRAL_INVITES_ID_LEN + 1];
    char address[4][OCD_CENTRAL_INVITES_ADDR];
} made_log;

static void record_make(void *ctx, const char *id, const char *address) {
    made_log *m = ctx;
    pthread_mutex_lock(&m->mu);
    if (m->n < 4) {
        snprintf(m->id[m->n], sizeof m->id[m->n], "%s", id);
        snprintf(m->address[m->n], sizeof m->address[m->n], "%s", address);
        m->n++;
    }
    pthread_mutex_unlock(&m->mu);
}

static int made_count(made_log *m) {
    pthread_mutex_lock(&m->mu);
    int n = m->n;
    pthread_mutex_unlock(&m->mu);
    return n;
}

/* The header central names its pace with. */
static const char RA30[] = "Retry-After: 30\r\n";

static const char TAKEN[] =
    "{\"invitations\":[{\"id\":\"0123456789abcdef0123456789abcdef\",\"address\":\"alex@example.com\"},"
    "{\"id\":\"fedcba9876543210fedcba9876543210\",\"address\":\"sam@example.com\"}]}";

/* What a case hands back once both invitations were handed over: nothing; ID1
 * made; or ID1 made and, once central has its report, ID2 refused -- one after
 * the other, so no case rests on how the worker happens to batch them. */
enum { OUT_NONE, OUT_ONE, OUT_TWO };

/* A worker against central answering `answers` in turn, `n` requests and no
 * more, driven on this thread on the held clock: each step is taken when the
 * worker said the next thing is due. Returns how many requests central saw;
 * `*next` is when the worker would ask next, in ms from the first take. */
static int run(fake_http *f, const fake_http_answer *answers, int n, made_log *m, int outcomes,
               const char *pk, const char *aud, uint64_t *next) {
    fake_http_install(f, answers, n, (fake_http_answer){ 204, NULL, NULL });
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    /* Waits short enough to read: a failed take or report is asked again in
     * 5 ms, doubling; with no Retry-After, a minute. */
    ocd_central_invites_timing t = { .idle_ms = 60000, .fail_min_ms = 5, .fail_max_ms = 40 };
    ocd_central_invites *ci = ocd_central_invites_new("https://central.example/v1/workspace/machine/enroll/claim",
                                                     aud, pk, record_make, m, &t);
    CHECK(ci != NULL);
    uint64_t start = ocs_clock_mono_ms(), now = start;
    uint64_t due = ocd_central_invites_step(ci, now);
    if (outcomes != OUT_NONE) {
        CHECK(made_count(m) == 2);
        ocd_central_invites_outcome(ci, ID1, 1, NULL);
        due = now;                /* an outcome is reported at once */
    }
    if (outcomes == OUT_TWO) {
        ocd_central_invites_step(ci, now);
        CHECK(f->seen >= 2);      /* ID1's report taken */
        ocd_central_invites_outcome(ci, ID2, 0, "already a member");
    }
    for (int k = 0; f->seen < n && k < 2 * FAKE_HTTP_MAX; k++) {
        if (due > now) { ocs_clock_advance(due - now); now = due; }
        due = ocd_central_invites_step(ci, now);
    }
    *next = due - start;
    ocd_central_invites_stop(ci);
    ocs_clock_release();
    fake_http_remove();
    return f->seen;
}

static int has_outcome(const char *body, const char *id, const char *rest) {
    char want[160];
    snprintf(want, sizeof want, "{\"id\":\"%s\",%s}", id, rest);
    return strstr(body, want) != NULL;
}

static void test_against_central(void) {
    char pk[1024], aud[128];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    fake_http *f = calloc(1, sizeof *f);
    made_log *m = calloc(1, sizeof *m);
    CHECK(f && m);
    if (!f || !m) { free(f); free(m); return; }
    pthread_mutex_init(&m->mu, NULL);
    uint64_t next = 0;

    /* Two waiting, then the pace central names: both handed over to be made, and
     * each outcome reported, signed, as it comes. (Several in one body:
     * test_report_body.) */
    {
        const fake_http_answer A[] = { { 200, RA30, TAKEN }, { 204, NULL, NULL }, { 204, NULL, NULL } };
        CHECK(run(f, A, 3, m, OUT_TWO, pk, aud, &next) == 3);
        CHECK(next == 30000);            /* the next take at the pace central named */
        CHECK(strcmp(m->id[0], ID1) == 0 && strcmp(m->address[0], "alex@example.com") == 0);
        CHECK(strcmp(m->id[1], ID2) == 0 && strcmp(m->address[1], "sam@example.com") == 0);
        CHECK(strcmp(f->path[0], "/v1/workspace/machine/invitations/take") == 0);
        CHECK(strcmp(f->path[1], "/v1/workspace/machine/invitations/report") == 0);
        CHECK(strcmp(f->path[2], "/v1/workspace/machine/invitations/report") == 0);
        for (int i = 0; i < 3; i++) {
            CHECK(strcmp(f->aud[i], aud) == 0);
            CHECK(signature_holds(pk, f->path[i], aud, f->ts[i], f->body[i], f->sig[i]));
        }
        CHECK(strcmp(f->body[0], "{}") == 0);
        CHECK(has_outcome(f->body[1], ID1, "\"made\":true,\"reason\":null"));
        CHECK(strstr(f->body[1], ID2) == NULL);
        CHECK(has_outcome(f->body[2], ID2, "\"made\":false,\"reason\":\"already a member\""));
        CHECK(strstr(f->body[2], ID1) == NULL);
    }

    /* A report central could not take is sent again, the same outcomes under the
     * same ids. */
    m->n = 0;
    {
        const fake_http_answer A[] = { { 200, RA30, TAKEN }, { 503, NULL, NULL }, { 204, NULL, NULL } };
        CHECK(run(f, A, 3, m, OUT_ONE, pk, aud, &next) == 3);
        CHECK(next == 30000);            /* the repeat 5 ms on; the take still at central's pace */
        CHECK(strcmp(f->path[1], "/v1/workspace/machine/invitations/report") == 0);
        CHECK(strcmp(f->path[2], "/v1/workspace/machine/invitations/report") == 0);
        CHECK(strcmp(f->body[1], f->body[2]) == 0);
        CHECK(has_outcome(f->body[2], ID1, "\"made\":true,\"reason\":null"));
    }

    /* A take that fails is asked again after a wait, and what it then gives is
     * handed over; with none waiting, nothing is. */
    m->n = 0;
    {
        const fake_http_answer A[] = { { 503, NULL, NULL }, { 0, NULL, NULL }, { 200, RA30, "{\"invitations\":[]}" } };
        CHECK(run(f, A, 3, m, OUT_NONE, pk, aud, &next) == 3);
        CHECK(next == 5 + 10 + 30000);   /* asked again at 5 ms, then 10 ms later */
        for (int i = 0; i < 3; i++)
            CHECK(strcmp(f->path[i], "/v1/workspace/machine/invitations/take") == 0);
        CHECK(made_count(m) == 0);
    }

    /* Without an enrollment there is nothing to ask with: no worker. */
    CHECK(ocd_central_invites_start(NULL, aud, pk, record_make, m) == NULL);
    CHECK(ocd_central_invites_start("http://127.0.0.1:1", aud, NULL, record_make, m) == NULL);
    /* An outcome for no worker, or a malformed id, is dropped quietly. */
    ocd_central_invites_outcome(NULL, ID1, 1, NULL);

    pthread_mutex_destroy(&m->mu);
    free(m);
    free(f);
}

int run_central_invites_tests(void) {
    printf("test_central_invites: a take's answer read, a report's exact body, the waits "
           "between takes, and the worker against a stand-in central (each invitation "
           "handed over, the outcomes reported signed, a failed report repeated with the "
           "same ids, a failed take asked again)\n");
    test_parse();
    test_report_body();
    test_wait();
    test_against_central();
    return failures;
}
