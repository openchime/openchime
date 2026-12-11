/* Send-time data-loss prevention (libs/openchimed/src/ocd/dlp.c, docs/details/DLP.md):
 * the settings and their checks; a request's body field by field, both
 * signatures, and every answer read; the workers against the stand-in endpoint
 * (dlp_endpoint.h) -- kept connections, the one retry, the budget, and every way
 * a call fails; the stand-in's own hold on the contract; and an upload held back
 * from the store until it is released. The daemon end to end is the netloop
 * suite's. */
#include "ocd/config.h"
#include "ocd/dlp.h"
#include "ocd/blobstore.h"
#include "ocd/enroll.h"
#include "ocd/heavy_budget.h"
#include "ocd/https_client.h"
#include "ocd/push.h"
#include "ocs/clock.h"
#include "ocs/port.h"
#include "check.h"
#include "testenv.h"
#include "testpki.h"
#include "dlp_endpoint.h"

#include <mbedtls/md.h>
#include <mbedtls/sha256.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char g_dir[512];
static char g_root[4096];                 /* the test root: OPENCHIME_DLP_CA's */
static char g_cert[700], g_key[700];      /* "dlp.test", issued by it */
static char g_other_cert[700], g_other_key[700];   /* "other.test", issued by it */
static char g_self_cert[700], g_self_key[700];     /* "dlp.test", self-signed */
static char g_old_cert[700], g_old_key[700];       /* "dlp.test", issued by it, expired */

#define SECRET "a-secret-of-at-least-16"

static const char *path_in(const char *name) {
    static char bufs[4][700];
    static int k;
    char *b = bufs[k++ & 3];
    snprintf(b, sizeof bufs[0], "%s/%s", g_dir, name);
    return b;
}

/* A leaf for "dlp.test" valid only in 2020: expired. */
static int mint_expired(testpki *p, char *chain, size_t cap, char *key, size_t kcap) {
    const char *kpem = testpki_leaf_key(3);
    mbedtls_pk_context k;
    if (testpki_parse_key(p, &k, kpem)) { mbedtls_pk_free(&k); return -1; }
    mbedtls_x509write_cert w; mbedtls_x509write_crt_init(&w);
    mbedtls_x509_san_list san; memset(&san, 0, sizeof san);
    san.node.type = MBEDTLS_X509_SAN_DNS_NAME;
    san.node.san.unstructured_name.p = (unsigned char *)"dlp.test";
    san.node.san.unstructured_name.len = 8;
    unsigned char serial = 77;
    char leaf[4096];
    mbedtls_x509write_crt_set_subject_key(&w, &k); mbedtls_x509write_crt_set_issuer_key(&w, &p->key);
    mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3); mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
    int rc = mbedtls_x509write_crt_set_subject_alternative_name(&w, &san) ||
             mbedtls_x509write_crt_set_subject_name(&w, "CN=dlp.test") || mbedtls_x509write_crt_set_issuer_name(&w, "CN=Test Root") ||
             mbedtls_x509write_crt_set_serial_raw(&w, &serial, 1) ||
             mbedtls_x509write_crt_set_validity(&w, "20200101000000", "20210101000000") ||
             mbedtls_x509write_crt_set_basic_constraints(&w, 0, -1) ||
             mbedtls_x509write_crt_pem(&w, (unsigned char *)leaf, sizeof leaf, mbedtls_ctr_drbg_random, &p->rng);
    mbedtls_x509write_crt_free(&w);
    mbedtls_pk_free(&k);
    if (rc) return -1;
    snprintf(chain, cap, "%s%s", leaf, p->pem);
    snprintf(key, kcap, "%s", kpem);
    return 0;
}

static int pki_setup(void) {
    testpki p;
    if (testpki_init(&p) != 0) return -1;
    char chain[8192], key[1024];
    int rc = 0;
    snprintf(g_root, sizeof g_root, "%s", p.pem);
    rc |= testpki_leaf(&p, "dlp.test", 0, chain, sizeof chain, key, sizeof key);
    rc |= testpki_save(g_dir, "dlp.crt", chain, g_cert, sizeof g_cert) | testpki_save(g_dir, "dlp.key", key, g_key, sizeof g_key);
    rc |= testpki_leaf(&p, "other.test", 0, chain, sizeof chain, key, sizeof key);
    rc |= testpki_save(g_dir, "other.crt", chain, g_other_cert, sizeof g_other_cert) |
          testpki_save(g_dir, "other.key", key, g_other_key, sizeof g_other_key);
    rc |= testpki_leaf(&p, "dlp.test", 1, chain, sizeof chain, key, sizeof key);
    rc |= testpki_save(g_dir, "self.crt", chain, g_self_cert, sizeof g_self_cert) |
          testpki_save(g_dir, "self.key", key, g_self_key, sizeof g_self_key);
    rc |= mint_expired(&p, chain, sizeof chain, key, sizeof key);
    rc |= testpki_save(g_dir, "old.crt", chain, g_old_cert, sizeof g_old_cert) | testpki_save(g_dir, "old.key", key, g_old_key, sizeof g_old_key);
    char tmp[700];
    rc |= testpki_save(g_dir, "root.pem", g_root, tmp, sizeof tmp);
    testpki_free(&p);
    return rc ? -1 : 0;
}

/* "dlp.test" (and its other names) resolve to the endpoint on loopback. */
static void resolve_to(int port) {
    char map[200];
    snprintf(map, sizeof map, "dlp.test=driver:127.0.0.1:%d", port);
    setenv("OPENCHIME_DEV_HARNESS_RESOLVE", map, 1);
    char err[256];
    CHECK(ocd_config_load(err, sizeof err) == 0);
}

static void resolve_none(void) {
    unsetenv("OPENCHIME_DEV_HARNESS_RESOLVE");
    char err[256];
    ocd_config_load(err, sizeof err);
}

/* A pool's configuration: the endpoint at dlp.test, the test root its anchor. */
static ocd_dlp_config pool_cfg(int timeout_ms) {
    ocd_dlp_config c;
    memset(&c, 0, sizeof c);
    c.url = "https://dlp.test/scan";
    c.secret = SECRET;
    c.anchor_pem = g_root;
    c.anchor_len = strlen(g_root);
    c.timeout_ms = timeout_ms;
    c.file_timeout_ms = timeout_ms;
    c.max_file_bytes = 1024 * 1024;
    c.workspace = "acme";
    return c;
}

static ocd_dlp_request msg_req(uint64_t tag, const char *text) {
    ocd_dlp_request r;
    memset(&r, 0, sizeof r);
    r.tag = tag;
    r.kind = OCD_DLP_MESSAGE;
    r.event = "send";
    r.channel_id = 1;
    r.author_id = 2;
    r.text = (const uint8_t *)text;
    r.text_len = strlen(text);
    return r;
}

/* One scan on a stepped pool: its result. */
static ocd_dlp_result scan(const ocd_dlp_config *c, const ocd_dlp_request *rq) {
    ocd_dlp_result r;
    memset(&r, 0, sizeof r);
    ocd_dlp *d = ocd_dlp_new(c);
    CHECK(d != NULL);
    if (!d) return r;
    CHECK(ocd_dlp_submit(d, rq) == 0);
    CHECK(ocd_dlp_step(d) == 1);
    CHECK(ocd_dlp_next(d, &r) == 1);
    ocd_dlp_stop(d);
    return r;
}

