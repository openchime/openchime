/* Release notes for the clients (release_notes.h, PROTOCOL.md §5.16r), against
 * a stand-in for central: the GET goes to /v1/workspace/releases/build/<id>,
 * signed over the method, that path and an empty body; an answer is kept six
 * hours and a failure five minutes (on an injected clock); askers during a fetch
 * share it; the thirty-third build id drops the least recently used; and a body
 * larger than a frame carries is a failure. */

#include "check.h"
#include "ocd/release_notes.h"
#include "ocd/enroll.h"
#include "ocw/protocol.h"
#include "fakehttp.h"

#include <mbedtls/base64.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int signature_holds(const char *pk_pem, const char *method, const char *path, const char *aud,
                           long ts, const char *sig_b64) {
    uint8_t sig[160]; size_t siglen = 0;
    if (mbedtls_base64_decode(sig, sizeof sig, &siglen, (const unsigned char *)sig_b64, strlen(sig_b64)) != 0)
        return 0;
    mbedtls_pk_context kp;
    mbedtls_pk_init(&kp);
    int ok = 0;
    if (mbedtls_pk_parse_key(&kp, (const unsigned char *)pk_pem, strlen(pk_pem) + 1, NULL, 0, NULL, NULL) == 0) {
        uint8_t bh[32];
        mbedtls_sha256((const unsigned char *)"", 0, bh, 0);
        char hex[65];
        for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", bh[i]);
        char canon[640];
        int cn = snprintf(canon, sizeof canon, "openchime-machine-v2|%s|%s|%s|%ld|%s", method, path, aud, ts, hex);
        uint8_t h[32];
        mbedtls_sha256((const unsigned char *)canon, (size_t)cn, h, 0);
        ok = mbedtls_pk_verify(&kp, MBEDTLS_MD_SHA256, h, sizeof h, sig, siglen) == 0;
    }
    mbedtls_pk_free(&kp);
    return ok;
}

/* Central as the outgoing-request hook: each GET recorded and its signature
 * checked, then answered by the build id it names. */
typedef struct {
    fake_http   rec;           /* the requests, as made */
    const char *pk;            /* the enrollment key, to check signatures */
    const char *aud;
    int         bad_sigs;
    char       *big;           /* a body over the frame's room */
} fake_central;

static int central_hook(void *ctx, const ocd_https_req *rq, ocd_https_resp *r, char *err, size_t errcap) {
    (void)err; (void)errcap;
    fake_central *f = ctx;
    fake_http_record(&f->rec, rq);
    char path[160] = "", aud[128], ts[32], sig[256];
    sscanf(rq->head, "%*7s %159s", path);
    fake_http_header(rq->head, "X-OpenChime-Audience:", aud, sizeof aud);
    fake_http_header(rq->head, "X-OpenChime-Timestamp:", ts, sizeof ts);
    fake_http_header(rq->head, "X-OpenChime-Signature:", sig, sizeof sig);
    long t = strtol(ts, NULL, 10);
    int good = !strcmp(rq->method, "GET") && !strcmp(aud, f->aud) &&
               signature_holds(f->pk, "GET", path, aud, t, sig);
    /* Not over the path before /v1. */
    if (good && signature_holds(f->pk, "GET", "/api/releases/build/rel", aud, t, sig)) good = 0;
    if (!good) f->bad_sigs++;
    const char *P = "/v1/workspace/releases/build/";
    const char *id = strncmp(path, P, strlen(P)) == 0 ? path + strlen(P) : "";
    int status = 404;
    const char *body = "";
    if (!good) status = 401;
    else if (!strncmp(id, "rel", 3)) { status = 200; body = "{\"release\":21,\"sections\":[]}"; }
    else if (!strcmp(id, "fail")) status = 500;
    else if (!strcmp(id, "big")) { status = 200; body = f->big; }
    return ocd_https_resp_set(r, status, "Content-Type: application/json\r\n", body, strlen(body));
}

static uint64_t g_now;
static uint64_t held_clock(void *ctx) { (void)ctx; return g_now; }

/* The answer for `id`, from the cache, or after the worker's step on this
 * thread has fetched it. */
static int ask(ocd_release_notes_worker *w, const char *id, ocd_rn_answer *a) {
    int r = ocd_release_notes_ask(w, id, 7, a);
    if (r == 1) return 1;
    if (r != 0) return -1;
    ocd_release_notes_step(w, g_now);
    return ocd_release_notes_next(w, a) ? 0 : -1;
}

static int requests(fake_central *f) { return f->rec.seen; }

