/* A website's token for its signed-in visitor, made the way a site's sign-in
 * makes one, for the widget's tests: an ES256 key of the test's own, the key
 * set that publishes it as "w1", and tokens it signs. */
#ifndef TEST_WIDGET_TOKEN_H
#define TEST_WIDGET_TOKEN_H
#include "ocd/jwt.h"

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/ecp.h>
#include <mbedtls/entropy.h>
#include <mbedtls/pk.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    mbedtls_entropy_context  ent;
    mbedtls_ctr_drbg_context rng;
    mbedtls_pk_context       key;
    char                     jwks[512];
} wt_signer;

/* A key made, and its key set in `s->jwks`. 0, or -1. */
static inline int wt_start(wt_signer *s) {
    memset(s, 0, sizeof *s);
    mbedtls_entropy_init(&s->ent);
    mbedtls_ctr_drbg_init(&s->rng);
    mbedtls_pk_init(&s->key);
    char jwk[300];
    if (mbedtls_ctr_drbg_seed(&s->rng, mbedtls_entropy_func, &s->ent, (const unsigned char *)"wt", 2) ||
        mbedtls_pk_setup(&s->key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) ||
        mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(s->key), mbedtls_ctr_drbg_random, &s->rng) ||
        ocd_jwk_p256(&s->key, jwk, sizeof jwk) < 2) return -1;
    snprintf(s->jwks, sizeof s->jwks, "{\"keys\":[{\"kid\":\"w1\",\"use\":\"sig\",%s]}", jwk + 1);
    return 0;
}

static inline void wt_end(wt_signer *s) {
    mbedtls_pk_free(&s->key);
    mbedtls_ctr_drbg_free(&s->rng);
    mbedtls_entropy_free(&s->ent);
}

/* `payload` signed by `s` under kid "w1" into `out`. */
static inline void wt_sign(wt_signer *s, const char *payload, char *out, size_t cap) {
    static const char HDR[] = "{\"alg\":\"ES256\",\"kid\":\"w1\",\"typ\":\"JWT\"}";
    char hb[100], pb[1400], in[1600], sig[OCD_JWS_SIG64_LEN + 1];
    ocd_base64url_encode((const uint8_t *)HDR, sizeof HDR - 1, hb);
    ocd_base64url_encode((const uint8_t *)payload, strlen(payload), pb);
    snprintf(in, sizeof in, "%s.%s", hb, pb);
    ocd_jws_es256_sign(&s->key, mbedtls_ctr_drbg_random, &s->rng, in, strlen(in), sig);
    snprintf(out, cap, "%s.%s", in, sig);
}

/* A token from `iss` for `aud` about `sub`, good from `iat` (seconds) for `life`. */
static inline void wt_token(wt_signer *s, const char *iss, const char *aud, const char *sub, const char *name, const char *email,
                            unsigned long long iat, unsigned long long life, char *out, size_t cap) {
    char p[800];
    snprintf(p, sizeof p, "{\"iss\":\"%s\",\"aud\":\"%s\",\"sub\":\"%s\",\"name\":\"%s\",\"email\":\"%s\",\"iat\":%llu,\"exp\":%llu}",
             iss, aud, sub, name, email, iat, iat + life);
    wt_sign(s, p, out, cap);
}
#endif