static int failed_with(const ocd_dlp_result *r, int cause) {
    if (r->verdict != OCD_DLP_FAILED || r->cause != cause)
        printf("    verdict %d cause %s, wanted failed with %s\n", r->verdict, ocd_dlp_cause_name(r->cause), ocd_dlp_cause_name(cause));
    return r->verdict == OCD_DLP_FAILED && r->cause == cause;
}

/* ---- the settings ---- */

static void dlp_env_clear(void) {
    static const char *names[] = { "OPENCHIME_DLP_URL", "OPENCHIME_DLP_SECRET", "OPENCHIME_DLP_CA", "OPENCHIME_DLP_FAILURE",
                                   "OPENCHIME_DLP_TIMEOUT_MS", "OPENCHIME_DLP_FILE_TIMEOUT_MS", "OPENCHIME_DLP_MAX_FILE_MB",
                                   "OPENCHIME_DLP_E2E", "OPENCHIME_ENROLL_URL" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) unsetenv(names[i]);
}

static void test_settings(void) {
    char err[512];
    dlp_env_clear();
    CHECK(ocd_config_load(err, sizeof err) == 0);
    const ocd_config *c = ocd_config_get();
    CHECK(c->dlp.url == NULL);                                  /* off */
    CHECK(c->dlp.failure == 0 && c->dlp.timeout_ms == 1000 && c->dlp.file_timeout_ms == 10000);
    CHECK(c->dlp.max_file_mb == 25 && c->dlp.e2e == 0);

    /* An endpoint of the operator's needs a secret, of at least 16 characters. */
    setenv("OPENCHIME_DLP_URL", "https://dlp.example.test/scan", 1);
    CHECK(ocd_config_load(err, sizeof err) != 0);
    CHECK(ocd_config_fault()->kind == OCD_CFGF_NEEDS && !strcmp(ocd_config_fault()->name, "OPENCHIME_DLP_URL") &&
          !strcmp(ocd_config_fault()->other, "OPENCHIME_DLP_SECRET"));
    setenv("OPENCHIME_DLP_SECRET", "too-short", 1);
    CHECK(ocd_config_load(err, sizeof err) != 0);
    CHECK(ocd_config_fault()->kind == OCD_CFGF_BAD_VALUE && !strcmp(ocd_config_fault()->name, "OPENCHIME_DLP_SECRET"));
    setenv("OPENCHIME_DLP_SECRET", SECRET, 1);
    CHECK(ocd_config_load(err, sizeof err) == 0);
    CHECK(c->dlp.url && !strcmp(c->dlp.url, "https://dlp.example.test/scan") && c->dlp.central == 0);

    /* https, or plain http to loopback only. */
    setenv("OPENCHIME_DLP_URL", "http://dlp.example.test/scan", 1);
    CHECK(ocd_config_load(err, sizeof err) != 0);
    CHECK(ocd_config_fault()->kind == OCD_CFGF_BAD_VALUE && !strcmp(ocd_config_fault()->name, "OPENCHIME_DLP_URL"));
    setenv("OPENCHIME_DLP_URL", "http://127.0.0.1:9/scan", 1);
    CHECK(ocd_config_load(err, sizeof err) == 0);

    /* At central's origin: signed with the enrollment key, no secret needed. */
    unsetenv("OPENCHIME_DLP_SECRET");
    setenv("OPENCHIME_ENROLL_URL", "http://127.0.0.1:9", 1);
    setenv("OPENCHIME_DLP_URL", "http://127.0.0.1:9/v1/workspace/machine/dlp", 1);
    CHECK(ocd_config_load(err, sizeof err) == 0);
    CHECK(c->dlp.central == 1);
    setenv("OPENCHIME_DLP_URL", "http://127.0.0.1:10/v1/workspace/machine/dlp", 1);   /* another port: another origin */
    CHECK(ocd_config_load(err, sizeof err) != 0);
    unsetenv("OPENCHIME_ENROLL_URL");

    /* The ranges and the words. */
    setenv("OPENCHIME_DLP_URL", "https://dlp.example.test/scan", 1);
    setenv("OPENCHIME_DLP_SECRET", SECRET, 1);
    static const struct { const char *name, *bad, *good; } r[] = {
        { "OPENCHIME_DLP_TIMEOUT_MS", "99", "5000" }, { "OPENCHIME_DLP_TIMEOUT_MS", "5001", "100" },
        { "OPENCHIME_DLP_FILE_TIMEOUT_MS", "999", "60000" }, { "OPENCHIME_DLP_FILE_TIMEOUT_MS", "60001", "1000" },
        { "OPENCHIME_DLP_MAX_FILE_MB", "0", "100" }, { "OPENCHIME_DLP_MAX_FILE_MB", "101", "1" },
        { "OPENCHIME_DLP_FAILURE", "maybe", "open" }, { "OPENCHIME_DLP_E2E", "sometimes", "refuse" },
    };
    for (size_t i = 0; i < sizeof r / sizeof r[0]; i++) {
        setenv(r[i].name, r[i].bad, 1);
        CHECK(ocd_config_load(err, sizeof err) != 0);
        CHECK(ocd_config_fault()->kind == OCD_CFGF_BAD_VALUE && !strcmp(ocd_config_fault()->name, r[i].name));
        setenv(r[i].name, r[i].good, 1);
        CHECK(ocd_config_load(err, sizeof err) == 0);
    }
    CHECK(c->dlp.failure == 1 && c->dlp.e2e == 1 && c->dlp.max_file_mb == 1);
    setenv("OPENCHIME_DLP_CA", path_in("nothing-here.pem"), 1);           /* must exist */
    CHECK(ocd_config_load(err, sizeof err) != 0);
    dlp_env_clear();
    CHECK(ocd_config_load(err, sizeof err) == 0);
}

/* ---- the request ---- */

static ocd_dlp_names names(void) {
    ocd_dlp_names n;
    memset(&n, 0, sizeof n);
    n.channel_id = 7;
    snprintf(n.channel_kind, sizeof n.channel_kind, "private");
    snprintf(n.channel_name, sizeof n.channel_name, "pay\"roll");
    n.author_id = 9;
    snprintf(n.author_name, sizeof n.author_name, "Bob");
    snprintf(n.author_email, sizeof n.author_email, "bob@example.test");
    return n;
}

