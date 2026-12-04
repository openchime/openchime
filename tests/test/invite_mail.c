/* The invitation mail report (invite_mail.h, ARCH-85, REQ-280): the exact body,
 * the reply policy, and the report itself against a stand-in for central --
 * where it is sent, that it is signed as push is, and that a retry repeats the
 * same inviteId while a refusal is final. */

#include "check.h"
#include "ocd/enroll.h"
#include "ocd/invite_mail.h"
#include "ocs/clock.h"
#include "fakehttp.h"

#include <mbedtls/base64.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_body(void) {
    char out[512];
    CHECK(ocd_invite_mail_build_body("0123456789abcdef0123456789abcdef", "lee@partner.example",
                                    1760000000ull, out, sizeof out) == 0);
    CHECK(strcmp(out, "{\"inviteId\":\"0123456789abcdef0123456789abcdef\","
                      "\"email\":\"lee@partner.example\",\"expiresAt\":1760000000}") == 0);
    /* An address is text from a person: what JSON needs escaping is escaped. */
    CHECK(ocd_invite_mail_build_body("0123456789abcdef0123456789abcdef", "a\"b\\c\x01@x.example",
                                    1, out, sizeof out) == 0);
    CHECK(strstr(out, "\"email\":\"a\\\"b\\\\c\\u0001@x.example\"") != NULL);
    /* Too small a buffer is a failure, never a truncated body. */
    CHECK(ocd_invite_mail_build_body("0123456789abcdef0123456789abcdef", "lee@partner.example",
                                    1, out, 40) == -1);
}

static void test_disposition(void) {
    CHECK(ocd_invite_mail_disposition(1, 200) == OCD_INVITE_MAIL_DONE);
    CHECK(ocd_invite_mail_disposition(1, 202) == OCD_INVITE_MAIL_DONE);
    CHECK(ocd_invite_mail_disposition(1, 204) == OCD_INVITE_MAIL_DONE);
    static const int FINAL[] = { 400, 401, 404, 409, 429 };
    for (size_t i = 0; i < sizeof FINAL / sizeof FINAL[0]; i++)
        CHECK(ocd_invite_mail_disposition(1, FINAL[i]) == OCD_INVITE_MAIL_FINAL);
    CHECK(ocd_invite_mail_disposition(1, 500) == OCD_INVITE_MAIL_RETRY);
    CHECK(ocd_invite_mail_disposition(1, 503) == OCD_INVITE_MAIL_RETRY);
    CHECK(ocd_invite_mail_disposition(0, 0) == OCD_INVITE_MAIL_RETRY);   /* no answer at all */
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

static const char ID[] = "a1b2c3d4e5f60718293a4b5c6d7e8f90";

/* One report against central answering `statuses` in turn, the emitter driven
 * on this thread on the held clock: each try is made when it is due and not a
 * moment before, the backoff doubling from 5 ms. Returns how many requests
 * central saw, with `f` holding them. */
static int run_report(fake_http *f, const int *statuses, int n, const char *pk, const char *aud) {
    fake_http_answer a[FAKE_HTTP_MAX];
    for (int i = 0; i < n && i < FAKE_HTTP_MAX; i++) a[i] = (fake_http_answer){ statuses[i], NULL, NULL };
    fake_http_install(f, a, n, (fake_http_answer){ 200, NULL, NULL });
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    /* The enrollment URL's path is not where the report goes: its origin is. */
    ocd_invite_mail *m = ocd_invite_mail_new("https://central.example/v1/workspace/machine/enroll/claim",
                                            aud, pk, 5);
    CHECK(m != NULL);
    ocd_invite_mail_report(m, ID, "lee@partner.example", 1760000000ull);
    uint64_t now = ocs_clock_mono_ms();
    uint64_t due = ocd_invite_mail_step(m, now);
    while (due != UINT64_MAX && f->seen < FAKE_HTTP_MAX) {
        CHECK(due == now + (5u << (f->seen - 1)));            /* the backoff, doubling */
        int seen = f->seen;
        CHECK(ocd_invite_mail_step(m, due - 1) == due && f->seen == seen);   /* not before */
        ocs_clock_advance(due - now);
        now = due;
        due = ocd_invite_mail_step(m, now);
    }
    ocd_invite_mail_stop(m);
    ocs_clock_release();
    fake_http_remove();
    return f->seen;
}

static void test_report(void) {
    char pk[1024], aud[128];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    char want[512];
    CHECK(ocd_invite_mail_build_body(ID, "lee@partner.example", 1760000000ull, want, sizeof want) == 0);
    fake_http *f = calloc(1, sizeof *f);
    CHECK(f != NULL);
    if (!f) return;

    /* Busy, then no answer, then accepted: three tries of one report, each the
     * same body -- the same inviteId -- each signed, and nothing after. */
    {
        static const int S[] = { 503, 0, 202 };
        CHECK(run_report(f, S, 3, pk, aud) == 3);
        for (int i = 0; i < 3 && i < f->seen; i++) {
            CHECK(strcmp(f->path[i], "/v1/workspace/machine/invite/notify") == 0);
            CHECK(strcmp(f->aud[i], aud) == 0);
            CHECK(strcmp(f->body[i], want) == 0);
            CHECK(strcmp(f->ver[i], "2") == 0);
            CHECK(signature_holds(pk, f->path[i], aud, f->ts[i], f->body[i], f->sig[i]));
        }
        /* A signature is over the body and the endpoint it came with, not any other. */
        CHECK(!signature_holds(pk, f->path[0], aud, f->ts[0], "{\"inviteId\":\"x\"}", f->sig[0]));
        CHECK(!signature_holds(pk, "/v1/workspace/machine/push/notify", aud, f->ts[0], f->body[0], f->sig[0]));
    }

    /* A refusal is final, whichever one: asked again, central says the same. */
    /* One refusal of each kind; every code's disposition is test_disposition's. */
    static const int REFUSALS[] = { 400, 429 };
    for (size_t i = 0; i < sizeof REFUSALS / sizeof REFUSALS[0]; i++)
        CHECK(run_report(f, &REFUSALS[i], 1, pk, aud) == 1);

    /* Central down for good: a bounded number of tries, then the report is let go. */
    {
        static const int S[] = { 500, 502, 503, 504, 500, 500, 500 };
        CHECK(run_report(f, S, 7, pk, aud) == OCD_INVITE_MAIL_ATTEMPTS);
    }

    /* Fire and forget: a missing piece is dropped quietly, never a crash. */
    ocd_invite_mail_report(NULL, ID, "lee@partner.example", 1);
    free(f);
}

int run_invite_mail_tests(void) {
    printf("test_invite_mail: the report's exact body, its reply policy, and the report "
           "against a stand-in central (origin, path, signing, the same inviteId on "
           "every retry, a 4xx final, bounded retries)\n");
    test_body();
    test_disposition();
    test_report();
    return failures;
}
