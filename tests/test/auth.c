/* Unit tests for the auth crypto primitives (libs/openchimed/src/ocd/auth.c): Argon2id password
 * derivation (determinism + salt/password/memory sensitivity) and its stored
 * settings, the password policy (libs/openchimed/src/ocd/pwpolicy.c), SHA-256 for
 * token storage, cryptographic randomness, and constant-time compare. Pure
 * functions, no DB or network. */

#include "ocd/auth.h"
#include "ocd/pwpolicy.h"
#include "ocd/webpages.h"
#include "check.h"

#include <stdlib.h>
#include <string.h>

static void test_pw_derive(void) {
    const uint8_t salt[OCD_PW_SALT_LEN] = { 1, 2, 3, 4, 5, 6, 7, 8,
                                           9, 10, 11, 12, 13, 14, 15, 16 };
    uint8_t h1[OCD_PW_HASH_LEN], h2[OCD_PW_HASH_LEN], h3[OCD_PW_HASH_LEN];

    /* Deterministic: same inputs -> same derived key. */
    CHECK(ocd_pw_derive("hunter2", 7, salt, sizeof salt, 256, h1) == 0);
    CHECK(ocd_pw_derive("hunter2", 7, salt, sizeof salt, 256, h2) == 0);
    CHECK(memcmp(h1, h2, OCD_PW_HASH_LEN) == 0);

    /* A different password yields a different key. */
    CHECK(ocd_pw_derive("hunter3", 7, salt, sizeof salt, 256, h3) == 0);
    CHECK(memcmp(h1, h3, OCD_PW_HASH_LEN) != 0);

    /* A different salt yields a different key. */
    uint8_t salt2[OCD_PW_SALT_LEN];
    memcpy(salt2, salt, sizeof salt2);
    salt2[0] ^= 0xFF;
    CHECK(ocd_pw_derive("hunter2", 7, salt2, sizeof salt2, 256, h3) == 0);
    CHECK(memcmp(h1, h3, OCD_PW_HASH_LEN) != 0);

    /* A different memory cost yields a different key. */
    CHECK(ocd_pw_derive("hunter2", 7, salt, sizeof salt, 257, h3) == 0);
    CHECK(memcmp(h1, h3, OCD_PW_HASH_LEN) != 0);
    /* Below Argon2's floor of 8 KiB a lane: refused, not clamped. */
    CHECK(ocd_pw_derive("hunter2", 7, salt, sizeof salt, 7, h3) != 0);

    /* Known answer: Argon2id v19, t=2, m=256 KiB, p=1, as an independent
     * implementation (libsodium's crypto_pwhash_argon2id) computes it: settings
     * low enough that the check costs nothing, the algorithm the same at any. */
    static const uint8_t kat[32] = {
        0xca,0xb7,0x46,0xb4,0x62,0x19,0x93,0xfd,0xc9,0x1e,0xc5,0x07,0x87,0x98,0x0b,0x41,
        0x4a,0x90,0xa6,0x92,0xf0,0xbc,0x68,0xdf,0xe1,0x9f,0x9c,0x25,0xb3,0xcb,0xa9,0xec };
    CHECK(ocd_pw_derive("password", 8, (const uint8_t *)"somesaltsomesalt", 16, 256, h3) == 0);
    CHECK(memcmp(h3, kat, sizeof kat) == 0);
}

/* The settings stored beside each hash: what this daemon makes, read back, and
 * nothing else read at all. */
static void test_pw_kdf(void) {
    char k[OCD_PW_KDF_MAX];
    uint32_t m = 0;
    ocd_pw_kdf_format(OCD_PW_MEM_KIB, k);
    CHECK(strcmp(k, "argon2id$v=19$m=19456,t=2,p=1") == 0);
    CHECK(ocd_pw_kdf_parse(k, &m) == 0 && m == OCD_PW_MEM_KIB);
    CHECK(ocd_pw_kdf_parse("argon2id$v=19$m=2048,t=2,p=1", &m) == 0 && m == 2048);
    CHECK(ocd_pw_kdf_parse("", &m) != 0);                                  /* a PBKDF2 row's */
    CHECK(ocd_pw_kdf_parse(NULL, &m) != 0);
    CHECK(ocd_pw_kdf_parse("argon2i$v=19$m=19456,t=2,p=1", &m) != 0);
    CHECK(ocd_pw_kdf_parse("argon2id$v=16$m=19456,t=2,p=1", &m) != 0);
    CHECK(ocd_pw_kdf_parse("argon2id$v=19$m=19456,t=3,p=1", &m) != 0);   /* another daemon's passes */
    CHECK(ocd_pw_kdf_parse("argon2id$v=19$m=19456,t=2,p=1x", &m) != 0);
    CHECK(ocd_pw_kdf_parse("argon2id$v=19$m=4,t=2,p=1", &m) != 0);
}