static void test_message_body(void) {
    ocd_dlp_config c = pool_cfg(1000);
    ocd_dlp_names nm = names();
    const char *opts[] = { "yes", "no\nreally" };
    uint64_t att[] = { 41, 42 };
    ocd_dlp_request rq = msg_req(1, "SSN 123-45-6789\tok");
    rq.event = "edit";
    rq.thread_root = 5;
    rq.message_id = 6;
    rq.extra = opts;
    rq.n_extra = 2;
    rq.attach_ids = att;
    rq.n_attach = 2;
    size_t len = 0;
    char *b = ocd_dlp_message_body(&c, &rq, &nm, "0123456789abcdef0123456789abcdef", 1767225600123ull, &len);
    const char *want =
        "{\"version\":1,\"kind\":\"message\",\"request_id\":\"0123456789abcdef0123456789abcdef\",\"workspace\":\"acme\","
        "\"channel\":{\"id\":7,\"kind\":\"private\",\"name\":\"pay\\\"roll\"},"
        "\"author\":{\"id\":9,\"name\":\"Bob\",\"email\":\"bob@example.test\"},"
        "\"event\":\"edit\",\"thread_root\":5,\"message_id\":6,\"text\":\"SSN 123-45-6789\\tok\","
        "\"extra_text\":[\"yes\",\"no\\nreally\"],\"attachments\":[41,42],\"ts\":1767225600123}";
    CHECK(b && len == strlen(want) && !strcmp(b, want));
    if (b && strcmp(b, want)) printf("    got %s\n", b);
    /* The stand-in reads it as the contract. */
    int is_file = 1;
    CHECK(b && dlpe_check_body(b, len, &is_file) == NULL && is_file == 0);
    free(b);
}

static void test_file_body(void) {
    ocd_dlp_config c = pool_cfg(1000);
    ocd_dlp_names nm = names();
    ocd_dlp_request rq;
    memset(&rq, 0, sizeof rq);
    rq.kind = OCD_DLP_FILE;
    rq.file_id = 3;
    rq.file_size = 5;
    rq.file_name = "a.txt";
    rq.file_mime = "text/plain";
    mbedtls_sha256((const unsigned char *)"hello", 5, rq.file_sha256, 0);
    size_t len = 0;
    char *b = ocd_dlp_file_body(&c, &rq, &nm, "0123456789abcdef0123456789abcdef", 1767225600123ull, "aGVsbG8=", 8, &len);
    const char *want =
        "{\"version\":1,\"kind\":\"file\",\"request_id\":\"0123456789abcdef0123456789abcdef\",\"workspace\":\"acme\","
        "\"channel\":{\"id\":7,\"kind\":\"private\",\"name\":\"pay\\\"roll\"},"
        "\"author\":{\"id\":9,\"name\":\"Bob\",\"email\":\"bob@example.test\"},"
        "\"file\":{\"id\":3,\"name\":\"a.txt\",\"mime\":\"text/plain\",\"size\":5,"
        "\"sha256\":\"2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824\"},"
        "\"content_base64\":\"aGVsbG8=\",\"ts\":1767225600123}";
    CHECK(b && !strcmp(b, want));
    if (b && strcmp(b, want)) printf("    got %s\n", b);
    int is_file = 0;
    CHECK(b && dlpe_check_body(b, len, &is_file) == NULL && is_file == 1);
    free(b);
}

static void test_signatures(void) {
    /* The operator's: the HMAC of "v0:<ts>:<body>", as the stand-in checks it. */
    ocd_dlp_config c = pool_cfg(1000);
    const char *body = "{\"version\":1}";
    long ts = (long)ocs_clock_wall_s();
    char h[1024];
    CHECK(ocd_dlp_sign(&c, "/scan", body, strlen(body), ts, h, sizeof h) == 0);
    dlp_endpoint e;
    memset(&e, 0, sizeof e);
    snprintf(e.secret, sizeof e.secret, "%s", SECRET);
    snprintf(e.path, sizeof e.path, "/scan");
    char head[1200];
    snprintf(head, sizeof head, "POST /scan HTTP/1.1\r\n%s\r\n", h);
    CHECK(dlpe_check_sig(&e, head, body, strlen(body)) == NULL);
    CHECK(dlpe_check_sig(&e, head, "{\"version\":2}", 13) != NULL);          /* another body */
    snprintf(e.secret, sizeof e.secret, "another-secret-entirely");
    CHECK(dlpe_check_sig(&e, head, body, strlen(body)) != NULL);             /* another key */
    /* Stale either way. */
    snprintf(e.secret, sizeof e.secret, "%s", SECRET);
    CHECK(ocd_dlp_sign(&c, "/scan", body, strlen(body), ts - 301, h, sizeof h) == 0);
    snprintf(head, sizeof head, "POST /scan HTTP/1.1\r\n%s\r\n", h);
    CHECK(dlpe_check_sig(&e, head, body, strlen(body)) != NULL);

    /* Central's: the enrollment key over ARCH-85's canonical string. */
    char pk[1024], aud[128];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    ocd_dlp_config cc = pool_cfg(1000);
    cc.secret = NULL;
    cc.audience = aud;
    cc.privkey_pem = pk;
    CHECK(ocd_dlp_sign(&cc, "/v1/workspace/machine/dlp", body, strlen(body), ts, h, sizeof h) == 0);
    dlp_endpoint ce;
    memset(&ce, 0, sizeof ce);
    snprintf(ce.path, sizeof ce.path, "/v1/workspace/machine/dlp");
    snprintf(ce.audience, sizeof ce.audience, "%s", aud);
    mbedtls_pk_init(&ce.pub);
    CHECK(mbedtls_pk_parse_key(&ce.pub, (const unsigned char *)pk, strlen(pk) + 1, NULL, 0, NULL, NULL) == 0);
    ce.have_pub = 1;
    snprintf(head, sizeof head, "POST /v1/workspace/machine/dlp HTTP/1.1\r\n%s\r\n", h);
    CHECK(dlpe_check_sig(&ce, head, body, strlen(body)) == NULL);
    CHECK(dlpe_check_sig(&ce, head, "{}", 2) != NULL);
    snprintf(ce.path, sizeof ce.path, "/elsewhere");                         /* good for its path alone */
    CHECK(dlpe_check_sig(&ce, head, body, strlen(body)) != NULL);
    mbedtls_pk_free(&ce.pub);
    cc.audience = NULL;                                                      /* nothing to sign with */
    CHECK(ocd_dlp_sign(&cc, "/x", body, strlen(body), ts, h, sizeof h) != 0);
}

/* ---- the answer ---- */

static ocd_dlp_result answer(int kind, int text_sent, size_t n_extra, int status, const char *body) {
    ocd_dlp_result r;
    memset(&r, 0, sizeof r);
    ocd_dlp_read_answer(kind, text_sent, n_extra, status, body, body ? strlen(body) : 0, &r);
    return r;
}

