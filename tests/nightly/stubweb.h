/* The driver's sites (docs/details/TESTING.md §2.2c): what the daemon fetches
 * or posts to on the web, played on loopback. One server stands for every
 * site a flow names: the pages a link preview reads, an AI client's metadata
 * document, the files of the summary model the daemon fetches, and the
 * targets an outgoing webhook posts to.
 *
 * Over TLS the server presents a certificate for its names (`*.example.test`
 * and `example.test`), signed by the test PKI's root, which the flow hands
 * the daemon in OPENCHIME_EXTRA_CA; the daemon reaches a name through the
 * harness's resolver (OPENCHIME_DEV_HARNESS_RESOLVE, name=driver:127.0.0.1:<port>).
 * Plain, it is a webhook target's http://127.0.0.1:<port>.
 *
 * Each path answers with what the flow set for it (stub_web_route); a path
 * set to echo answers a webhook's url_verification with its challenge, as a
 * receiving app does. Every request is recorded (stubhttp.h). Header-only. */
#ifndef OC_NIGHTLY_STUBWEB_H
#define OC_NIGHTLY_STUBWEB_H

#include "stubhttp.h"
#include "testpki.h"

#define STUB_WEB_ROUTES 64

typedef struct {
    stub_http      *http;
    char            dir[256];        /* its certificate's files */
    char            ca_path[400];    /* the root, for OPENCHIME_EXTRA_CA */
    pthread_mutex_t mu;
    struct {
        char     path[512];
        int      status;
        char     ctype[64];
        char     headers[512];
        uint8_t *body;
        size_t   len;
        int      echo;               /* answer a url_verification's challenge */
    } r[STUB_WEB_ROUTES];
    int             n;
} stub_web;

static inline void stub_web_handle(void *ctx, const stub_req *rq, stub_resp *rs) {
    stub_web *w = ctx;
    pthread_mutex_lock(&w->mu);
    int hit = -1;
    size_t pl = strcspn(rq->path, "?");
    for (int i = 0; i < w->n; i++)
        if (strlen(w->r[i].path) == pl && !strncmp(w->r[i].path, rq->path, pl)) hit = i;
    if (hit < 0) stub_resp_text(rs, 404, "text/plain", "not found");
    else if (w->r[hit].echo && rq->body && strstr(rq->body, "url_verification")) {
        const char *k = strstr(rq->body, "\"challenge\":\"");
        char ch[128] = "";
        if (k) snprintf(ch, sizeof ch, "%.*s", (int)strcspn(k + 13, "\""), k + 13);
        stub_resp_text(rs, 200, "application/json", "{\"challenge\":\"%s\"}", ch);
    } else {
        if (w->r[hit].headers[0]) snprintf(rs->headers, sizeof rs->headers, "%s", w->r[hit].headers);
        stub_resp_bytes(rs, w->r[hit].status, w->r[hit].ctype[0] ? w->r[hit].ctype : NULL, w->r[hit].body, w->r[hit].len);
    }
    pthread_mutex_unlock(&w->mu);
}

/* A site server: TLS for `*.example.test` (and `example.test`) when `tls`,
 * else plain. NULL when it could not start. */
static inline stub_web *stub_web_start(int tls) {
    stub_web *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    pthread_mutex_init(&w->mu, NULL);
    char cert[400] = "", key[400] = "";
    if (tls) {
        testpki pki;
        char chain[9000], kpem[4096];
        if (oc_test_mkdtemp("ui-web", w->dir, sizeof w->dir) != 0 || testpki_init(&pki) != 0) { free(w); return NULL; }
        int rc = testpki_leaf(&pki, "*.example.test", 0, chain, sizeof chain, kpem, sizeof kpem) ||
                 testpki_save(w->dir, "cert.pem", chain, cert, sizeof cert) ||
                 testpki_save(w->dir, "key.pem", kpem, key, sizeof key) ||
                 testpki_save(w->dir, "root.pem", testpki_root_cert(), w->ca_path, sizeof w->ca_path);
        testpki_free(&pki);
        if (rc) { oc_test_rmtree(w->dir); free(w); return NULL; }
    }
    w->http = stub_http_start(stub_web_handle, w, tls ? cert : NULL, tls ? key : NULL);
    if (!w->http) { if (w->dir[0]) oc_test_rmtree(w->dir); free(w); return NULL; }
    return w;
}

static inline int stub_web_port(const stub_web *w) { return stub_http_port(w->http); }

/* The root the server's certificate chains to, a PEM file: the daemon's
 * OPENCHIME_EXTRA_CA. */
static inline const char *stub_web_ca(const stub_web *w) { return w->ca_path; }

/* `path` answers `status` with `body` (`len` bytes; `len` 0 takes it as a
 * string) of type `ctype`, and `headers` (lines each ending "\r\n", or NULL). */
static inline void stub_web_route(stub_web *w, const char *path, int status, const char *ctype, const char *headers,
                                  const void *body, size_t len) {
    if (!len && body) len = strlen(body);
    pthread_mutex_lock(&w->mu);
    int slot = -1;
    for (int i = 0; i < w->n; i++) if (!strcmp(w->r[i].path, path)) slot = i;
    if (slot < 0 && w->n < STUB_WEB_ROUTES) slot = w->n++;
    if (slot >= 0) {
        snprintf(w->r[slot].path, sizeof w->r[slot].path, "%s", path);
        w->r[slot].status = status;
        snprintf(w->r[slot].ctype, sizeof w->r[slot].ctype, "%s", ctype ? ctype : "");
        snprintf(w->r[slot].headers, sizeof w->r[slot].headers, "%s", headers ? headers : "");
        free(w->r[slot].body);
        w->r[slot].body = malloc(len + 1);
        if (w->r[slot].body && len) memcpy(w->r[slot].body, body, len);
        w->r[slot].len = w->r[slot].body ? len : 0;
        w->r[slot].echo = 0;
    }
    pthread_mutex_unlock(&w->mu);
}

/* `path` a webhook target: 200 to a delivery, and a url_verification's
 * challenge echoed (`echo`), or a status of the flow's (`status`) to see a
 * delivery fail. */
static inline void stub_web_target(stub_web *w, const char *path, int status, int echo) {
    stub_web_route(w, path, status, "application/json", NULL, "{}", 0);
    pthread_mutex_lock(&w->mu);
    for (int i = 0; i < w->n; i++) if (!strcmp(w->r[i].path, path)) w->r[i].echo = echo;
    pthread_mutex_unlock(&w->mu);
}

static inline int   stub_web_count(stub_web *w, const char *prefix) { return stub_http_count(w->http, prefix); }
static inline char *stub_web_last(stub_web *w, const char *prefix) { return stub_http_last_body(w->http, prefix); }
static inline char *stub_web_log(stub_web *w) { return stub_http_log(w->http); }

static inline void stub_web_stop(stub_web *w) {
    if (!w) return;
    stub_http_stop(w->http);
    for (int i = 0; i < w->n; i++) free(w->r[i].body);
    if (w->dir[0]) oc_test_rmtree(w->dir);
    pthread_mutex_destroy(&w->mu);
    free(w);
}

#endif /* OC_NIGHTLY_STUBWEB_H */
