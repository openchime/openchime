/* A provider's ID token (AUTH.md §8.5): RS256, PS256 and ES256 tokens signed
 * here against a key set published here, and each way one is refused. */

#include "check.h"
#include "ocd/idtoken.h"
#include "ocd/jwt.h"

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/pk.h>
#include <mbedtls/rsa.h>
#include <mbedtls/sha256.h>

#include <stdio.h>
#include <string.h>

/* The keys, committed, so that no run makes one: two RSA-2048 keys (the set's,
 * and another nobody published) and a P-256 key. */
static const char RSA_KEY[] =
    "-----BEGIN RSA PRIVATE KEY-----\n"
    "MIIEogIBAAKCAQEAmB5Nm0zzkjLCKM57cZvwwIJVo/HZIit+pwdrNYLlTIml1GUH\n"
    "jHyn9etXeNDPg59FSDaQBiFeSUSgVoL53zXLrHxQRUzK/rcVSBYa5it8Ni0qruOA\n"
    "36FvT6bv7DfTB5oGaaN7Qj3R2ZN/AbArS1SP3m4v3HugyEPnB0P0kplzNmbPJYsG\n"
    "mvoexmcCK6BFPpxtFyzBqbSidP4LUnHRI+lkqB0E4GiA7WBgExwg3O6x5At0h3pZ\n"
    "w73/5i23xxIlsNaGCh7dIyXlY3y7z94ddEbXGmepu0fG/4hIJ8Ixu084tB3YnQCL\n"
    "hM7JWwlykz/vodYgVsrKQJiE/BpW2JXXvv8rzQIDAQABAoIBAAzBvdBgS6zfBNlX\n"
    "N5L3eOEsDPKKvaLX8u8e+Casq34XrQh60H8/lPZSnitLl5t6J90+diWNdtK+JpQa\n"
    "t8m4QTRd2H13Sy7BO8+nyumyi+AfOY0hFxWp/CO55DTzGYdxq0gApb2QYaDVdbk2\n"
    "hOr0VHxa0Ti0RW+GAkHhuQjyRW8yXuANvMMC2EREf6RdneZ63xZNVd8uM8Ivc4CM\n"
    "cY+H1TBrzQL/dYiQ0hU+pS3R8/hvYbqgDgA1+4mgwKZe4UzNeqI1JR+mpiSk8Lai\n"
    "2eyJMZGrv1H/heXzMOBWV3eKSTtJRBLgeDrZ0UP0STkmjosGP1MBH29UyPdBpdf4\n"
    "7ALOzQECgYEAyyLn3qhkmcZ7/z7fOgWC1kR4zohVscljLL+YjqrSOI4qoTnnt+Qh\n"
    "WQGK0jrFnizQ6zxgNOnlok8iEe78guUcZDqjI0KqXdCU/2W9F5KSuSRu++DJSVJ/\n"
    "OPXk1MndvNwSXnvLFYr5tpKEWmVTmltFRvLanBNs78tsw6UA2iqpdvkCgYEAv7SK\n"
    "teLzpLcIRHff3fGEpgvh9kYSacIvqIqnOnZqy5PAk2dRzv9DANLuWlmJgYge3Ewj\n"
    "Dtpnp8Mwbrwop9dV62ugpedjCdey8ehJPc4ubfGf8iaQwT2RICvwYGVAQpI+7jLi\n"
    "N/bBgS/ajytTMc08hjwLpEfNqj34nBG60FEhLHUCgYAUvge3MLK1ERNwSNc6cX2e\n"
    "q3c6f6lgchPyac4GI2M76yhnNiZ3HJBbKlEmjmHHeQQMQSoBvTB5lmMAOcsHAqYX\n"
    "hfVKkHAdDENqoNTiJ1FcHmBGz/k9x3K+Oj2XjNVbh41IoJNoK7y769If+ODEjjVQ\n"
    "vVOdRE6HXdpJT/v6Swjq4QKBgHI91fekYsuC46NhyIAL4J/PLv5DLc/mj94hmpyF\n"
    "WwksaLOu+5qelcBU8wPWndIaW0GvAallUCYydJdY++VhtusPfXHAnU2NRC9S3Oq/\n"
    "Bv4v4sA8aUEvPl/sr1fSnuPNIUF0A0mUfCZPbTCqge6IvwvDlrB0tcRBH/lpu2lP\n"
    "H7TNAoGADE3rx0MR9YFsUV9W6ln9dbLCNN5B2uPr8+eL4/cADHiigkdIzFhb45Fh\n"
    "Qgmlgg95hG6xN7V6mY0dijxo1IX9wMBEnnLEGuZPyn1BuV4ZEZESR6LX/Q5xKUxn\n"
    "jcPO1cDxGwqpQLE7sOvhH357mvZlP+qwavbgNeGR47FuX/9YN7w=\n"
    "-----END RSA PRIVATE KEY-----\n";