static void test_release_notes_all(void) {
    char pk[1024], aud[128];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);

    static fake_central f;
    memset(&f, 0, sizeof f);
    f.pk = pk; f.aud = aud;
    f.big = malloc(OCW_RELEASE_NOTES_MAX + 11);
    CHECK(f.big != NULL);
    if (!f.big) return;
    memset(f.big, 'x', OCW_RELEASE_NOTES_MAX + 10);
    f.big[OCW_RELEASE_NOTES_MAX + 10] = '\0';
    ocd_https_seam_set_hook(central_hook, &f);

    g_now = 1000000;
    /* The enrollment URL's path is not where the request goes: its origin is. */
    ocd_release_notes_worker *w = ocd_release_notes_new("https://central.example/v1/workspace/machine/enroll/claim",
                                                       aud, pk, held_clock, NULL);
    CHECK(w != NULL);
    if (!w) { fake_http_remove(); free(f.big); return; }
    ocd_rn_answer a;

    /* A release: fetched once, signed, at the new path. */
    CHECK(ask(w, "rel1", &a) == 0);
    CHECK(a.ok && a.status == 200 && a.body && strstr(a.body, "\"release\":21") && !strcmp(a.build_id, "rel1"));
    ocd_rn_answer_free(&a);
    CHECK(requests(&f) == 1 && f.bad_sigs == 0 && !strcmp(f.rec.path[0], "/v1/workspace/releases/build/rel1"));
    CHECK(!strcmp(f.rec.url[0], "https://central.example/v1/workspace/releases/build/rel1"));

    /* Within six hours, from the cache; after, fetched again. */
    g_now += OCD_RELEASE_NOTES_CACHE_MS - 1;
    CHECK(ask(w, "rel1", &a) == 1 && a.ok && a.status == 200);
    ocd_rn_answer_free(&a);
    CHECK(requests(&f) == 1);
    g_now += 2;
    CHECK(ask(w, "rel1", &a) == 0 && a.ok);
    ocd_rn_answer_free(&a);
    CHECK(requests(&f) == 2);

    /* A build that is no release: 404, kept as an answer. */
    CHECK(ask(w, "dev7", &a) == 0 && a.ok && a.status == 404 && !a.body);
    ocd_rn_answer_free(&a);
    CHECK(ask(w, "dev7", &a) == 1 && a.ok && a.status == 404);
    ocd_rn_answer_free(&a);
    CHECK(requests(&f) == 3);

    /* A failure: unavailable, held five minutes, then tried again. */
    CHECK(ask(w, "fail", &a) == 0 && !a.ok);
    ocd_rn_answer_free(&a);
    g_now += OCD_RELEASE_NOTES_FAIL_MS - 1;
    CHECK(ask(w, "fail", &a) == 1 && !a.ok);
    ocd_rn_answer_free(&a);
    CHECK(requests(&f) == 4);
    g_now += 2;
    CHECK(ask(w, "fail", &a) == 0 && !a.ok);
    ocd_rn_answer_free(&a);
    CHECK(requests(&f) == 5);

    /* A body larger than a frame carries is a failure. */
    CHECK(ask(w, "big", &a) == 0 && !a.ok && !a.body);
    ocd_rn_answer_free(&a);
    CHECK(requests(&f) == 6);

    /* Thirty-two build ids are held; a thirty-third drops the least recently
     * used. "rel1" is asked last, so it stays; "dev7" is dropped. */
    char id[16];
    for (int i = 0; i < OCD_RELEASE_NOTES_CACHE_MAX - 4; i++) {
        g_now += 1;
        snprintf(id, sizeof id, "rel-%d", i);
        CHECK(ask(w, id, &a) == 0 && a.ok);
        ocd_rn_answer_free(&a);
    }
    g_now += 1;
    CHECK(ask(w, "rel1", &a) == 1);   /* touched: now the most recently used */
    ocd_rn_answer_free(&a);
    int before = requests(&f);
    g_now += 1;
    CHECK(ask(w, "rel-new", &a) == 0 && a.ok);   /* the 33rd */
    ocd_rn_answer_free(&a);
    CHECK(ask(w, "rel1", &a) == 1);              /* still held */
    ocd_rn_answer_free(&a);
    CHECK(ask(w, "dev7", &a) == 0);              /* dropped: fetched again */
    ocd_rn_answer_free(&a);
    CHECK(requests(&f) == before + 2);

    /* Askers while a fetch is wanted share it: one request, an answer each. */
    {
        ocd_rn_answer b;
        CHECK(ocd_release_notes_ask(w, "rel-shared", 7, &a) == 0 && ocd_release_notes_ask(w, "rel-shared", 8, &b) == 0);
        int before = requests(&f);
        CHECK(ocd_release_notes_step(w, g_now) == 1 && requests(&f) == before + 1);
        CHECK(ocd_release_notes_next(w, &a) && ocd_release_notes_next(w, &b) && !ocd_release_notes_next(w, &b));
        CHECK(a.ok && b.ok && a.conn_id + b.conn_id == 15 && a.conn_id != b.conn_id);
        ocd_rn_answer_free(&a);
        ocd_rn_answer_free(&b);
    }

    ocd_release_notes_stop(w);
    fake_http_remove();
    free(f.big);
}

int run_release_notes_tests(void) {
    printf("test_release_notes: the signed GET and its path, the six-hour cache, the five-minute failure, "
           "the 32-entry LRU, the oversized body\n");
    test_release_notes_all();
    return failures;
}
