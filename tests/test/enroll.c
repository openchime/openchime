/* ARCH-84 enrollment client: keypair + audience generation, the "oce1."
 * enrollment code format (matching central's parser), the proof-of-
 * possession signature (verified with the public key — the exact check central
 * runs), and the persistence round-trip. */

#include "check.h"
#include "ocd/enroll.h"
#include "ocd/dbwriter.h"
#include "ocd/jwt.h"   /* ocd_base64url_decode */
#include "fakehttp.h"

#include <mbedtls/base64.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Extract the value of a flat "key":"..." pair from JSON. */
static int json_extract(const char *json, const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    const char *e = strchr(p, '"');
    if (!e) return 0;
    size_t len = (size_t)(e - p);
    if (len >= cap) len = cap - 1;
    memcpy(out, p, len);
    out[len] = '\0';
    return 1;
}

/* The random source the key tests draw from, seeded by run_enroll_tests. */
static mbedtls_entropy_context  g_ent;
static mbedtls_ctr_drbg_context g_rng;

static void test_generate(void) {
    mbedtls_ctr_drbg_context *rng = &g_rng;
    char pk1[1024], aud1[128], pk2[1024], aud2[128];
    CHECK(ocd_enroll_generate(pk1, sizeof pk1, aud1, sizeof aud1) == 0);
    CHECK(ocd_enroll_generate(pk2, sizeof pk2, aud2, sizeof aud2) == 0);
    CHECK(strncmp(aud1, "ws_", 3) == 0);
    CHECK(strlen(aud1) > 10);
    CHECK(strcmp(aud1, aud2) != 0);   /* opaque + unique per generate */

    mbedtls_pk_context k;
    mbedtls_pk_init(&k);
    CHECK(mbedtls_pk_parse_key(&k, (const unsigned char *)pk1, strlen(pk1) + 1,
                               NULL, 0, mbedtls_ctr_drbg_random, rng) == 0);
    CHECK(mbedtls_pk_get_type(&k) == MBEDTLS_PK_ECKEY);
    CHECK(mbedtls_pk_get_bitlen(&k) == 256);
    mbedtls_pk_free(&k);
}

static void test_code_and_signature(void) {
    char pk[1024], aud[128], code[2048];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    CHECK(ocd_enroll_build_code(pk, aud, code, sizeof code) == 0);
    CHECK(strncmp(code, "oce1.", 5) == 0);

    /* Decode the base64url payload back to JSON (as central's parser does). */
    uint8_t json[1024];
    long jn = ocd_base64url_decode(code + 5, strlen(code + 5), json, sizeof json - 1);
    CHECK(jn > 0);
    if (jn <= 0) return;
    json[jn] = '\0';

    char aud_in[128], pk_b64[512];
    CHECK(json_extract((const char *)json, "aud", aud_in, sizeof aud_in));
    CHECK(strcmp(aud_in, aud) == 0);
    CHECK(json_extract((const char *)json, "pk", pk_b64, sizeof pk_b64));

    /* pk is standard-base64 SPKI DER → re-parses as an EC P-256 public key. */
    uint8_t der[256];
    size_t derlen = 0;
    CHECK(mbedtls_base64_decode(der, sizeof der, &derlen,
                                (const unsigned char *)pk_b64, strlen(pk_b64)) == 0);
    mbedtls_pk_context pub;
    mbedtls_pk_init(&pub);
    CHECK(mbedtls_pk_parse_public_key(&pub, der, derlen) == 0);
    CHECK(mbedtls_pk_get_type(&pub) == MBEDTLS_PK_ECKEY);
    CHECK(mbedtls_pk_get_bitlen(&pub) == 256);

    /* Sign a nonce and verify with the public key — the exact central check. */
    const char *nonce = "test-nonce-xyz";
    char sig_b64[256];
    CHECK(ocd_enroll_sign_proof(pk, aud, nonce, sig_b64, sizeof sig_b64) == 0);
    uint8_t sig[128];
    size_t siglen = 0;
    CHECK(mbedtls_base64_decode(sig, sizeof sig, &siglen,
                                (const unsigned char *)sig_b64, strlen(sig_b64)) == 0);

    char msg[512];
    int mn = snprintf(msg, sizeof msg, "openchime-enroll-v1|%s|%s", aud, nonce);
    uint8_t hash[32];
    mbedtls_sha256((const unsigned char *)msg, (size_t)mn, hash, 0);
    CHECK(mbedtls_pk_verify(&pub, MBEDTLS_MD_SHA256, hash, sizeof hash, sig, siglen) == 0);

    /* A different nonce must not verify against the same signature. */
    char msg2[512];
    int mn2 = snprintf(msg2, sizeof msg2, "openchime-enroll-v1|%s|%s", aud, "other-nonce");
    uint8_t hash2[32];
    mbedtls_sha256((const unsigned char *)msg2, (size_t)mn2, hash2, 0);
    CHECK(mbedtls_pk_verify(&pub, MBEDTLS_MD_SHA256, hash2, sizeof hash2, sig, siglen) != 0);

    mbedtls_pk_free(&pub);
}