static void test_answers(void) {
    ocd_dlp_result r;
    r = answer(OCD_DLP_MESSAGE, 1, 0, 200, "{\"verdict\":\"allow\"}");
    CHECK(r.verdict == OCD_DLP_ALLOW);
    r = answer(OCD_DLP_MESSAGE, 1, 0, 200, "{\"version\":1,\"verdict\":\"allow\",\"score\":0.2,\"labels\":[\"x\"]}");
    CHECK(r.verdict == OCD_DLP_ALLOW);                                       /* extra fields ignored */
    r = answer(OCD_DLP_MESSAGE, 1, 0, 200, "{\"verdict\":\"replace\",\"text\":\"[redacted SSN] \\u00e9\"}");
    CHECK(r.verdict == OCD_DLP_REPLACE && r.text && !strcmp(r.text, "[redacted SSN] \xc3\xa9") && r.text_len == 17);
    ocd_dlp_result_free(&r);
    r = answer(OCD_DLP_MESSAGE, 1, 2, 200, "{\"verdict\":\"replace\",\"text\":\"q\",\"extra_text\":[\"a\",\"b\"]}");
    CHECK(r.verdict == OCD_DLP_REPLACE && r.n_extra == 2 && !strcmp(r.extra[0], "a") && !strcmp(r.extra[1], "b"));
    ocd_dlp_result_free(&r);
    r = answer(OCD_DLP_MESSAGE, 0, 1, 200, "{\"verdict\":\"replace\",\"text\":\"\",\"extra_text\":[\"a\"]}");
    CHECK(r.verdict == OCD_DLP_REPLACE && r.text_len == 0);                  /* nothing sent, nothing to replace */
    ocd_dlp_result_free(&r);
    r = answer(OCD_DLP_FILE, 0, 0, 200, "{\"verdict\":\"block\",\"reason\":\"no\"}");
    CHECK(r.verdict == OCD_DLP_BLOCK && !strcmp(r.reason, "no"));
    /* A reason past 200 characters is cut at a character, not a failure. */
    char longr[1200], body[1400];
    size_t o = 0;
    for (int i = 0; i < 250; i++) { memcpy(longr + o, "\xc3\xa9", 2); o += 2; }
    longr[o] = '\0';
    snprintf(body, sizeof body, "{\"verdict\":\"block\",\"reason\":\"%s\"}", longr);
    r = answer(OCD_DLP_MESSAGE, 1, 0, 200, body);
    CHECK(r.verdict == OCD_DLP_BLOCK && strlen(r.reason) == 400);

    /* No verdict. */
    static const struct { int kind, sent; size_t n_extra; int status; const char *body; int cause; } bad[] = {
        { OCD_DLP_MESSAGE, 1, 0, 302, "{\"verdict\":\"allow\"}", OCD_DLP_F_STATUS },
        { OCD_DLP_MESSAGE, 1, 0, 400, "{\"verdict\":\"allow\"}", OCD_DLP_F_STATUS },
        { OCD_DLP_MESSAGE, 1, 0, 429, "{\"verdict\":\"allow\"}", OCD_DLP_F_STATUS },
        { OCD_DLP_MESSAGE, 1, 0, 503, "{\"verdict\":\"allow\"}", OCD_DLP_F_STATUS },
        { OCD_DLP_MESSAGE, 1, 0, 204, NULL, OCD_DLP_F_STATUS },
        { OCD_DLP_MESSAGE, 1, 0, 200, NULL, OCD_DLP_F_MALFORMED },                        /* no body */
        { OCD_DLP_MESSAGE, 1, 0, 200, "allow", OCD_DLP_F_MALFORMED },                     /* not JSON */
        { OCD_DLP_MESSAGE, 1, 0, 200, "[\"allow\"]", OCD_DLP_F_MALFORMED },               /* not an object */
        { OCD_DLP_MESSAGE, 1, 0, 200, "{\"ok\":true}", OCD_DLP_F_MALFORMED },             /* no verdict */
        { OCD_DLP_MESSAGE, 1, 0, 200, "{\"verdict\":\"quarantine\"}", OCD_DLP_F_MALFORMED },
        { OCD_DLP_MESSAGE, 1, 0, 200, "{\"verdict\":1}", OCD_DLP_F_MALFORMED },
        { OCD_DLP_MESSAGE, 1, 0, 200, "{\"version\":2,\"verdict\":\"allow\"}", OCD_DLP_F_MALFORMED },
        { OCD_DLP_MESSAGE, 1, 0, 200, "{\"verdict\":\"replace\"}", OCD_DLP_F_MALFORMED },  /* no text */
        { OCD_DLP_MESSAGE, 1, 0, 200, "{\"verdict\":\"replace\",\"text\":\"\"}", OCD_DLP_F_MALFORMED },
        { OCD_DLP_MESSAGE, 1, 0, 200, "{\"verdict\":\"replace\",\"text\":7}", OCD_DLP_F_MALFORMED },
        { OCD_DLP_MESSAGE, 1, 0, 200, "{\"verdict\":\"replace\",\"text\":\"\\u0000x\"}", OCD_DLP_F_MALFORMED },
        { OCD_DLP_MESSAGE, 1, 2, 200, "{\"verdict\":\"replace\",\"text\":\"q\",\"extra_text\":[\"a\"]}", OCD_DLP_F_MALFORMED },
        { OCD_DLP_MESSAGE, 1, 1, 200, "{\"verdict\":\"replace\",\"text\":\"q\"}", OCD_DLP_F_MALFORMED },
        { OCD_DLP_MESSAGE, 1, 1, 200, "{\"verdict\":\"replace\",\"text\":\"q\",\"extra_text\":[3]}", OCD_DLP_F_MALFORMED },
        { OCD_DLP_FILE, 0, 0, 200, "{\"verdict\":\"replace\",\"text\":\"q\"}", OCD_DLP_F_MALFORMED },
        { OCD_DLP_MESSAGE, 1, 0, 200, "{\"verdict\":\"block\"}", OCD_DLP_F_MALFORMED },     /* no reason */
        { OCD_DLP_MESSAGE, 1, 0, 200, "{\"verdict\":\"block\",\"reason\":\"\"}", OCD_DLP_F_MALFORMED },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        r = answer(bad[i].kind, bad[i].sent, bad[i].n_extra, bad[i].status, bad[i].body);
        CHECK(r.verdict == OCD_DLP_FAILED && r.cause == bad[i].cause);
        if (r.verdict != OCD_DLP_FAILED || r.cause != bad[i].cause) printf("    case %zu: %s\n", i, bad[i].body ? bad[i].body : "(none)");
        CHECK(r.text == NULL && r.n_extra == 0);
    }
    /* Invalid UTF-8, and a replacement over the message cap. */
    r = answer(OCD_DLP_MESSAGE, 1, 0, 200, "{\"verdict\":\"replace\",\"text\":\"\xc3\x28\"}");
    CHECK(r.verdict == OCD_DLP_FAILED && r.cause == OCD_DLP_F_MALFORMED);
    r = answer(OCD_DLP_MESSAGE, 1, 0, 200, "{\"verdict\":\"block\",\"reason\":\"\xed\xa0\x80\"}");   /* a surrogate */
    CHECK(r.verdict == OCD_DLP_FAILED && r.cause == OCD_DLP_F_MALFORMED);
    size_t big = OCW_MAX_BODY_SIZE + 2;
    char *bb = malloc(big + 64);
    if (bb) {
        int n = snprintf(bb, 64, "{\"verdict\":\"replace\",\"text\":\"");
        memset(bb + n, 'x', big);
        snprintf(bb + n + big, 64, "\"}");
        r = answer(OCD_DLP_MESSAGE, 1, 0, 200, bb);
        CHECK(r.verdict == OCD_DLP_FAILED && r.cause == OCD_DLP_F_MALFORMED);
        free(bb);
    }
}

/* ---- the workers against the stand-in ---- */

static int start_tls(dlp_endpoint *e, const char *cert, const char *key) {
    int rc = dlpe_start(e, cert, key, "/scan", SECRET, NULL, NULL);
    CHECK(rc == 0);
    if (rc == 0) resolve_to(e->port);
    return rc;
}

static void stop_ep(dlp_endpoint *e) {
    CHECK(dlpe_violations(e) == 0);
    dlpe_stop(e);
    resolve_none();
}