static const char OTHER_KEY[] =
    "-----BEGIN RSA PRIVATE KEY-----\n"
    "MIIEpAIBAAKCAQEArw5g+zeMPW4diP8Xd2k7d6ZBgJOD3fWtLZKvDpJAbiN1iCge\n"
    "11G9lPFsBiyMK0l55bXEx6iWIwJ7k4BFDKmj216+6aWvdYgI2jEF2MmpYG5o213Y\n"
    "vlOU39DZWoVBrxboSET8bw+3VHWsc1lwhGs0EibYGyUCDDMeXt60IY8xtGSfWOUg\n"
    "QEWx5UrqBbQNAKC9GASXR9O3DmwL3l16WIE2A7WGBTyhXBj/oTZ8Aiy+zmIjQd9H\n"
    "56BrErTPfWF7qQjQJLiMH9FHFTBZ/PWVaCd+hswqP7fQb8ghXGV61O+vaBvfyYaB\n"
    "wHkkRmjzsMvcBrw7O1Y2QLTJ757uu34L/EnvyQIDAQABAoIBAAe6wQ3+oSbaPJwe\n"
    "tVzMrPdGxEgm21D65tNnEWs5inZCgw9IxDnaLl6L/WrVXzgPFb6OlNqDB2QS2T2F\n"
    "UacyO121lITxD6sHH2rw9LLijqPHJEKhZW9b9ewfBuXgEesm/gko4KOPxFbKnlt2\n"
    "hMkYCbPOesbSDsHWpP3n4/jCX525K8wZOqbNh/2+2hFIWv97ATL8wfLUVP9LsyWh\n"
    "+i+Ne4Xp/KMECot0UG9Y7lbqWWAVlLYXFV08pltL6wAkZjCg/D0Uf/FyMrR6qQqY\n"
    "2ko6qYkEghU4clXWQbz+G8xbSF0FHD2vJBxdreR9qggm+Axq//21WzICJ+E6gI2Y\n"
    "gObrjMECgYEA9ENrig0EhnNxyd8TC+LkZGmqdzx/slZ2DiKq9iNwHFXnUPWN+lcs\n"
    "rpoVxg4t46OHEM9C/bWxL6xEhvUecPzGO5kOxKIMAbUUsCrr1zsEH7rZCQxphP8m\n"
    "H5UyZ7sVeBTM125O8ifexJ/lJMUdrVOE/pm8KswHm51XyMccu2uAOKkCgYEAt3er\n"
    "ovsVku0S437FQDURi7/C/FzH8nBfwgh5q67N0Je1yThnw2Uv6ivUxJBMl6xf5ofy\n"
    "+AwzyQowHmq5EiVVR9Ey7CSxxdt8jfPuG2ms9OLnJ9wCRl9Or9uxbF3l6yEEkKKT\n"
    "Ypw6Ar7cOoMc5xMFTje4h6y7swgK91L3y+UI0iECgYEA3/RQzSpSU9PVKHnXRLar\n"
    "IUWgfeKCUkjjxOIUTckAKXq5s4jwu+7hkNTF0el+OZDdbZQan/POmR8hVXu4hW+9\n"
    "cTdMSw0oZQhaB4vS4GvDxDPUem9e8AngMmTg6iql7ItlpMAGsg/MOAtCVQxFwX0q\n"
    "GyVpWPPopc0Fh5jHxy8xSMECgYA2wdjQQ/Akce15SJTGnRAnjYw8ldR3X2K1HqJx\n"
    "wzJaV21CKTuO7dxnH73ZDNhPTHsy6tBxh/LMxeWmrmOeLtZNIPr5z9nfG6sJEwy1\n"
    "0cx1KmOjWd6z8i4h/oftt/ivPKOIJ32lqMsHlr9UF13A+cRTm/3PQJak0Hm1Z2Xd\n"
    "zPXdAQKBgQDnMDdehQKtv7M4tBiMb5IRPWyGe/By1lgtRCOUQGoGJd4ipYteYiRG\n"
    "zfZN83mks2cHMIYB6KRVcCj/6Z8OD1eW2Xj6Qh0mljegN5I2/QAkiNp44OuMiG+V\n"
    "o9Md1VT3MTlPTXQGnUeRkfoEp+nccJhA0d6KRwBOWc7+4nOUaf9ENQ==\n"
    "-----END RSA PRIVATE KEY-----\n";