/* The address proof (AUTH.md §3.6): central's nonce, signed under the address
 * proof's own prefix and checked the way central checks it; a signature made for
 * the enrollment handshake does not pass for it, nor the other way round. */
static int verify_line(mbedtls_pk_context *key, const char *prefix, const char *aud,
                       const char *nonce, const char *sig_b64) {
    uint8_t sig[128];
    size_t siglen = 0;
    if (mbedtls_base64_decode(sig, sizeof sig, &siglen, (const unsigned char *)sig_b64, strlen(sig_b64)) != 0)
        return 0;
    char msg[512];
    int mn = snprintf(msg, sizeof msg, "%s|%s|%s", prefix, aud, nonce);
    uint8_t hash[32];
    mbedtls_sha256((const unsigned char *)msg, (size_t)mn, hash, 0);
    return mbedtls_pk_verify(key, MBEDTLS_MD_SHA256, hash, sizeof hash, sig, siglen) == 0;
}

static void test_address_proof(void) {
    mbedtls_ctr_drbg_context *rng = &g_rng;
    char pk[1024], aud[128];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    mbedtls_pk_context key;
    mbedtls_pk_init(&key);
    CHECK(mbedtls_pk_parse_key(&key, (const unsigned char *)pk, strlen(pk) + 1, NULL, 0,
                               mbedtls_ctr_drbg_random, rng) == 0);

    const char *nonce = "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8";
    CHECK(ocd_enroll_nonce_ok(nonce, strlen(nonce)));
    char sig[256];
    CHECK(ocd_enroll_sign_address_proof(pk, aud, nonce, sig, sizeof sig) == 0);
    CHECK(verify_line(&key, "openchime-address-proof-v1", aud, nonce, sig));
    CHECK(!verify_line(&key, "openchime-address-proof-v1", aud, "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh9", sig));
    CHECK(!verify_line(&key, "openchime-enroll-v1", aud, nonce, sig));

    char esig[256];
    CHECK(ocd_enroll_sign_proof(pk, aud, nonce, esig, sizeof esig) == 0);
    CHECK(!verify_line(&key, "openchime-address-proof-v1", aud, nonce, esig));
    mbedtls_pk_free(&key);
}

/* What central is sent: a nonce of the one shape it makes, and the address as a
 * DNS name with its port unless that is 443. */
static void test_address_and_nonce(void) {
    CHECK(!ocd_enroll_nonce_ok("short", 5));
    CHECK(!ocd_enroll_nonce_ok("AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8=", 44));
    CHECK(!ocd_enroll_nonce_ok("AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdH+8", 43));

    /* The address report's body (AUTH.md §3.6), byte for byte: a name, a name
     * on another port, the managed address over the TLS names, an empty managed
     * address falling back to them, and no name at all, which reports {} --
     * with no port, whatever the daemon's own. */
    char a[300];
    CHECK(ocd_enroll_address_body(NULL, "Chat.Acme.Example,other.example", 443, a, sizeof a) == 0 &&
          strcmp(a, "{\"address\":\"chat.acme.example\"}") == 0);
    CHECK(ocd_enroll_address_body(NULL, "chat.acme.example", 8443, a, sizeof a) == 0 &&
          strcmp(a, "{\"address\":\"chat.acme.example:8443\"}") == 0);
    CHECK(ocd_enroll_address_body("moved.acme.example", "chat.acme.example", 443, a, sizeof a) == 0 &&
          strcmp(a, "{\"address\":\"moved.acme.example\"}") == 0);
    CHECK(ocd_enroll_address_body("", "chat.acme.example", 443, a, sizeof a) == 0 &&
          strcmp(a, "{\"address\":\"chat.acme.example\"}") == 0);
    CHECK(ocd_enroll_address_body(NULL, NULL, 443, a, sizeof a) == 0 && strcmp(a, "{}") == 0);
    CHECK(ocd_enroll_address_body(NULL, NULL, 8443, a, sizeof a) == 0 && strcmp(a, "{}") == 0);
    CHECK(ocd_enroll_address_body("", "", 8443, a, sizeof a) == 0 && strcmp(a, "{}") == 0);
    /* A name that is set but unusable reports nothing, and so does a buffer too small. */
    CHECK(ocd_enroll_address_body(NULL, "localhost", 443, a, sizeof a) != 0);
    CHECK(ocd_enroll_address_body(NULL, "-bad.example", 443, a, sizeof a) != 0);
    CHECK(ocd_enroll_address_body(NULL, "bad_name.example", 443, a, sizeof a) != 0);
    CHECK(ocd_enroll_address_body(NULL, "chat.acme.example", 443, a, 20) != 0);
    CHECK(ocd_enroll_address_body(NULL, NULL, 443, a, 2) != 0);
}