static void test_verdicts_and_kept_connection(void) {
    dlp_endpoint e;
    if (start_tls(&e, g_cert, g_key) != 0) return;
    ocd_dlp_config c = pool_cfg(2000);
    ocd_dlp *d = ocd_dlp_new(&c);
    CHECK(d != NULL);
    ocd_dlp_request a = msg_req(1, "lunch at noon");
    ocd_dlp_request b = msg_req(2, "my SSN is 123-45-6789, keep it");
    const char *opts[] = { "123-45-6789", "no" };
    ocd_dlp_request p = msg_req(3, "which SSN?");
    p.extra = opts;
    p.n_extra = 2;
    CHECK(ocd_dlp_submit(d, &a) == 0 && ocd_dlp_submit(d, &b) == 0 && ocd_dlp_submit(d, &p) == 0);
    CHECK(ocd_dlp_pending(d) == 3);
    CHECK(ocd_dlp_step(d) == 3);
    ocd_dlp_result r;
    CHECK(ocd_dlp_next(d, &r) == 1 && r.tag == 1 && r.verdict == OCD_DLP_ALLOW && strlen(r.request_id) == 32);
    CHECK(ocd_dlp_next(d, &r) == 1 && r.tag == 2 && r.verdict == OCD_DLP_REPLACE &&
          r.text && !strcmp(r.text, "my SSN is [redacted SSN], keep it"));
    ocd_dlp_result_free(&r);
    CHECK(ocd_dlp_next(d, &r) == 1 && r.tag == 3 && r.verdict == OCD_DLP_REPLACE && r.n_extra == 2 &&
          !strcmp(r.extra[0], "[redacted SSN]") && !strcmp(r.extra[1], "no"));
    ocd_dlp_result_free(&r);
    CHECK(ocd_dlp_next(d, &r) == 0);
    /* Three calls, one connection. */
    CHECK(dlpe_requests(&e) == 3 && dlpe_connections(&e) == 1);
    /* Each request was the latest's body: the text is what was given. */
    char *last = dlpe_last_body(&e);
    CHECK(last && strstr(last, "\"text\":\"which SSN?\"") && strstr(last, "\"extra_text\":[\"123-45-6789\",\"no\"]"));
    free(last);
    ocd_dlp_stop(d);
    stop_ep(&e);
}

static void test_stale_and_retry(void) {
    dlp_endpoint e;
    if (start_tls(&e, g_cert, g_key) != 0) return;
    ocd_dlp_config c = pool_cfg(2000);
    ocd_dlp *d = ocd_dlp_new(&c);
    ocd_dlp_request a = msg_req(1, "one");
    ocd_dlp_result r;

    /* The endpoint closes the kept connection between calls: a new one, and no failure. */
    dlpe_script closing = { .close_after = 1 };
    dlpe_script_add(&e, closing);
    CHECK(ocd_dlp_submit(d, &a) == 0 && ocd_dlp_step(d) == 1 && ocd_dlp_next(d, &r) == 1 && r.verdict == OCD_DLP_ALLOW);
    CHECK(ocd_dlp_submit(d, &a) == 0 && ocd_dlp_step(d) == 1 && ocd_dlp_next(d, &r) == 1 && r.verdict == OCD_DLP_ALLOW);
    CHECK(dlpe_requests(&e) == 2 && dlpe_connections(&e) == 2);

    /* The same, on the kept connection itself, with no retry to hide it: the
     * endpoint shuts its side and still reads, so a request written to it is
     * taken and never answered. The close is found before the request and a
     * new connection opened. */
    {
        dlp_endpoint pe;
        CHECK(dlpe_start(&pe, NULL, NULL, "/scan", SECRET, NULL, NULL) == 0);
        dlpe_script half = { .half_close = 1 };
        dlpe_script_add(&pe, half);
        char url[80];
        snprintf(url, sizeof url, "http://127.0.0.1:%d/scan", pe.port);
        ocd_https_keep *k = ocd_https_keep_new(NULL, 0, 0);
        for (int i = 0; i < 2; i++) {
            ocd_dlp_config hc = pool_cfg(2000);
            const char *body = "{}";
            char h[1024], err[200];
            CHECK(ocd_dlp_sign(&hc, "/scan", body, 2, (long)ocs_clock_wall_s(), h, sizeof h) == 0);
            ocd_https_resp hr;
            int cause = 0;
            int krc = ocd_https_keep_post(k, url, "application/json", body, 2, h, ocs_clock_real_ns() + 2000000000ull,
                                          &hr, &cause, err, sizeof err);
            CHECK(krc == 0);
            if (krc == 0) ocd_https_resp_free(&hr);
            dlpe_sleep_ms(20);                           /* the endpoint's close, arrived */
        }
        CHECK(ocd_https_keep_connects(k) == 2);
        ocd_https_keep_free(k);
        pthread_mutex_lock(&pe.mu);
        pe.violations = 0;                               /* "{}" is no request: the stand-in said so, as meant */
        pthread_mutex_unlock(&pe.mu);
        dlpe_stop(&pe);
    }

    /* Closed mid-call: a failure, retried once, and the retry answers. */
    dlpe_reset_seen(&e);
    dlpe_script gone = { .no_answer = 1 };
    dlpe_script_add(&e, gone);
    CHECK(ocd_dlp_submit(d, &a) == 0 && ocd_dlp_step(d) == 1 && ocd_dlp_next(d, &r) == 1 && r.verdict == OCD_DLP_ALLOW);
    CHECK(dlpe_requests(&e) == 2);

    /* Both fail: no verdict. */
    dlpe_reset_seen(&e);
    dlpe_script_add(&e, gone);
    dlpe_script_add(&e, gone);
    CHECK(ocd_dlp_submit(d, &a) == 0 && ocd_dlp_step(d) == 1 && ocd_dlp_next(d, &r) == 1);
    CHECK(failed_with(&r, OCD_DLP_F_IO) && dlpe_requests(&e) == 2);

    /* A status is retried too; the retry's answer is the one taken. */
    dlpe_reset_seen(&e);
    dlpe_script s503 = { .status = 503, .body = "busy" };
    dlpe_script_add(&e, s503);
    CHECK(ocd_dlp_submit(d, &a) == 0 && ocd_dlp_step(d) == 1 && ocd_dlp_next(d, &r) == 1 && r.verdict == OCD_DLP_ALLOW);
    CHECK(dlpe_requests(&e) == 2);
    ocd_dlp_stop(d);

    /* Too little of the budget left to try again: one call, then the failure. */
    dlpe_reset_seen(&e);
    ocd_dlp_config tight = pool_cfg(300);
    dlpe_script late503 = { .status = 503, .body = "busy", .delay_ms = 230 };
    dlpe_script_add(&e, late503);
    ocd_dlp_result t = scan(&tight, &a);
    CHECK(failed_with(&t, OCD_DLP_F_STATUS) && t.status == 503 && dlpe_requests(&e) == 1);
    stop_ep(&e);
}