/* What a new password must be (pwpolicy.h). */
static void test_pw_policy(void) {
    char out[OCD_PW_NORM_MAX];
    /* 15 characters, counted after normalization, not bytes. */
    CHECK(ocd_pw_check("short", "pat", "Acme", out, sizeof out) == OCD_PW_TOO_SHORT);
    CHECK(ocd_pw_check("fourteen-chars", "pat", "Acme", out, sizeof out) == OCD_PW_TOO_SHORT);
    CHECK(ocd_pw_check("fifteen-chars-x", "pat", "Acme", out, sizeof out) == OCD_PW_OK);
    CHECK(ocd_pw_check("\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9"
                      "\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9q", NULL, NULL, out, sizeof out) == OCD_PW_OK);
    /* Spaces are fine; 129 characters are not. */
    CHECK(ocd_pw_check("a long phrase of plain words", "pat", "Acme", out, sizeof out) == OCD_PW_OK);
    char big[200];
    memset(big, 'k', 129); big[0] = 'q'; big[129] = '\0';
    CHECK(ocd_pw_check(big, NULL, NULL, out, sizeof out) == OCD_PW_TOO_LONG);
    big[128] = '\0';
    CHECK(ocd_pw_check(big, NULL, NULL, out, sizeof out) == OCD_PW_OK);
    /* NFKC: a full-width or ligature form is its plain one, at sign-up and at
     * sign-in alike. */
    CHECK(ocd_pw_normalize("\xEF\xAC\x81", out, sizeof out) == 0 && strcmp(out, "fi") == 0);
    CHECK(ocd_pw_normalize("e\xCC\x81", out, sizeof out) == 0 && strcmp(out, "\xC3\xA9") == 0);
    CHECK(ocd_pw_normalize("bad\xFF" "byte", out, sizeof out) != 0);
    CHECK(ocd_pw_normalize("tab\there", out, sizeof out) != 0);
    CHECK(ocd_pw_check("tab\there-and-more-words", NULL, NULL, out, sizeof out) == OCD_PW_BAD_CHARS);
    /* Common, repeated, or built on a name. */
    CHECK(ocd_pw_check("000000000000000", NULL, NULL, out, sizeof out) == OCD_PW_COMMON);
    CHECK(ocd_pw_check("1qaz2wsx3edc4rfv", NULL, NULL, out, sizeof out) == OCD_PW_COMMON);
    CHECK(ocd_pw_check("1QAZ2WSX3EDC4RFV", NULL, NULL, out, sizeof out) == OCD_PW_COMMON);  /* any case */
    CHECK(ocd_pw_check("zzzzzzzzzzzzzzzzzz", NULL, NULL, out, sizeof out) == OCD_PW_COMMON);
    CHECK(ocd_pw_check("patricia-in-the-garden", "Patricia", "Acme", out, sizeof out) == OCD_PW_PERSONAL);
    CHECK(ocd_pw_check("welcome to acmecorp friends", "pat", "AcmeCorp", out, sizeof out) == OCD_PW_PERSONAL);
    CHECK(ocd_pw_check("my openchime password", "pat", "Acme", out, sizeof out) == OCD_PW_PERSONAL);
    CHECK(ocd_pw_check("a pat on the back for everyone", "pat", "Acme", out, sizeof out) == OCD_PW_OK);  /* a short name is no word */
    /* Every refusal has a sentence for the form; acceptance has none. */
    CHECK(ocd_pw_verdict_text(OCD_PW_OK)[0] == '\0');
    for (ocd_pw_verdict v = OCD_PW_BAD_CHARS; v <= OCD_PW_PERSONAL; v++) CHECK(ocd_pw_verdict_text(v)[0] != '\0');
}

static void test_sha256(void) {
    /* NIST known-answer: SHA-256("abc"). */
    static const uint8_t want[OCD_SHA256_LEN] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    uint8_t out[OCD_SHA256_LEN];
    CHECK(ocd_sha256("abc", 3, out) == 0);
    CHECK(memcmp(out, want, OCD_SHA256_LEN) == 0);
}

static void test_rand_bytes(void) {
    uint8_t a[32], b[32];
    memset(a, 0, sizeof a); memset(b, 0, sizeof b);
    CHECK(ocd_rand_bytes(a, sizeof a) == 0);
    CHECK(ocd_rand_bytes(b, sizeof b) == 0);
    /* Two draws must differ (a fixed/zero RNG would be catastrophic here). */
    CHECK(memcmp(a, b, sizeof a) != 0);
}

static void test_ct_eq(void) {
    uint8_t x[16], y[16];
    memset(x, 0x5A, sizeof x); memset(y, 0x5A, sizeof y);
    CHECK(ocd_ct_eq(x, y, sizeof x) == 1);
    y[15] ^= 0x01;
    CHECK(ocd_ct_eq(x, y, sizeof x) == 0);
}