/* A managed box's claim (AUTH.md §8.7): the signature covers the audience and the
 * hashes of the ticket and of the public key — checked here the way central does. */
static void test_claim_signature(void) {
    char pk[1024], aud[128];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);

    uint8_t ticket[32];
    memset(ticket, 7, sizeof ticket);
    char ticket64[64];
    size_t tl = 0;
    CHECK(mbedtls_base64_encode((unsigned char *)ticket64, sizeof ticket64, &tl, ticket, sizeof ticket) == 0);
    for (size_t i = 0; i < tl; i++) {            /* standard -> url alphabet, unpadded */
        if (ticket64[i] == '+') ticket64[i] = '-';
        else if (ticket64[i] == '/') ticket64[i] = '_';
        else if (ticket64[i] == '=') { ticket64[i] = '\0'; break; }
    }

    char pub_b64[512], sig_b64[256];
    CHECK(ocd_enroll_sign_claim(pk, aud, ticket64, pub_b64, sizeof pub_b64, sig_b64, sizeof sig_b64) == 0);

    uint8_t der[256], sig[128];
    size_t derlen = 0, siglen = 0;
    CHECK(mbedtls_base64_decode(der, sizeof der, &derlen, (const unsigned char *)pub_b64, strlen(pub_b64)) == 0);
    CHECK(mbedtls_base64_decode(sig, sizeof sig, &siglen, (const unsigned char *)sig_b64, strlen(sig_b64)) == 0);
    mbedtls_pk_context pub;
    mbedtls_pk_init(&pub);
    CHECK(mbedtls_pk_parse_public_key(&pub, der, derlen) == 0);
    CHECK(mbedtls_pk_get_bitlen(&pub) == 256);

    /* The message, built independently: SHA-256 of the raw ticket and of the DER. */
    uint8_t th[32], kh[32];
    mbedtls_sha256(ticket, sizeof ticket, th, 0);
    mbedtls_sha256(der, derlen, kh, 0);
    char th64[64], kh64[64];
    size_t n = 0;
    mbedtls_base64_encode((unsigned char *)th64, sizeof th64, &n, th, sizeof th);
    mbedtls_base64_encode((unsigned char *)kh64, sizeof kh64, &n, kh, sizeof kh);
    for (char *p = th64; *p; p++) { if (*p == '+') *p = '-'; else if (*p == '/') *p = '_'; else if (*p == '=') { *p = '\0'; break; } }
    for (char *p = kh64; *p; p++) { if (*p == '+') *p = '-'; else if (*p == '/') *p = '_'; else if (*p == '=') { *p = '\0'; break; } }
    char msg[512];
    int mn = snprintf(msg, sizeof msg, "openchime-claim-v1|%s|%s|%s", aud, th64, kh64);
    uint8_t hash[32];
    mbedtls_sha256((const unsigned char *)msg, (size_t)mn, hash, 0);
    CHECK(mbedtls_pk_verify(&pub, MBEDTLS_MD_SHA256, hash, sizeof hash, sig, siglen) == 0);

    /* Another audience, or another ticket, is another message. */
    mn = snprintf(msg, sizeof msg, "openchime-claim-v1|%s|%s|%s", "ws_someone_else", th64, kh64);
    mbedtls_sha256((const unsigned char *)msg, (size_t)mn, hash, 0);
    CHECK(mbedtls_pk_verify(&pub, MBEDTLS_MD_SHA256, hash, sizeof hash, sig, siglen) != 0);
    mbedtls_pk_free(&pub);

    /* A ticket that is not base64url is refused rather than signed. */
    CHECK(ocd_enroll_sign_claim(pk, aud, "not base64!", pub_b64, sizeof pub_b64, sig_b64, sizeof sig_b64) != 0);
    CHECK(ocd_enroll_sign_claim(pk, aud, "", pub_b64, sizeof pub_b64, sig_b64, sizeof sig_b64) != 0);
}

/* ---- central's answers, for what the claim does with each -------------------- */

/* Claim against central answering `status`, through the outgoing-request hook;
 * `f` holds what was asked. */
static ocd_enroll_result claim_at(int status, fake_http *f, const char *pk, const char *aud, const char *url) {
    const fake_http_answer a = { status, "Content-Type: application/json\r\n", "{}" };
    fake_http_install(f, &a, 1, a);
    ocd_enroll_result r = ocd_enroll_claim(url, aud, pk, "BwcHBwcHBwcHBwcHBwcHBwcHBwcHBwcHBwcHBwcHBwc");
    fake_http_remove();
    return r;
}