static void test_time(void) {
    dlp_endpoint e;
    if (start_tls(&e, g_cert, g_key) != 0) return;
    ocd_dlp_config c = pool_cfg(300);
    ocd_dlp_request a = msg_req(1, "one");
    /* No answer within the budget. */
    dlpe_script slow = { .delay_ms = 500 };
    dlpe_script_add(&e, slow);
    uint64_t t0 = ocs_clock_real_ns();
    ocd_dlp_result r = scan(&c, &a);
    uint64_t took = (ocs_clock_real_ns() - t0) / 1000000u;
    CHECK(failed_with(&r, OCD_DLP_F_TIMEOUT) && took >= 290 && took < 450);
    if (took < 290 || took >= 450) printf("    took %llu ms\n", (unsigned long long)took);
    /* Headers in time, a body that trickles past it. */
    dlpe_reset_seen(&e);
    dlpe_script trickle = { .trickle_ms = 40, .body = "{\"verdict\":\"allow\",\"padding\":\"xxxxxxxxxx\"}" };
    dlpe_script_add(&e, trickle);
    r = scan(&c, &a);
    CHECK(failed_with(&r, OCD_DLP_F_TIMEOUT));
    /* An answer arriving just after the deadline is never applied: a block late is a timeout. */
    dlpe_reset_seen(&e);
    dlpe_script late = { .delay_ms = 320, .body = "{\"verdict\":\"block\",\"reason\":\"late\"}" };
    dlpe_script_add(&e, late);
    r = scan(&c, &a);
    CHECK(failed_with(&r, OCD_DLP_F_TIMEOUT) && r.reason[0] == '\0');
    stop_ep(&e);
}

static void test_tls(void) {
    ocd_dlp_request a = msg_req(1, "one");
    ocd_dlp_config c = pool_cfg(1000);
    struct { const char *cert, *key; } bad[] = {
        { g_self_cert, g_self_key },      /* not issued by the anchor */
        { g_other_cert, g_other_key },    /* names another host */
        { g_old_cert, g_old_key },        /* expired */
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        dlp_endpoint e;
        if (start_tls(&e, bad[i].cert, bad[i].key) != 0) continue;
        ocd_dlp_result r = scan(&c, &a);
        CHECK(failed_with(&r, OCD_DLP_F_TLS));
        CHECK(dlpe_requests(&e) == 0);                  /* nothing was sent */
        stop_ep(&e);
    }
    /* The anchor is the only root: the built-in ones do not stand in for it. */
    dlp_endpoint e;
    if (start_tls(&e, g_cert, g_key) == 0) {
        ocd_dlp_config none = c;
        const char *other = testpki_self_cert();
        none.anchor_pem = other;
        none.anchor_len = strlen(other);
        ocd_dlp_result r = scan(&none, &a);
        CHECK(failed_with(&r, OCD_DLP_F_TLS));
        stop_ep(&e);
    }
    /* A handshake that never comes. */
    if (start_tls(&e, g_cert, g_key) == 0) {
        e.stall_tls = 1;
        ocd_dlp_config tight = pool_cfg(300);
        ocd_dlp_result r = scan(&tight, &a);
        CHECK(failed_with(&r, OCD_DLP_F_TIMEOUT));
        stop_ep(&e);
    }
}

static void test_connection_failures(void) {
    ocd_dlp_request a = msg_req(1, "one");
    ocd_dlp_config c = pool_cfg(1000);
    /* Refused: nothing listens there. */
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t sl = sizeof sa;
    CHECK(bind(fd, (struct sockaddr *)&sa, sizeof sa) == 0 && getsockname(fd, (struct sockaddr *)&sa, &sl) == 0);
    int dead = ntohs(sa.sin_port);
    close(fd);
    resolve_to(dead);
    ocd_dlp_result r = scan(&c, &a);
    CHECK(failed_with(&r, OCD_DLP_F_CONNECT));
    /* A name that does not resolve. */
    ocd_dlp_config nowhere = c;
    nowhere.url = "https://nowhere.test/scan";
    r = scan(&nowhere, &a);
    CHECK(failed_with(&r, OCD_DLP_F_CONNECT));
    resolve_none();

    /* Connecting slower than the budget: a listener whose backlog is full. */
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sl = sizeof sa;
    CHECK(bind(lfd, (struct sockaddr *)&sa, sizeof sa) == 0 && listen(lfd, 0) == 0 &&
          getsockname(lfd, (struct sockaddr *)&sa, &sl) == 0);
    int fill[8], nfill = 0;
    for (; nfill < 8; nfill++) {
        fill[nfill] = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        int rc = connect(fill[nfill], (struct sockaddr *)&sa, sizeof sa);
        struct pollfd pf = { fill[nfill], POLLOUT, 0 };
        if (rc != 0 && poll(&pf, 1, 100) <= 0) { nfill++; break; }   /* this one hangs: the backlog is full */
    }
    resolve_to(ntohs(sa.sin_port));
    ocd_dlp_config tight = pool_cfg(300);
    uint64_t t0 = ocs_clock_real_ns();
    r = scan(&tight, &a);
    uint64_t took = (ocs_clock_real_ns() - t0) / 1000000u;
    CHECK(failed_with(&r, OCD_DLP_F_TIMEOUT) && took < 600);
    for (int i = 0; i < nfill; i++) close(fill[i]);
    close(lfd);
    resolve_none();

    /* Reset before an answer, and reset half-way through one. */
    dlp_endpoint e;
    if (start_tls(&e, g_cert, g_key) != 0) return;
    dlpe_script rst = { .reset = 1 }, half = { .reset_mid = 1 };
    dlpe_script_add(&e, rst); dlpe_script_add(&e, rst);
    r = scan(&c, &a);
    CHECK(failed_with(&r, OCD_DLP_F_IO));
    dlpe_reset_seen(&e);
    dlpe_script_add(&e, half); dlpe_script_add(&e, half);
    r = scan(&c, &a);
    CHECK(failed_with(&r, OCD_DLP_F_IO));
    stop_ep(&e);
}

static void test_http_failures(void) {
    ocd_dlp_request a = msg_req(1, "one");
    ocd_dlp_config c = pool_cfg(1000);
    dlp_endpoint e;
    if (start_tls(&e, g_cert, g_key) != 0) return;
    static const int statuses[] = { 301, 302, 400, 401, 403, 404, 429, 500, 502, 503 };
    for (size_t i = 0; i < sizeof statuses / sizeof statuses[0]; i++) {
        dlpe_reset_seen(&e);
        dlpe_script s = { .status = statuses[i], .body = "{\"verdict\":\"allow\"}",
                          .headers = statuses[i] == 429 ? "Retry-After: 1\r\n" :
                                     statuses[i] < 400 ? "Location: https://dlp.test/elsewhere\r\n" : NULL };
        dlpe_script_add(&e, s); dlpe_script_add(&e, s);
        ocd_dlp_result r = scan(&c, &a);
        CHECK(failed_with(&r, OCD_DLP_F_STATUS) && r.status == statuses[i]);
        CHECK(dlpe_requests(&e) == 2);                  /* tried once more, never followed elsewhere */
    }
    struct { dlpe_script s; int cause; } cases[] = {
        { { .body = "" }, OCD_DLP_F_MALFORMED },                                        /* 200, empty */
        { { .chunked_cut = 1, .body = "{\"verdict\":\"allow\"}" }, OCD_DLP_F_IO },      /* chunked, cut */
        { { .cl_more = 10, .body = "{\"verdict\":\"allow\"}" }, OCD_DLP_F_IO },         /* shorter than it said */
        { { .cl_less = 5, .body = "{\"verdict\":\"allow\"}xxxxx" }, OCD_DLP_F_IO },     /* longer than it said */
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dlpe_reset_seen(&e);
        dlpe_script_add(&e, cases[i].s); dlpe_script_add(&e, cases[i].s);
        ocd_dlp_result r = scan(&c, &a);
        CHECK(failed_with(&r, cases[i].cause));
    }
    /* Over the answer cap. */
    char *huge = malloc(OCD_DLP_ANSWER_MAX + 64);
    if (huge) {
        int n = snprintf(huge, 64, "{\"verdict\":\"allow\",\"pad\":\"");
        memset(huge + n, 'x', OCD_DLP_ANSWER_MAX);
        snprintf(huge + n + OCD_DLP_ANSWER_MAX, 64, "\"}");
        dlpe_reset_seen(&e);
        dlpe_script s = { .body = huge };
        dlpe_script_add(&e, s); dlpe_script_add(&e, s);
        ocd_dlp_result r = scan(&c, &a);
        CHECK(failed_with(&r, OCD_DLP_F_TOO_LARGE));
    }
    /* A whole answer framed by its close alone is read. */
    dlpe_reset_seen(&e);
    dlpe_script nolen = { .no_length = 1, .body = "{\"verdict\":\"allow\"}" };
    dlpe_script_add(&e, nolen);
    ocd_dlp_result r = scan(&c, &a);
    CHECK(r.verdict == OCD_DLP_ALLOW);
    stop_ep(&e);
    free(huge);
}