/* The pages' machine-readable state (webpages.h): every error kind has a code
 * of its own and words to show; every page names its screen; a refusal and an
 * outcome are marked on the page, so nothing need read the words. */
static void test_page_markers(void) {
    for (int e = 1; e < OCD_PERR_COUNT; e++) {
        const char *code = ocd_page_err_code((ocd_page_err)e);
        CHECK(code[0] != '\0' && ocd_page_err_text((ocd_page_err)e)[0] != '\0');
        CHECK(strspn(code, "abcdefghijklmnopqrstuvwxyz-") == strlen(code));   /* fits an attribute bare */
        for (int f = 1; f < e; f++) CHECK(strcmp(code, ocd_page_err_code((ocd_page_err)f)) != 0);
    }
    CHECK(ocd_page_err_code(OCD_PERR_NONE)[0] == '\0' && ocd_page_err_code(OCD_PERR_COUNT)[0] == '\0');
    /* Each password refusal is its own kind, with pwpolicy's words. */
    for (ocd_pw_verdict v = OCD_PW_BAD_CHARS; v <= OCD_PW_PERSONAL; v++)
        CHECK(ocd_page_err_pw(v) != OCD_PERR_NONE &&
              strcmp(ocd_page_err_text(ocd_page_err_pw(v)), ocd_pw_verdict_text(v)) == 0);
    CHECK(ocd_page_err_pw(OCD_PW_OK) == OCD_PERR_NONE);

    /* A form sent back says why on its message, and only then. */
    ocd_page pg = { .kind = OCD_PAGE_PASSWORD, .redirect_uri = "", .nonce = "", .username = "pat",
                   .invite = "", .user_code = "" };
    size_t len = 0;
    char *html = ocd_page_render(&pg, &len);
    CHECK(html && strstr(html, "data-oc-page=\"password\"") && !strstr(html, "data-oc-error=") &&
          !strstr(html, "data-oc-result="));
    free(html);
    pg.err = OCD_PERR_PW_MISMATCH;
    html = ocd_page_render(&pg, &len);
    CHECK(html && strstr(html, "data-oc-error=\"pw-mismatch\"") && strstr(html, "data-oc-page=\"password\""));
    free(html);
    pg.err = OCD_PERR_NONE;
    pg.done = 1;
    html = ocd_page_render(&pg, &len);
    CHECK(html && strstr(html, "data-oc-page=\"password-done\"") && strstr(html, "data-oc-result=\"password-changed\""));
    free(html);

    /* Every security screen is named apart. */
    const char *seen[8] = { 0 };
    for (int sc = OCD_SEC_SIGNIN; sc <= OCD_SEC_PASSKEY_DONE; sc++) {
        ocd_page sp = { .kind = OCD_PAGE_SECURITY, .redirect_uri = "", .nonce = "", .username = "pat",
                       .invite = "", .user_code = "", .sec = (ocd_sec_screen)sc, .ticket = "t", .secret = "K",
                       .otpauth = "otpauth://totp/x", .codes = "a\nb", .pk_challenge = "c", .pk_rp = "rp",
                       .pk_creds = "", .pk_user = "u", .pk_name = "n" };
        seen[sc] = ocd_page_screen(&sp);
        char want[64];
        snprintf(want, sizeof want, "data-oc-page=\"%s\"", seen[sc]);
        html = ocd_page_render(&sp, &len);
        CHECK(html && strstr(html, want));
        free(html);
        for (int k = 0; k < sc; k++) CHECK(strcmp(seen[k], seen[sc]) != 0);
    }
    /* The device page's outcomes. */
    ocd_page dp = { .kind = OCD_PAGE_DEVICE, .redirect_uri = "", .nonce = "", .username = "",
                   .invite = "", .user_code = "" };
    CHECK(strcmp(ocd_page_screen(&dp), "device-code") == 0 && ocd_page_result(&dp)[0] == '\0');
    dp.user_code = "ABCD-EFGH";
    CHECK(strcmp(ocd_page_screen(&dp), "device-confirm") == 0);
    dp.done = 1;
    CHECK(strcmp(ocd_page_result(&dp), "approved") == 0);
    dp.done = 0; dp.denied = 1;
    CHECK(strcmp(ocd_page_result(&dp), "denied") == 0);
    /* The static pages name themselves too. */
    CHECK(strstr(ocd_page_invalid(&len), "data-oc-page=\"invalid\"") &&
          strstr(ocd_page_unavailable(&len), "data-oc-page=\"unavailable\""));
}

int run_auth_tests(void) {
    printf("test_auth: Argon2id derive (determinism + sensitivity) and settings, the password policy, SHA-256 KAT, randomness, constant-time compare\n");
    test_pw_derive();
    test_pw_kdf();
    test_pw_policy();
    test_page_markers();
    test_sha256();
    test_rand_bytes();
    test_ct_eq();
    return failures;
}