static ocd_enroll_result claim_against(int status, fake_http *f, const char *pk, const char *aud) {
    return claim_at(status, f, pk, aud, "https://central.example");
}

static void test_claim_answers(void) {
    char pk[1024], aud[128];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    static fake_http c;

    CHECK(claim_against(200, &c, pk, aud) == OCD_ENROLL_ACTIVE);
    CHECK(strstr(c.head[0], "POST /v1/workspace/machine/enroll/claim ") == c.head[0]);   /* contract: central's HTTP route */
    CHECK(strstr(c.body[0], "\"audienceId\":\"ws_") != NULL);
    CHECK(strstr(c.body[0], "\"ticket\":\"BwcHBwcH") != NULL);
    CHECK(strstr(c.body[0], "\"publicKey\":\"") != NULL && strstr(c.body[0], "\"signature\":\"") != NULL);

    CHECK(claim_against(404, &c, pk, aud) == OCD_ENROLL_FAILED);    /* refused: do not retry */
    CHECK(claim_against(400, &c, pk, aud) == OCD_ENROLL_FAILED);
    CHECK(claim_against(429, &c, pk, aud) == OCD_ENROLL_PENDING);   /* busy: try again */
    CHECK(claim_against(503, &c, pk, aud) == OCD_ENROLL_PENDING);
    /* Central at an IPv6 address, bracketed in its URL: asked with a bracketed
     * Host header. */
    CHECK(claim_at(200, &c, pk, aud, "https://[2001:db8::7]:8443") == OCD_ENROLL_ACTIVE);
    CHECK(strstr(c.head[0], "Host: [2001:db8::7]:8443\r\n") != NULL);   /* contract: HTTP's Host header */
    /* Nobody there at all. */
    CHECK(claim_against(0, &c, pk, aud) == OCD_ENROLL_PENDING);
}

static void test_persistence(void) {
    ocd_dbwriter *w = ocd_dbwriter_seam_start_inline(":memory:");
    if (w) ocd_dbwriter_seam_set_pw_mem(w, 2048);   /* a cheap Argon2id for tests */
    CHECK(w != NULL);
    if (!w) return;

    char pk[1024], aud[128];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    CHECK(ocd_dbwriter_store_enrollment(w, pk, aud, 0) == 1);

    char *lpk = NULL, *laud = NULL;
    int active = 99;
    CHECK(ocd_dbwriter_load_enrollment(w, &lpk, &laud, &active) == 1);
    CHECK(lpk && strcmp(lpk, pk) == 0);
    CHECK(laud && strcmp(laud, aud) == 0);
    CHECK(active == 0);
    free(lpk); free(laud);

    /* Activation flips the state. */
    CHECK(ocd_dbwriter_store_enrollment(w, pk, aud, 1) == 1);
    lpk = NULL; laud = NULL; active = 99;
    CHECK(ocd_dbwriter_load_enrollment(w, &lpk, &laud, &active) == 1);
    CHECK(active == 1);
    free(lpk); free(laud);

    ocd_dbwriter_stop(w);
}

/* Plain http to anything but loopback is refused before a request is made:
 * the claim and the activation would otherwise cross the network in the clear.
 * 127.0.0.2 reaches this host but is not one of the loopback names. The hook
 * sees every request the client would send, and sees none. */
static void test_plain_http_refused(void) {
    static fake_http f;
    fake_http_install(&f, NULL, 0, (fake_http_answer){ 200, NULL, "{}" });
    char pk[1024], aud[128];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    CHECK(ocd_enroll_activate("http://127.0.0.2:8080", aud, pk) == OCD_ENROLL_FAILED);
    CHECK(ocd_enroll_claim("http://127.0.0.2:8080", aud, pk, "AAAA") == OCD_ENROLL_FAILED);
    CHECK(f.seen == 0);                                  /* nothing was sent */
    /* The control: the same claim over https is asked. */
    CHECK(ocd_enroll_claim("https://127.0.0.2:8080", aud, pk, "AAAA") == OCD_ENROLL_ACTIVE);
    CHECK(f.seen == 1);
    fake_http_remove();
}

int run_enroll_tests(void) {
    printf("test_enroll: keygen + opaque audience, oce1 code format + SPKI key, "
           "proof-signature verify, persistence round-trip\n");

    mbedtls_entropy_init(&g_ent);
    mbedtls_ctr_drbg_init(&g_rng);
    mbedtls_ctr_drbg_seed(&g_rng, mbedtls_entropy_func, &g_ent, (const unsigned char *)"test-enroll", 11);

    test_generate();
    test_code_and_signature();
    test_claim_signature();
    test_address_proof();
    test_address_and_nonce();
    test_plain_http_refused();
    test_claim_answers();
    test_persistence();

    mbedtls_ctr_drbg_free(&g_rng);
    mbedtls_entropy_free(&g_ent);
    return failures;
}