/* A slow scan holds back no other: with two workers, the quick one's verdict comes first. */
static void test_concurrency_and_queue(void) {
    dlp_endpoint e;
    if (start_tls(&e, g_cert, g_key) != 0) return;
    ocd_dlp_config c = pool_cfg(2000);
    c.workers = 2;
    ocd_dlp *d = ocd_dlp_start(&c);
    CHECK(d != NULL);
    dlpe_script slow = { .delay_ms = 400 };
    dlpe_script_add(&e, slow);
    ocd_dlp_request a = msg_req(1, "slow one");
    CHECK(ocd_dlp_submit(d, &a) == 0);
    for (int i = 0; i < 100 && dlpe_requests(&e) < 1; i++) dlpe_sleep_ms(5);   /* the slow one is with the endpoint */
    ocd_dlp_request b = msg_req(2, "quick one");
    CHECK(ocd_dlp_submit(d, &b) == 0);
    ocd_dlp_result r[2];
    int got = 0;
    for (int i = 0; i < 300 && got < 2; i++) {
        if (ocd_dlp_next(d, &r[got])) got++;
        else dlpe_sleep_ms(5);
    }
    CHECK(got == 2 && r[0].tag == 2 && r[1].tag == 1);
    ocd_dlp_stop(d);

    /* The queue full: refused at once. */
    ocd_dlp_config q = pool_cfg(2000);
    q.queue_max = 2;
    d = ocd_dlp_new(&q);
    CHECK(ocd_dlp_submit(d, &a) == 0 && ocd_dlp_submit(d, &a) == 0 && ocd_dlp_submit(d, &a) != 0);
    ocd_dlp_stop(d);

    /* Stopping with a call under way cuts it short. */
    dlpe_reset_seen(&e);
    dlpe_script stuck = { .delay_ms = 3000 };
    dlpe_script_add(&e, stuck);
    d = ocd_dlp_start(&c);
    CHECK(ocd_dlp_submit(d, &a) == 0);
    for (int i = 0; i < 100 && dlpe_requests(&e) < 1; i++) dlpe_sleep_ms(5);
    uint64_t t0 = ocs_clock_real_ns();
    ocd_dlp_stop(d);
    CHECK((ocs_clock_real_ns() - t0) / 1000000u < 1000);
    stop_ep(&e);
}

static void test_files(void) {
    dlp_endpoint e;
    if (start_tls(&e, g_cert, g_key) != 0) return;
    char blobs[700];
    snprintf(blobs, sizeof blobs, "%s/blobs", g_dir);
    ocs_mkdir(blobs);
    ocd_blobstore *bs = ocd_blobstore_open(blobs, NULL);
    CHECK(bs != NULL);
    const char *clean = "quarterly numbers, nothing else", *dirty = "employee 123-45-6789 on file";
    ocd_blob_writer *w = ocd_blob_put_begin(bs, "f1", strlen(clean));
    CHECK(w && ocd_blob_put_chunk(w, clean, strlen(clean)) == 0 && ocd_blob_put_commit(w) == 0);
    w = ocd_blob_put_begin(bs, "f2", strlen(dirty));
    CHECK(w && ocd_blob_put_chunk(w, dirty, strlen(dirty)) == 0 && ocd_blob_put_commit(w) == 0);
    ocd_dlp_config c = pool_cfg(2000);
    c.blobs = bs;
    ocd_dlp_request f;
    memset(&f, 0, sizeof f);
    f.tag = 1; f.kind = OCD_DLP_FILE; f.channel_id = 1; f.author_id = 2; f.file_id = 11;
    f.file_key = "f1"; f.file_name = "q.txt"; f.file_mime = "text/plain"; f.file_size = strlen(clean);
    mbedtls_sha256((const unsigned char *)clean, strlen(clean), f.file_sha256, 0);
    ocd_dlp_result r = scan(&c, &f);
    CHECK(r.verdict == OCD_DLP_ALLOW);
    f.file_key = "f2"; f.file_size = strlen(dirty);
    mbedtls_sha256((const unsigned char *)dirty, strlen(dirty), f.file_sha256, 0);
    r = scan(&c, &f);
    CHECK(r.verdict == OCD_DLP_BLOCK && strstr(r.reason, "Social Security"));
    /* Over the cap: no request at all. */
    dlpe_reset_seen(&e);
    ocd_dlp_config small = c;
    small.max_file_bytes = 10;
    r = scan(&small, &f);
    CHECK(failed_with(&r, OCD_DLP_F_FILE_SIZE) && dlpe_requests(&e) == 0);
    /* Its bytes gone. */
    f.file_key = "f3";
    r = scan(&c, &f);
    CHECK(failed_with(&r, OCD_DLP_F_FILE_READ));
    /* The memory budget not granted within the file's time. */
    ocd_heavy *h = ocd_heavy_new(1024);
    ocd_heavy_ask held;
    memset(&held, 0, sizeof held);
    CHECK(ocd_heavy_ask_for(h, &held, OCD_HEAVY_STT, 512) == 1);
    ocd_dlp_config tight = pool_cfg(200);
    tight.blobs = bs;
    tight.heavy = h;
    f.file_key = "f1"; f.file_size = strlen(clean);
    mbedtls_sha256((const unsigned char *)clean, strlen(clean), f.file_sha256, 0);
    r = scan(&tight, &f);
    CHECK(failed_with(&r, OCD_DLP_F_MEMORY));
    ocd_heavy_release(h, &held);
    r = scan(&tight, &f);
    CHECK(r.verdict == OCD_DLP_ALLOW);                  /* granted once nothing holds it */
    ocd_heavy_status hs;
    ocd_heavy_status_get(h, &hs);
    CHECK(hs.held == 0);                                /* and given back */
    ocd_heavy_free(h);
    ocd_blobstore_close(bs);
    stop_ep(&e);
}