static const char EC_KEY[] =
    "-----BEGIN EC PRIVATE KEY-----\n"
    "MHcCAQEEILBN5WdbeB4be6N5TGt5MypnIBehylE5Pg1cYxJxHIXcoAoGCCqGSM49\n"
    "AwEHoUQDQgAEK2vr8nhIXxWva0k2417LiaTPpwUz1seNp7J8aqsAluCpbIRvvs8T\n"
    "/5exc2cOrc8exmU6ikbDzIhpYhcM5sKP1A==\n"
    "-----END EC PRIVATE KEY-----\n";

static mbedtls_entropy_context g_ent;
static mbedtls_ctr_drbg_context g_rng;   /* a signature's randomness, never a key's */
static mbedtls_pk_context g_rsa, g_ec, g_other;
static char g_jwks[4096];

static void b64u(const uint8_t *in, size_t n, char *out) { ocd_base64url_encode(in, n, out); }

static int parse_key(mbedtls_pk_context *k, const char *pem) {
    mbedtls_pk_init(k);
    return mbedtls_pk_parse_key(k, (const unsigned char *)pem, strlen(pem) + 1, NULL, 0,
                                mbedtls_ctr_drbg_random, &g_rng) ? -1 : 0;
}

/* The committed keys parsed, and the key set that publishes the first RSA key
 * as "r1" and the EC key as "e1". 0 or -1. */
static int load_keys(void) {
    mbedtls_entropy_init(&g_ent); mbedtls_ctr_drbg_init(&g_rng);
    if (mbedtls_ctr_drbg_seed(&g_rng, mbedtls_entropy_func, &g_ent, (const unsigned char *)"idt", 3) ||
        parse_key(&g_rsa, RSA_KEY) || parse_key(&g_other, OTHER_KEY) || parse_key(&g_ec, EC_KEY))
        return -1;
    uint8_t n[256], e[3] = { 1, 0, 1 }, pt[65]; size_t pl = 0;
    if (mbedtls_rsa_export_raw(mbedtls_pk_rsa(g_rsa), n, sizeof n, NULL, 0, NULL, 0, NULL, 0, NULL, 0)) return -1;
    mbedtls_ecp_group grp; mbedtls_ecp_point Q;
    mbedtls_ecp_group_init(&grp); mbedtls_ecp_point_init(&Q);
    int rc = mbedtls_ecp_export(mbedtls_pk_ec(g_ec), &grp, NULL, &Q) ||
             mbedtls_ecp_point_write_binary(&grp, &Q, MBEDTLS_ECP_PF_UNCOMPRESSED, &pl, pt, sizeof pt);
    mbedtls_ecp_group_free(&grp); mbedtls_ecp_point_free(&Q);
    if (rc || pl != sizeof pt) return -1;
    char nb[400], eb[8], xb[64], yb[64];
    b64u(n, sizeof n, nb); b64u(e, 3, eb); b64u(pt + 1, 32, xb); b64u(pt + 33, 32, yb);
    snprintf(g_jwks, sizeof g_jwks,
             "{\"keys\":[{\"kty\":\"RSA\",\"kid\":\"r1\",\"use\":\"sig\",\"n\":\"%s\",\"e\":\"%s\"},"
             "{\"kty\":\"EC\",\"kid\":\"e1\",\"crv\":\"P-256\",\"x\":\"%s\",\"y\":\"%s\"}]}", nb, eb, xb, yb);
    return 0;
}

