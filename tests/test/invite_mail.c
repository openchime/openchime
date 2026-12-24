/* An invitation's mail through central (email.h, ARCH-85, REQ-280): the exact
 * body, where it is sent, and that it is signed as push is. The outbox it waits
 * in, and its retries, are test_email's. */

#include "check.h"
#include "ocd/email.h"
#include "ocd/enroll.h"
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

static void test_report(void) {
    char pk[1024], aud[128], why[160];
    /* contract: central's body for an invitation */
    static const char WANT[] = "{\"inviteId\":\"a1b2c3d4e5f60718293a4b5c6d7e8f90\",\"email\":\"lee@partner.example\",\"expiresAt\":1760000000}";
    ocd_email_msg m = { OCD_EMAIL_INVITE, "a1b2c3d4e5f60718293a4b5c6d7e8f90", "lee@partner.example", "\"expiresAt\":1760000000" };
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    /* The enrollment URL's path is not where the report goes: its origin is. */
    ocd_email_central *c = ocd_email_central_open("https://central.example/v1/workspace/machine/enroll/claim", aud, pk);
    fake_http *f = calloc(1, sizeof *f);
    CHECK(c && f);
    if (!c || !f) return;
    static const fake_http_answer A[] = { { 503, NULL, NULL }, { 0, NULL, NULL }, { 202, NULL, NULL } };
    fake_http_install(f, A, 3, (fake_http_answer){ 400, NULL, NULL });
    CHECK(ocd_email_central_send(c, &m, why, sizeof why) == OCD_EMAIL_RETRY && ocd_email_central_send(c, &m, why, sizeof why) == OCD_EMAIL_RETRY);
    CHECK(ocd_email_central_send(c, &m, why, sizeof why) == OCD_EMAIL_SENT && ocd_email_central_send(c, &m, why, sizeof why) == OCD_EMAIL_REFUSED);
    CHECK(f->seen == 4);
    for (int i = 0; i < 4 && i < f->seen; i++) {
        CHECK(strcmp(f->path[i], "/v1/workspace/machine/invite/notify") == 0 && strcmp(f->aud[i], aud) == 0);
        CHECK(strcmp(f->body[i], WANT) == 0 && strcmp(f->ver[i], "2") == 0);
        CHECK(signature_holds(pk, f->path[i], aud, f->ts[i], f->body[i], f->sig[i]));
    }
    /* A signature is over the body and the endpoint it came with, not any other. */
    CHECK(!signature_holds(pk, f->path[0], aud, f->ts[0], "{\"inviteId\":\"x\"}", f->sig[0]));
    CHECK(!signature_holds(pk, "/v1/workspace/machine/push/notify", aud, f->ts[0], f->body[0], f->sig[0]));
    fake_http_remove();
    ocd_email_central_close(c);
    free(f);
}

int run_invite_mail_tests(void) {
    printf("test_invite_mail: an invitation's report to central, its body and signature the same on every try\n");
    test_report();
    return failures;
}
