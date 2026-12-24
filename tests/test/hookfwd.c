/* Webhook forwarding (ocd/hookfwd.h): the contract's messages, and the worker
 * against a stand-in for central on loopback -- the hello, ready, requests
 * handed on and answered by id, other paths, other types, pings, and the close
 * codes that stop it. What a forwarded post does once handed on is the netloop
 * suite's. */

#include "check.h"
#include "fakecentral.h"
#include "ocd/enroll.h"
#include "ocd/hookfwd.h"
#include "ocs/clock.h"

#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>

static char g_key[2048], g_aud[128];

/* Whether `sig_b64` is the key's signature over the contract's string. */
static int signature_ok(const char *aud, const char *nonce, const char *sig_b64) {
    char line[512];
    unsigned char hash[32], sig[256];
    size_t sl = 0;
    int n = snprintf(line, sizeof line, "openchime-hooks-v1|%s|%s", aud, nonce);
    if (mbedtls_sha256((const unsigned char *)line, (size_t)n, hash, 0) != 0 ||
        mbedtls_base64_decode(sig, sizeof sig, &sl, (const unsigned char *)sig_b64, strlen(sig_b64)) != 0) return 0;
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    int ok = mbedtls_pk_parse_key(&pk, (const unsigned char *)g_key, strlen(g_key) + 1, NULL, 0, NULL, NULL) == 0 &&
             mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, hash, 0, sig, sl) == 0;
    mbedtls_pk_free(&pk);
    return ok;
}

static const char *field(const char *json, const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    out[0] = 0;
    if (p) { p += strlen(pat); snprintf(out, cap, "%.*s", (int)strcspn(p, "\""), p); }
    return out;
}

static void test_codec(void) {
    CHECK(ocd_enroll_generate(g_key, sizeof g_key, g_aud, sizeof g_aud) == 0);
    char hello[512], sig[256], a[128];
    const char *nonce = "N0nce_abcdefghijklmnopqrstuvwxyz0123456789AB";
    CHECK(ocd_hookfwd_hello(hello, sizeof hello, g_aud, g_key, nonce) > 0);
    CHECK(strstr(hello, "\"type\":\"hello\"") && !strcmp(field(hello, "audienceId", a, sizeof a), g_aud));
    CHECK(signature_ok(g_aud, nonce, field(hello, "signature", sig, sizeof sig)));
    CHECK(!signature_ok(g_aud, "another-nonce", sig));

    ocd_hookfwd_msg m;
    CHECK(ocd_hookfwd_parse("{\"type\":\"challenge\",\"nonce\":\"abc\"}", 35, &m) == OCD_HOOKFWD_MSG_CHALLENGE && !strcmp(m.nonce, "abc"));
    ocd_hookfwd_msg_free(&m);
    CHECK(ocd_hookfwd_parse("{\"type\":\"ready\",\"mail_domain\":\"x\"}", 34, &m) == OCD_HOOKFWD_MSG_READY);
    ocd_hookfwd_msg_free(&m);
    /* A request: repeated headers, a query string, a body. */
    const char *rq = "{\"type\":\"request\",\"id\":\"r1\",\"method\":\"POST\",\"path\":\"/webhook/abc?x=1\","
                     "\"headers\":[[\"X-A\",\"1\"],[\"X-A\",\"2\"],[\"content-type\",\"application/json\"]],"
                     "\"body\":\"eyJ0ZXh0IjoiaGkifQ==\"}";
    CHECK(ocd_hookfwd_parse(rq, strlen(rq), &m) == OCD_HOOKFWD_MSG_REQUEST && !strcmp(m.id, "r1") &&
          !strcmp(m.path, "/webhook/abc?x=1") && !strcmp(m.ctype, "application/json") && m.body_len == 13 &&
          !memcmp(m.body, "{\"text\":\"hi\"}", 13));
    ocd_hookfwd_msg_free(&m);
    /* An empty body; no headers at all. */
    const char *rq2 = "{\"type\":\"request\",\"id\":\"r2\",\"method\":\"POST\",\"path\":\"/webhook/abc\",\"headers\":[],\"body\":\"\"}";
    CHECK(ocd_hookfwd_parse(rq2, strlen(rq2), &m) == OCD_HOOKFWD_MSG_REQUEST && m.body_len == 0);
    ocd_hookfwd_msg_free(&m);
    /* Malformed: dropped. */
    CHECK(ocd_hookfwd_parse("{\"type\":\"request\",\"id\":\"r3\"}", 27, &m) == OCD_HOOKFWD_MSG_BAD);
    CHECK(ocd_hookfwd_parse("{\"type\":\"request\",\"id\":\"r4\",\"path\":\"/x\",\"body\":\"!!!\"}", 51, &m) == OCD_HOOKFWD_MSG_BAD);
    CHECK(ocd_hookfwd_parse("not json", 8, &m) == OCD_HOOKFWD_MSG_BAD);
    CHECK(ocd_hookfwd_parse("{\"type\":\"mail\",\"x\":1}", 21, &m) == OCD_HOOKFWD_MSG_OTHER && !strcmp(m.type, "mail"));
    ocd_hookfwd_msg_free(&m);

    /* An answer: its status, Content-Type and no other header, the body base64. */
    size_t n = 0;
    char *r = ocd_hookfwd_response("r1", 200, "application/json", "{\"ok\":true}", 11, &n);
    char body[64];
    CHECK(r && n == strlen(r) && strstr(r, "\"id\":\"r1\"") && strstr(r, "\"status\":200") &&
          strstr(r, "[\"Content-Type\",\"application/json\"]") && !strcasestr(r, "content-length") &&
          fc_answer_body(r, body, sizeof body) == 0 && !strcmp(body, "{\"ok\":true}"));
    free(r);
    r = ocd_hookfwd_response("r9", 700, NULL, NULL, 0, &n);
    CHECK(r && strstr(r, "\"status\":502"));                         /* out of range */
    free(r);
    CHECK(ocd_hookfwd_hop_header("Connection") && ocd_hookfwd_hop_header("content-length") &&
          ocd_hookfwd_hop_header("Transfer-Encoding") && !ocd_hookfwd_hop_header("Content-Type"));
}