/* The stand-in's own hold on the contract: a request that breaks it is refused
 * and counted, so a daemon that drifted from DLP.md fails its tests. */
static int post_raw(dlp_endpoint *e, const char *body, long ts, const char *secret, int *status) {
    (void)e;
    ocd_dlp_config c = pool_cfg(2000);
    c.secret = secret;
    char h[1024];
    if (ocd_dlp_sign(&c, "/scan", body, strlen(body), ts, h, sizeof h) != 0) return -1;
    ocd_https_keep *k = ocd_https_keep_new(g_root, strlen(g_root), 0);
    ocd_https_resp r;
    int cause = 0;
    char err[200];
    int rc = ocd_https_keep_post(k, "https://dlp.test/scan", "application/json", body, strlen(body), h,
                                 ocs_clock_real_ns() + 2000000000ull, &r, &cause, err, sizeof err);
    if (rc == 0) { *status = r.status; ocd_https_resp_free(&r); }
    ocd_https_keep_free(k);
    return rc;
}

static void test_stand_in_holds_the_contract(void) {
    dlp_endpoint e;
    if (start_tls(&e, g_cert, g_key) != 0) return;
    const char *good =
        "{\"version\":1,\"kind\":\"message\",\"request_id\":\"0123456789abcdef0123456789abcdef\",\"workspace\":\"\","
        "\"channel\":{\"id\":1,\"kind\":\"public\",\"name\":\"general\"},\"author\":{\"id\":2,\"name\":\"a\",\"email\":\"\"},"
        "\"event\":\"send\",\"thread_root\":0,\"message_id\":0,\"text\":\"hi\",\"extra_text\":[],\"attachments\":[],\"ts\":1}";
    long now = (long)ocs_clock_wall_s();
    int status = 0;
    CHECK(post_raw(&e, good, now, SECRET, &status) == 0 && status == 200 && dlpe_violations(&e) == 0);
    struct { const char *body; long skew; const char *secret; } bad[] = {
        { "{\"version\":1,\"kind\":\"message\"}", 0, SECRET },                                   /* fields missing */
        { "{\"version\":1,\"kind\":\"message\",\"request_id\":\"0123456789abcdef0123456789abcdef\",\"workspace\":\"\","
          "\"channel\":{\"id\":\"1\",\"kind\":\"public\",\"name\":\"general\"},\"author\":{\"id\":2,\"name\":\"a\",\"email\":\"\"},"
          "\"event\":\"send\",\"thread_root\":0,\"message_id\":0,\"text\":\"hi\",\"extra_text\":[],\"attachments\":[],\"ts\":1}", 0, SECRET },   /* a wrong type */
        { NULL, 0, "not-the-secret-at-all" },                                                    /* a bad signature */
        { NULL, -400, SECRET },                                                                  /* a stale timestamp */
        { "{\"version\":1,\"kind\":\"file\",\"request_id\":\"0123456789abcdef0123456789abcdef\",\"workspace\":\"\","
          "\"channel\":{\"id\":1,\"kind\":\"public\",\"name\":\"general\"},\"author\":{\"id\":2,\"name\":\"a\",\"email\":\"\"},"
          "\"file\":{\"id\":3,\"name\":\"a\",\"mime\":\"text/plain\",\"size\":5,"
          "\"sha256\":\"0000000000000000000000000000000000000000000000000000000000000000\"},"
          "\"content_base64\":\"aGVsbG8=\",\"ts\":1}", 0, SECRET },                              /* bytes that are not the file's */
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        dlpe_reset_seen(&e);
        status = 0;
        CHECK(post_raw(&e, bad[i].body ? bad[i].body : good, now + bad[i].skew, bad[i].secret, &status) == 0);
        CHECK(status == 400);
        pthread_mutex_lock(&e.mu);
        int v = e.violations;
        e.violations = 0;                               /* counted, as meant: not this test's failure */
        pthread_mutex_unlock(&e.mu);
        CHECK(v == 1);
    }
    dlpe_reset_seen(&e);
    stop_ep(&e);
}

/* An upload held back from the store behind a cache until released. */
static void test_held_upload(void) {
    char dir[700];
    snprintf(dir, sizeof dir, "%s/cache", g_dir);
    ocs_mkdir(dir);
    ocd_s3_config s3;
    memset(&s3, 0, sizeof s3);
    s3.endpoint = "http://127.0.0.1:9"; s3.bucket = "bkt"; s3.access_key = "AKIDEXAMPLE";
    s3.secret_key = "SECRETEXAMPLEKEY"; s3.region = "us-east-1";
    ocd_blobstore *bs = ocd_blobstore_open_stepped(dir, &s3);
    CHECK(bs != NULL);
    if (!bs) return;
    ocd_blob_writer *w = ocd_blob_put_begin_held(bs, "a01", 5);
    CHECK(w && ocd_blob_put_chunk(w, "hello", 5) == 0 && ocd_blob_put_commit(w) == 0);
    ocd_blob_cache_stats st;
    CHECK(ocd_blobstore_cache_stats(bs, &st) == 0 && st.pending_count == 0 && st.queued == 0);
    /* Readable here while held: the check reads it. */
    uint64_t size = 0;
    ocd_blob_reader *r = ocd_blob_get_begin(bs, "a01", &size);
    CHECK(r && size == 5);
    ocd_blob_get_close(r);
    CHECK(ocd_blob_release(bs, "a01") == 0);
    CHECK(ocd_blobstore_cache_stats(bs, &st) == 0 && st.pending_count == 1 && st.pending_bytes == 5);
    /* Refused, it is deleted and never queued. */
    w = ocd_blob_put_begin_held(bs, "a02", 3);
    CHECK(w && ocd_blob_put_chunk(w, "abc", 3) == 0 && ocd_blob_put_commit(w) == 0);
    CHECK(ocd_blob_delete(bs, "a02") == 0);
    CHECK(ocd_blob_release(bs, "a02") != 0);
    ocd_blobstore_close(bs);
    /* A store with no cache: held is as any write, and release is nothing. */
    bs = ocd_blobstore_open(dir, NULL);
    w = ocd_blob_put_begin_held(bs, "a03", 1);
    CHECK(w && ocd_blob_put_chunk(w, "x", 1) == 0 && ocd_blob_put_commit(w) == 0 && ocd_blob_release(bs, "a03") == 0);
    ocd_blobstore_close(bs);
}

int run_dlp_tests(void) {
    printf("test_dlp: the settings, the request and both signatures, every answer, the workers against the "
           "stand-in endpoint (kept connections, the retry, the budget, every failure), the stand-in's contract, held uploads\n");
    if (oc_test_mkdtemp("dlp", g_dir, sizeof g_dir) != 0 || pki_setup() != 0) {
        printf("  FAIL could not set up\n");
        return 1;
    }
    test_settings();
    test_message_body();
    test_file_body();
    test_signatures();
    test_answers();
    test_verdicts_and_kept_connection();
    test_stale_and_retry();
    test_time();
    test_tls();
    test_connection_failures();
    test_http_failures();
    test_concurrency_and_queue();
    test_files();
    test_stand_in_holds_the_contract();
    test_held_upload();
    oc_test_rmtree(g_dir);
    return failures;
}
