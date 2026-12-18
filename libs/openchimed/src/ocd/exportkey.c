#include "ocd/exportkey.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/ecp.h>
#include <mbedtls/entropy.h>
#include <mbedtls/pk.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>

#include "ocd/migrate.h"

typedef struct { mbedtls_entropy_context e; mbedtls_ctr_drbg_context d; } rng;
static int rng_open(rng *r) {
    static const char WHO[] = "openchimed-export";
    mbedtls_entropy_init(&r->e);
    mbedtls_ctr_drbg_init(&r->d);
    return mbedtls_ctr_drbg_seed(&r->d, mbedtls_entropy_func, &r->e, (const unsigned char *)WHO, sizeof WHO - 1);
}
static void rng_close(rng *r) { mbedtls_ctr_drbg_free(&r->d); mbedtls_entropy_free(&r->e); }

int ocd_exportkey_generate(char pem[OCD_EXPORTKEY_PEM]) {
    rng r;
    mbedtls_pk_context k;
    mbedtls_pk_init(&k);
    int ok = rng_open(&r) == 0 && mbedtls_pk_setup(&k, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) == 0 &&
             mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(k), mbedtls_ctr_drbg_random, &r.d) == 0 &&
             mbedtls_pk_write_key_pem(&k, (unsigned char *)pem, OCD_EXPORTKEY_PEM) == 0;
    mbedtls_pk_free(&k);
    rng_close(&r);
    return ok ? 0 : -1;
}

int ocd_exportkey_load(sqlite3 *db, int make, uint64_t now_ms, char pem[OCD_EXPORTKEY_PEM]) {
    /* Made here too: an identity brought back from before the table has none. */
    if (make && sqlite3_exec(db, OCD_EXPORT_KEY_TABLE, NULL, NULL, NULL) != SQLITE_OK) return -1;
    for (int go = 0; go < 2; go++) {
        sqlite3_stmt *st = NULL;
        pem[0] = '\0';
        if (sqlite3_prepare_v2(db, "SELECT key_pem FROM ident.export_key WHERE id=1;", -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
            snprintf(pem, OCD_EXPORTKEY_PEM, "%s", (const char *)sqlite3_column_text(st, 0));
        sqlite3_finalize(st);
        if (pem[0]) return 0;
        if (!make || go || ocd_exportkey_generate(pem) != 0) return -1;
        if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO ident.export_key(id, key_pem, created_at_ms) VALUES (1,?1,?2);", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, pem, -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)now_ms);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        mbedtls_platform_zeroize(pem, OCD_EXPORTKEY_PEM);
    }
    return -1;
}

int ocd_exportkey_public(const char *pem, char pub[OCD_EXPORTKEY_PEM]) {
    rng r;
    mbedtls_pk_context k;
    mbedtls_pk_init(&k);
    int ok = rng_open(&r) == 0 && mbedtls_pk_parse_key(&k, (const unsigned char *)pem, strlen(pem) + 1, NULL, 0, mbedtls_ctr_drbg_random, &r.d) == 0 &&
             mbedtls_pk_write_pubkey_pem(&k, (unsigned char *)pub, OCD_EXPORTKEY_PEM) == 0;
    mbedtls_pk_free(&k);
    rng_close(&r);
    return ok ? 0 : -1;
}

int ocd_exportkey_sign(const char *pem, const void *p, size_t n, uint8_t sig[OCD_EXPORTKEY_SIG], size_t *len) {
    rng r;
    uint8_t h[32];
    mbedtls_pk_context k;
    mbedtls_pk_init(&k);
    int ok = rng_open(&r) == 0 && mbedtls_pk_parse_key(&k, (const unsigned char *)pem, strlen(pem) + 1, NULL, 0, mbedtls_ctr_drbg_random, &r.d) == 0 &&
             mbedtls_sha256(p, n, h, 0) == 0 &&
             mbedtls_pk_sign(&k, MBEDTLS_MD_SHA256, h, sizeof h, sig, OCD_EXPORTKEY_SIG, len, mbedtls_ctr_drbg_random, &r.d) == 0;
    mbedtls_pk_free(&k);
    rng_close(&r);
    return ok ? 0 : -1;
}

/* `pub` as a P-256 key, and no other kind. */
static int parse(mbedtls_pk_context *k, const char *pub) {
    return mbedtls_pk_parse_public_key(k, (const unsigned char *)pub, strlen(pub) + 1) == 0 && mbedtls_pk_can_do(k, MBEDTLS_PK_ECDSA) &&
           mbedtls_pk_get_bitlen(k) == 256 && mbedtls_pk_ec(*k)->MBEDTLS_PRIVATE(grp).id == MBEDTLS_ECP_DP_SECP256R1 ? 0 : -1;
}

int ocd_exportkey_verify(const char *pub, const void *p, size_t n, const uint8_t *sig, size_t len) {
    uint8_t h[32];
    mbedtls_pk_context k;
    mbedtls_pk_init(&k);
    int ok = parse(&k, pub) == 0 && mbedtls_sha256(p, n, h, 0) == 0 && mbedtls_pk_verify(&k, MBEDTLS_MD_SHA256, h, sizeof h, sig, len) == 0;
    mbedtls_pk_free(&k);
    return ok;
}

int ocd_exportkey_fingerprint(const char *pub, char fp[OCD_EXPORTKEY_FP]) {
    uint8_t der[256], h[32];
    mbedtls_pk_context k;
    mbedtls_pk_init(&k);
    int n = parse(&k, pub) == 0 ? mbedtls_pk_write_pubkey_der(&k, der, sizeof der) : -1;       /* written at the buffer's end */
    mbedtls_pk_free(&k);
    if (n <= 0 || mbedtls_sha256(der + sizeof der - n, (size_t)n, h, 0) != 0) return -1;
    for (int i = 0; i < 8; i++) snprintf(fp + 5 * i, 6, i < 7 ? "%02X%02X-" : "%02X%02X", h[2 * i], h[2 * i + 1]);
    return 0;
}

int ocd_exportkey_same(const char *typed, const char *fp) {
    for (;; typed++, fp++) {
        while (*typed == '-' || *typed == ':' || isspace((unsigned char)*typed)) typed++;
        while (*fp == '-') fp++;
        if (toupper((unsigned char)*typed) != *fp) return 0;
        if (!*fp) return 1;
    }
}