static char g_mail[256], g_ready[256];
static void on_ready(void *ctx, const char *json, size_t len) {
    (void)ctx;
    snprintf(g_ready, sizeof g_ready, "%.*s", (int)len, json);
}
static void on_mail(void *ctx, const char *json, size_t len) {
    (void)ctx;
    snprintf(g_mail, sizeof g_mail, "%.*s", (int)len, json);
}

/* The next request the worker hands the net thread, its eventfd saying one waits. */
static void take(ocd_hookfwd *h, ocd_hookfwd_req *out) {
    while (!ocd_hookfwd_take(h, out)) {
        struct pollfd pf = { ocd_hookfwd_eventfd(h), POLLIN, 0 };
        uint64_t cnt;
        if (poll(&pf, 1, -1) > 0 && read(pf.fd, &cnt, sizeof cnt) < 0) continue;
    }
}

/* Everything sent before this has been handled: the worker reads in order, and
 * answers a ping when it reaches it. */
static int handled(fakecentral *f) {
    char m[64];
    return fc_send(f, 0x9, "sync", 4) == 0 && fc_recv(f, m, sizeof m) == 0xA;
}

static void test_worker(void) {
    fakecentral f;
    char url[64], path[128], m[8192], nonce[] = "abcdefghijklmnopqrstuvwxyz0123456789ABCDEFG", sig[256], a[128];
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    CHECK(fc_listen(&f) == 0);
    snprintf(url, sizeof url, "http://127.0.0.1:%d", f.port);
    CHECK(ocd_hookfwd_on("mail", on_mail, NULL) == 0 && ocd_hookfwd_on("ready", on_ready, NULL) == 0);
    /* The log, while the worker runs: what it says of each request. */
    fflush(stderr);
    char logp[] = "/tmp/oc-hookfwd-log-XXXXXX";
    int lfd = mkstemp(logp), saved = dup(2);
    CHECK(lfd >= 0 && saved >= 0);
    dup2(lfd, 2);

    ocd_hookfwd *h = ocd_hookfwd_start(url, g_aud, g_key);
    CHECK(h != NULL);
    if (!h) { dup2(saved, 2); fc_close(&f); return; }
    CHECK(fc_accept(&f, path, sizeof path) == 0 && !strcmp(path, "/v1/workspace/machine/hooks/connect"));
    /* Nothing is said before the challenge: the first it says is a ping's pong. */
    CHECK(handled(&f));
    char ch[128];
    snprintf(ch, sizeof ch, "{\"type\":\"challenge\",\"nonce\":\"%s\"}", nonce);
    CHECK(fc_text(&f, ch) == 0 && fc_recv_text(&f, m, sizeof m) == 0);
    CHECK(strstr(m, "\"type\":\"hello\"") && !strcmp(field(m, "audienceId", a, sizeof a), g_aud) &&
          signature_ok(g_aud, nonce, field(m, "signature", sig, sizeof sig)));
    /* A request before ready is not taken. */
    ocd_hookfwd_req fr;
    CHECK(fc_request(&f, "early", "POST", "/webhook/abc", "application/json", "{}") == 0);
    CHECK(fc_text(&f, "{\"type\":\"ready\",\"mail_domain\":\"hooks.example\",\"mail_alias\":\"acme\"}") == 0);
    CHECK(handled(&f) && !ocd_hookfwd_take(h, &fr));
    ocd_hookfwd_wait_state(h, OCD_HOOKFWD_READY);
    char v[64];
    CHECK(ocd_hookfwd_ready_field(h, "mail_domain", v, sizeof v) == 0 && !strcmp(v, "hooks.example"));
    CHECK(strstr(g_ready, "\"mail_alias\":\"acme\"") != NULL);    /* and to whoever wants it, as it came */

    /* Two webhooks in flight, answered in the other order, each by its id. */
    CHECK(fc_request(&f, "q1", "POST", "/webhook/secret-path-1?a=b", "application/json", "{\"text\":\"secret-body-1\"}") == 0);
    CHECK(fc_request(&f, "q2", "POST", "/webhook/secret-path-2", "text/plain", "secret-body-2") == 0);
    ocd_hookfwd_req r1, r2;
    take(h, &r1);
    take(h, &r2);
    CHECK(!strcmp(r1.path, "/webhook/secret-path-1?a=b") && !strcmp(r1.ctype, "application/json") &&
          r1.body_len == 24 && !memcmp(r1.body, "{\"text\":\"secret-body-1\"}", 24));
    CHECK(!strcmp(r2.path, "/webhook/secret-path-2") && !strcmp(r2.ctype, "text/plain"));
    ocd_hookfwd_answer(h, r2.seq | OCD_HOOKFWD_CONN_BIT, 429, "text/plain", "rate limited\n", 13);
    ocd_hookfwd_answer(h, r1.seq | OCD_HOOKFWD_CONN_BIT, 200, "application/json", "{\"ok\":true}", 11);
    char id[32], body[64];
    CHECK(fc_recv_text(&f, m, sizeof m) == 0 && !strcmp(field(m, "id", id, sizeof id), "q2") && strstr(m, "\"status\":429"));
    CHECK(fc_recv_text(&f, m, sizeof m) == 0 && !strcmp(field(m, "id", id, sizeof id), "q1") && strstr(m, "\"status\":200") &&
          fc_answer_body(m, body, sizeof body) == 0 && !strcmp(body, "{\"ok\":true}"));
    ocd_hookfwd_req_free(&r1); ocd_hookfwd_req_free(&r2);
    /* Another path, or another method: 404 from the worker, nothing handed on. */
    CHECK(fc_request(&f, "q3", "POST", "/apps/x/events", "application/json", "{}") == 0);
    CHECK(fc_recv_text(&f, m, sizeof m) == 0 && !strcmp(field(m, "id", id, sizeof id), "q3") && strstr(m, "\"status\":404"));
    CHECK(fc_request(&f, "q4", "GET", "/webhook/abc", "text/plain", "") == 0);
    CHECK(fc_recv_text(&f, m, sizeof m) == 0 && strstr(m, "\"status\":404"));
    CHECK(handled(&f) && !ocd_hookfwd_take(h, &fr));
    /* A malformed message, and an unknown type: dropped. A registered type: its handler. */
    CHECK(fc_text(&f, "{\"type\":\"request\"") == 0 && fc_text(&f, "{\"type\":\"whatever\"}") == 0);
    CHECK(fc_text(&f, "{\"type\":\"mail\",\"to\":\"acme\"}") == 0);
    CHECK(handled(&f) && strstr(g_mail, "\"to\":\"acme\"") != NULL);
    /* A ping: its pong. */
    CHECK(fc_send(&f, 0x9, "hb", 2) == 0 && fc_recv(&f, m, sizeof m) == 0xA && !strcmp(m, "hb"));

    /* Closed with anything but 4001 or 4002: it comes back, a second later. */
    CHECK(fc_close_code(&f, 1011) == 0);
    ocd_hookfwd_wait_state(h, OCD_HOOKFWD_WAITING);
    ocs_clock_advance(999);
    CHECK(ocd_hookfwd_state(h, NULL) == OCD_HOOKFWD_WAITING && !fc_waiting(&f));
    ocs_clock_advance(1);
    CHECK(fc_accept(&f, NULL, 0) == 0);
    CHECK(fc_text(&f, ch) == 0 && fc_recv_text(&f, m, sizeof m) == 0 && strstr(m, "\"type\":\"hello\""));
    CHECK(fc_text(&f, "{\"type\":\"ready\"}") == 0);
    ocd_hookfwd_wait_state(h, OCD_HOOKFWD_READY);
    /* 4002, revoked: it stops, and does not come back. */
    CHECK(fc_close_code(&f, 4002) == 0 && ocd_hookfwd_wait_state(h, OCD_HOOKFWD_STOPPED) == 4002);
    ocs_clock_advance(120000);                 /* past the longest it waits to connect again */
    ocd_hookfwd_stop(h);                       /* its thread ended: nothing more can come */
    CHECK(!fc_waiting(&f));

    /* What it logged: statuses and sizes, never a path, a header or a body. */
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    char log[8192] = "";
    lseek(lfd, 0, SEEK_SET);
    ssize_t ln = read(lfd, log, sizeof log - 1);
    close(lfd);
    unlink(logp);
    log[ln > 0 ? ln : 0] = 0;
    CHECK(strstr(log, "hooks: answered 200, 11 bytes") && strstr(log, "hooks: answered 404"));
    CHECK(!strstr(log, "secret-path") && !strstr(log, "secret-body") && !strstr(log, "X-Signature"));

    /* 4001, replaced: the same. */
    h = ocd_hookfwd_start(url, g_aud, g_key);
    CHECK(h && fc_accept(&f, NULL, 0) == 0);
    CHECK(fc_text(&f, ch) == 0 && fc_recv_text(&f, m, sizeof m) == 0 && fc_text(&f, "{\"type\":\"ready\"}") == 0);
    CHECK(fc_close_code(&f, 4001) == 0 && ocd_hookfwd_wait_state(h, OCD_HOOKFWD_STOPPED) == 4001);
    ocs_clock_advance(120000);
    ocd_hookfwd_stop(h);
    CHECK(!fc_waiting(&f));
    ocs_clock_release();
    fc_close(&f);
}

int run_hookfwd_tests(void) {
    int before = failures;
    test_codec();
    test_worker();
    printf("test_hookfwd: the hello's signature, requests and answers, the worker against a stand-in for central: "
           "ready, requests by id, other paths and types, pings, 4001 and 4002, nothing logged of a request\n");
    return failures - before;
}
