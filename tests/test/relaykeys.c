/* The relay's published keys (relaykeys.h): what a JWKS yields, and the worker
 * that reads it from the relay and hands it to the writer. */

#include "check.h"
#include "testenv.h"
#include "issuer.h"
#include "ocd/dbwriter.h"
#include "ocd/relaykeys.h"
#include "ocs/clock.h"
#include "fakehttp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void test_relaykeys_all(void) {
    oc_issuer a, b;
    CHECK(oc_issuer_init(&a, "oc-rk-a") == 0 && oc_issuer_init(&b, "oc-rk-b") == 0);
    char ja[400], jb[400], doc[4096], pem[4096];
    CHECK(ocd_jwk_p256(&a.key, ja, sizeof ja) > 0 && ocd_jwk_p256(&b.key, jb, sizeof jb) > 0);

    /* Two keys: both, as PEM the verifier reads, the pinned key's text among them. */
    snprintf(doc, sizeof doc, "{\"keys\":[%s,%s]}", ja, jb);
    CHECK(ocd_relaykeys_pem(doc, strlen(doc), pem, sizeof pem) == 2);
    CHECK(strstr(pem, a.pem) != NULL && strstr(pem, b.pem) != NULL);

    /* What is not an ES256 signing key on P-256 is passed over: another curve,
     * another type, a key for encryption, another algorithm, a point off the
     * curve. "use":"sig" and "alg":"ES256" are fine; so is their absence. */
    {
        char x[64] = "", y[64] = "";
        const char *px = strstr(ja, "\"x\":\""), *py = strstr(ja, "\"y\":\"");
        CHECK(px && py);
        if (px && py) {
            sscanf(px + 5, "%63[^\"]", x);
            sscanf(py + 5, "%63[^\"]", y);
        }
        char bad_y[64];
        snprintf(bad_y, sizeof bad_y, "%s", y);
        bad_y[5] = bad_y[5] == 'A' ? 'B' : 'A';
        snprintf(doc, sizeof doc,
                 "{\"keys\":["
                 "{\"kty\":\"EC\",\"crv\":\"P-384\",\"x\":\"%s\",\"y\":\"%s\"},"
                 "{\"kty\":\"RSA\",\"n\":\"AQAB\",\"e\":\"AQAB\"},"
                 "{\"kty\":\"EC\",\"crv\":\"P-256\",\"use\":\"enc\",\"x\":\"%s\",\"y\":\"%s\"},"
                 "{\"kty\":\"EC\",\"crv\":\"P-256\",\"alg\":\"ES384\",\"x\":\"%s\",\"y\":\"%s\"},"
                 "{\"kty\":\"EC\",\"crv\":\"P-256\",\"x\":\"%s\",\"y\":\"%s\"},"
                 "{\"kty\":\"EC\",\"crv\":\"P-256\",\"use\":\"sig\",\"alg\":\"ES256\",\"kid\":\"k\",\"x\":\"%s\",\"y\":\"%s\"}"
                 "]}", x, y, x, y, x, y, x, bad_y, x, y);
        CHECK(ocd_relaykeys_pem(doc, strlen(doc), pem, sizeof pem) == 1);
        CHECK(strcmp(pem, a.pem) == 0 || strncmp(pem, a.pem, strlen(pem)) == 0);
    }

    /* None at all is zero keys; what is not a key set is -1; nothing is cut short. */
    CHECK(ocd_relaykeys_pem("{\"keys\":[]}", 11, pem, sizeof pem) == 0);
    CHECK(ocd_relaykeys_pem("{\"keys\":{}}", 11, pem, sizeof pem) == -1);
    CHECK(ocd_relaykeys_pem("{\"nokeys\":[]}", 13, pem, sizeof pem) == -1);
    CHECK(ocd_relaykeys_pem("not json", 8, pem, sizeof pem) == -1);
    snprintf(doc, sizeof doc, "{\"keys\":[%s,%s]}", ja, jb);
    CHECK(ocd_relaykeys_pem(doc, strlen(doc), pem, 250) == -1 && pem[0] == '\0');
    /* At most OCD_RELAYKEYS_MAX from one document. */
    {
        size_t o = (size_t)snprintf(doc, sizeof doc, "{\"keys\":[");
        for (int i = 0; i < OCD_RELAYKEYS_MAX + 2; i++)
            o += (size_t)snprintf(doc + o, sizeof doc - o, "%s%s", i ? "," : "", ja);
        snprintf(doc + o, sizeof doc - o, "]}");
        CHECK(ocd_relaykeys_pem(doc, strlen(doc), pem, sizeof pem) == OCD_RELAYKEYS_MAX);
    }

    /* The worker, driven on this thread on the held clock: the relay down at
     * first -- asked again a minute on, and not before -- then answering, and
     * then asked again a day on. */
    static fake_http f;
    char keys[600];
    snprintf(keys, sizeof keys, "{\"keys\":[%s]}", jb);
    const fake_http_answer down = { 503, NULL, NULL };
    fake_http_install(&f, &down, 1, (fake_http_answer){ 200, "Content-Type: application/json\r\n", keys });

    char dir[512], path[700];
    CHECK(oc_test_mkdtemp("relaykeys", dir, sizeof dir) == 0);
    oc_test_path(path, sizeof path, dir, "relaykeys.db");
    ocd_dbwriter *w = ocd_dbwriter_seam_start_inline(path);
    if (w) ocd_dbwriter_seam_set_pw_mem(w, 2048);   /* a cheap Argon2id for tests */
    CHECK(w != NULL);
    CHECK(ocd_dbwriter_configure_oidc(w, "https://auth.openchime.io", "acme.example", a.pem, "") == 0);
    const char *url = "https://relay.example/v1/workspace/oidc/jwks";
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    ocd_relaykeys *rk = ocd_relaykeys_new(url, w);
    CHECK(rk != NULL);
    uint64_t now = ocs_clock_wall_ms();
    uint64_t due = ocd_relaykeys_step(rk, now);
    CHECK(f.seen == 1 && !ocd_relaykeys_fetched(rk));
    CHECK(strcmp(f.method[0], "GET") == 0 && strcmp(f.path[0], "/v1/workspace/oidc/jwks") == 0);
    CHECK(due == now + 60 * 1000ull);
    CHECK(ocd_relaykeys_step(rk, due - 1) == due && f.seen == 1);

    /* Answering: the writer has the published key. */
    ocs_clock_advance(due - now);
    now = due;
    due = ocd_relaykeys_step(rk, now);
    CHECK(ocd_relaykeys_fetched(rk) && f.seen == 2);
    CHECK(due == now + 24ull * 60 * 60 * 1000);
    ocd_relaykeys_stop(rk);
    ocs_clock_release();
    fake_http_remove();
    /* A URL too long to hold is refused at start, not cut. */
    {
        char longu[700];
        memset(longu, 'a', sizeof longu - 1); longu[sizeof longu - 1] = '\0';
        CHECK(ocd_relaykeys_start(longu, w) == NULL);
    }

    ocd_dbwriter_stop(w);
    unlink(path);
    oc_issuer_free(&a); oc_issuer_free(&b);
    oc_test_rmtree(dir);
}

int run_relaykeys_tests(void) {
    printf("test_relaykeys: P-256 signing keys from a JWKS, the rest passed over; fetched into the writer\n");
    test_relaykeys_all();
    return failures;
}