/* A token: header {alg, kid}, `payload`, signed by `pk` the way `alg` says. */
static void sign_token(const char *alg, const char *kid, const char *payload, mbedtls_pk_context *pk,
                       char *out, size_t cap) {
    char hdr[128], hb[200], pb[2048], in[2400];
    snprintf(hdr, sizeof hdr, "{\"alg\":\"%s\"%s%s%s,\"typ\":\"JWT\"}", alg, kid ? ",\"kid\":\"" : "", kid ? kid : "", kid ? "\"" : "");
    b64u((const uint8_t *)hdr, strlen(hdr), hb);
    b64u((const uint8_t *)payload, strlen(payload), pb);
    snprintf(in, sizeof in, "%s.%s", hb, pb);
    uint8_t h[32], sig[512]; size_t sl = 0;
    mbedtls_sha256((const unsigned char *)in, strlen(in), h, 0);
    if (!strcmp(alg, "ES256")) {
        char s64[OCD_JWS_SIG64_LEN + 1];
        ocd_jws_es256_sign(pk, mbedtls_ctr_drbg_random, &g_rng, in, strlen(in), s64);
        snprintf(out, cap, "%s.%s", in, s64);
        return;
    }
    if (!strcmp(alg, "PS256")) mbedtls_rsa_set_padding(mbedtls_pk_rsa(*pk), MBEDTLS_RSA_PKCS_V21, MBEDTLS_MD_SHA256);
    mbedtls_pk_sign(pk, MBEDTLS_MD_SHA256, h, 32, sig, sizeof sig, &sl, mbedtls_ctr_drbg_random, &g_rng);
    mbedtls_rsa_set_padding(mbedtls_pk_rsa(*pk), MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE);
    char sb[700];
    b64u(sig, sl, sb);
    snprintf(out, cap, "%s.%s", in, sb);
}

#define ISS "https://idp.example"
#define CID "client-1"
#define NOW 1900000000ull

static ocd_idt_result check(const char *alg, const char *kid, const char *payload, mbedtls_pk_context *pk) {
    char tok[3000];
    sign_token(alg, kid, payload, pk, tok, sizeof tok);
    ocd_idt_claims c;
    return ocd_idtoken_verify(tok, strlen(tok), g_jwks, strlen(g_jwks), ISS, CID, "n-1", NOW, &c);
}

static void test_verify(void) {
    const char *GOOD = "{\"iss\":\"" ISS "\",\"aud\":\"" CID "\",\"sub\":\"s-1\",\"nonce\":\"n-1\","
                       "\"exp\":1900000300,\"iat\":1899999990,\"email\":\"kim@acme.example\",\"email_verified\":true,"
                       "\"hd\":\"acme.example\"}";
    char tok[3000];
    ocd_idt_claims c;
    sign_token("RS256", "r1", GOOD, &g_rsa, tok, sizeof tok);
    CHECK(ocd_idtoken_verify(tok, strlen(tok), g_jwks, strlen(g_jwks), ISS, CID, "n-1", NOW, &c) == OCD_IDT_OK);
    CHECK(!strcmp(c.sub, "s-1") && c.email_verified && !strcmp(c.hd, "acme.example"));
    CHECK(check("PS256", "r1", GOOD, &g_rsa) == OCD_IDT_OK);
    CHECK(check("ES256", "e1", GOOD, &g_ec) == OCD_IDT_OK);
    /* Keys: the wrong one, an unknown kid, no kid where two keys could be meant. */
    CHECK(check("RS256", "r1", GOOD, &g_other) == OCD_IDT_SIGNATURE);
    CHECK(check("RS256", "nope", GOOD, &g_rsa) == OCD_IDT_KEY);
    CHECK(check("RS256", NULL, GOOD, &g_rsa) == OCD_IDT_OK);          /* the set's one RSA key */
    CHECK(check("ES256", "r1", GOOD, &g_ec) == OCD_IDT_KEY);          /* an RSA key for an EC alg */
    /* Algorithms off the list. */
    CHECK(check("none", "r1", GOOD, &g_rsa) == OCD_IDT_ALG);
    CHECK(check("HS256", "r1", GOOD, &g_rsa) == OCD_IDT_ALG);
    CHECK(check("RS512", "r1", GOOD, &g_rsa) == OCD_IDT_ALG);
    /* Claims. */
    static const struct { const char *p; ocd_idt_result want; } T[] = {
        { "{\"iss\":\"https://evil.example\",\"aud\":\"" CID "\",\"sub\":\"s\",\"nonce\":\"n-1\",\"exp\":1900000300}", OCD_IDT_CLAIMS },
        { "{\"iss\":\"" ISS "/\",\"aud\":\"" CID "\",\"sub\":\"s\",\"nonce\":\"n-1\",\"exp\":1900000300}", OCD_IDT_CLAIMS },
        { "{\"iss\":\"" ISS "\",\"aud\":\"other\",\"sub\":\"s\",\"nonce\":\"n-1\",\"exp\":1900000300}", OCD_IDT_CLAIMS },
        { "{\"iss\":\"" ISS "\",\"aud\":[\"" CID "\"],\"sub\":\"s\",\"nonce\":\"n-1\",\"exp\":1900000300}", OCD_IDT_OK },
        { "{\"iss\":\"" ISS "\",\"aud\":[\"" CID "\",\"x\"],\"sub\":\"s\",\"nonce\":\"n-1\",\"exp\":1900000300}", OCD_IDT_CLAIMS },
        { "{\"iss\":\"" ISS "\",\"aud\":[\"" CID "\",\"x\"],\"azp\":\"" CID "\",\"sub\":\"s\",\"nonce\":\"n-1\",\"exp\":1900000300}", OCD_IDT_OK },
        { "{\"iss\":\"" ISS "\",\"aud\":[\"" CID "\",\"x\"],\"azp\":\"x\",\"sub\":\"s\",\"nonce\":\"n-1\",\"exp\":1900000300}", OCD_IDT_CLAIMS },
        { "{\"iss\":\"" ISS "\",\"aud\":\"" CID "\",\"sub\":\"s\",\"nonce\":\"n-2\",\"exp\":1900000300}", OCD_IDT_CLAIMS },
        { "{\"iss\":\"" ISS "\",\"aud\":\"" CID "\",\"sub\":\"s\",\"exp\":1900000300}", OCD_IDT_CLAIMS },
        { "{\"iss\":\"" ISS "\",\"aud\":\"" CID "\",\"nonce\":\"n-1\",\"exp\":1900000300}", OCD_IDT_CLAIMS },
        { "{\"iss\":\"" ISS "\",\"aud\":\"" CID "\",\"sub\":\"s\",\"nonce\":\"n-1\"}", OCD_IDT_CLAIMS },
        { "{\"iss\":\"" ISS "\",\"aud\":\"" CID "\",\"sub\":\"s\",\"nonce\":\"n-1\",\"exp\":1899999939}", OCD_IDT_TIME },
        { "{\"iss\":\"" ISS "\",\"aud\":\"" CID "\",\"sub\":\"s\",\"nonce\":\"n-1\",\"exp\":1899999941}", OCD_IDT_OK },
        { "{\"iss\":\"" ISS "\",\"aud\":\"" CID "\",\"sub\":\"s\",\"nonce\":\"n-1\",\"exp\":1900000300,\"nbf\":1900000061}", OCD_IDT_TIME },
        { "{\"iss\":\"" ISS "\",\"aud\":\"" CID "\",\"sub\":\"s\",\"nonce\":\"n-1\",\"exp\":1900000300,\"iat\":1900000061}", OCD_IDT_TIME },
        { "{\"iss\":\"" ISS "\",\"aud\":\"" CID "\",\"sub\":\"s\",\"nonce\":\"n-1\",\"exp\":1900000300,\"email\":7}", OCD_IDT_CLAIMS },
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        ocd_idt_result got = check("RS256", "r1", T[i].p, &g_rsa);
        if (got != T[i].want) printf("  claims row %zu: got %d want %d\n", i, (int)got, (int)T[i].want);
        CHECK(got == T[i].want);
    }
    /* Not a token at all. */
    CHECK(ocd_idtoken_verify("a.b", 3, g_jwks, strlen(g_jwks), ISS, CID, "n-1", NOW, &c) == OCD_IDT_FORMAT);
    CHECK(ocd_idtoken_verify("a.b.c.d", 7, g_jwks, strlen(g_jwks), ISS, CID, "n-1", NOW, &c) == OCD_IDT_FORMAT);
    /* Microsoft's own claims come through. */
    sign_token("RS256", "r1", "{\"iss\":\"" ISS "\",\"aud\":\"" CID "\",\"sub\":\"s\",\"nonce\":\"n-1\",\"exp\":1900000300,"
               "\"oid\":\"o-1\",\"tid\":\"t-1\",\"xms_edov\":true}", &g_rsa, tok, sizeof tok);
    CHECK(ocd_idtoken_verify(tok, strlen(tok), g_jwks, strlen(g_jwks), ISS, CID, "n-1", NOW, &c) == OCD_IDT_OK &&
          !strcmp(c.oid, "o-1") && !strcmp(c.tid, "t-1") && c.xms_edov && !c.email_verified);
}

int run_idtoken_tests(void) {
    printf("test_idtoken: RS256/PS256/ES256 from a key set; aud, azp, nonce, issuer, time, keys, algs\n");
    if (load_keys() != 0) { printf("  FAIL idtoken: the committed keys did not load\n"); return ++failures; }
    test_verify();
    mbedtls_pk_free(&g_rsa); mbedtls_pk_free(&g_ec); mbedtls_pk_free(&g_other);
    mbedtls_ctr_drbg_free(&g_rng); mbedtls_entropy_free(&g_ent);
    return failures;
}
