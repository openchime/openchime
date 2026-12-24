/* The driver's ACME directory (docs/details/TESTING.md §2.2c): a certificate
 * authority speaking RFC 8555, for OPENCHIME_TLS=acme:<names>;directory=<url>,
 * on loopback over plain http (the daemon takes http to loopback for a
 * test's). It validates a name by tls-alpn-01 (RFC 8737) as a CA does: it
 * dials the daemon's own listener, offering acme-tls/1 with the name in SNI,
 * and checks that the certificate presented carries the id-pe-acmeIdentifier
 * extension over the SHA-256 of the key authorization -- the challenge's token
 * and the account key's thumbprint. A certificate it issues chains to the test
 * PKI's root (testpki.h). It also offers renewal information (RFC 9773), with
 * a window of the flow's choosing.
 *
 * The flow can have it refuse validation (stub_acme_refuse) or any path
 * (stub_acme_fail). Every request is recorded (stubhttp.h). Header-only. */
#ifndef OC_NIGHTLY_STUBACME_H
#define OC_NIGHTLY_STUBACME_H

#include "stubhttp.h"
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include "stubcentral.h"     /* stub_issue_from_csr, stub_b64url_decode, stub_json_str */

#define STUB_ACME_ORDERS 16
#define STUB_ACME_NAMES  8

typedef struct {
    stub_http      *http;
    char            url[96];               /* https://acme.example.test:<port> */
    char            dir[256], ca_path[400]; /* its certificate's files; the root, for OPENCHIME_EXTRA_CA */
    testpki         pki;
    pthread_mutex_t mu;
    char            thumb[64];             /* the account key's RFC 7638 thumbprint */
    int             accounts, nonce_seq;
    struct {
        int  used, status;                 /* 0 pending, 1 valid, 2 invalid */
        char names[STUB_ACME_NAMES][256];
        int  n, authz_valid[STUB_ACME_NAMES];
        char token[STUB_ACME_NAMES][48];
        char chain[9000];
        char err[256];
    } o[STUB_ACME_ORDERS];
    int             daemon_port;
    int             refuse;                /* validation fails */
    char            fail_prefix[128];
    int             fail_status;
    char            window_start[40], window_end[40];
    char            window_for[2048];   /* the certificate it is about: the first asked of after it was set */
} stub_acme;

/* The JWS's protected header and payload, decoded, NUL-terminated. */
static inline void stub_jws(const char *body, char *prot, size_t pcap, char *payload, size_t plcap) {
    char p64[4096] = "", pl64[16384] = "";
    prot[0] = payload[0] = '\0';
    if (stub_json_str(body, "protected", p64, sizeof p64)) {
        int n = stub_b64url_decode(p64, (uint8_t *)prot, pcap - 1);
        prot[n > 0 ? n : 0] = '\0';
    }
    if (stub_json_str(body, "payload", pl64, sizeof pl64) && pl64[0]) {
        int n = stub_b64url_decode(pl64, (uint8_t *)payload, plcap - 1);
        payload[n > 0 ? n : 0] = '\0';
    }
}

/* What the daemon shows a CA validating `name`, read as the unit tests read
 * it (tests/test/acme.c): mbedTLS's client refuses the critical
 * acmeIdentifier extension before anything can look at the certificate, so
 * the validation is a TLS 1.2 handshake offering acme-tls/1 alone, whose bytes
 * from the daemon are kept as they arrive -- in TLS 1.2 the ServerHello (with
 * the ALPN chosen) and the Certificate travel in the clear. */
typedef struct { int fd; unsigned char in[32768]; size_t n; } stub_acme_tee;

static inline int stub_acme_tee_send(void *ctx, const unsigned char *b, size_t len) {
    ssize_t n = send(((stub_acme_tee *)ctx)->fd, b, len, MSG_NOSIGNAL);
    return n < 0 ? MBEDTLS_ERR_NET_SEND_FAILED : (int)n;
}

static inline int stub_acme_tee_recv(void *ctx, unsigned char *b, size_t len) {
    stub_acme_tee *t = ctx;
    ssize_t n = recv(t->fd, b, len, 0);
    if (n < 0) return MBEDTLS_ERR_NET_RECV_FAILED;
    if (n == 0) return MBEDTLS_ERR_NET_CONN_RESET;
    size_t k = (size_t)n < sizeof t->in - t->n ? (size_t)n : sizeof t->in - t->n;
    memcpy(t->in + t->n, b, k); t->n += k;
    return (int)n;
}

static inline uint32_t stub_acme_be(const unsigned char *p, int n) { uint32_t v = 0; while (n--) v = v << 8 | *p++; return v; }

/* The daemon's handshake messages: the ALPN its ServerHello chose, and the
 * first certificate's DER. */
static inline void stub_acme_flight(const stub_acme_tee *t, char *alpn, size_t acap, unsigned char *der, size_t cap, size_t *len) {
    static unsigned char hs[32768]; size_t hn = 0;
    for (size_t o = 0; o + 5 <= t->n; ) {
        unsigned type = t->in[o]; size_t rl = stub_acme_be(t->in + o + 3, 2);
        if (o + 5 + rl > t->n || type != 22) break;
        if (hn + rl <= sizeof hs) { memcpy(hs + hn, t->in + o + 5, rl); hn += rl; }
        o += 5 + rl;
    }
    for (size_t o = 0; o + 4 <= hn; ) {
        unsigned mt = hs[o]; size_t ml = stub_acme_be(hs + o + 1, 3);
        const unsigned char *m = hs + o + 4;
        if (o + 4 + ml > hn) break;
        if (mt == 2 && ml >= 38) {                                   /* ServerHello */
            size_t p = 2 + 32; p += 1 + m[p]; p += 2 + 1;
            if (p + 2 <= ml) {
                size_t end = p + 2 + stub_acme_be(m + p, 2); p += 2;
                while (p + 4 <= end && end <= ml) {
                    unsigned et = stub_acme_be(m + p, 2); size_t el = stub_acme_be(m + p + 2, 2);
                    if (et == 16 && el >= 3 && m[p + 6] + 3u <= el)
                        snprintf(alpn, acap, "%.*s", (int)m[p + 6], (const char *)m + p + 7);
                    p += 4 + el;
                }
            }
        } else if (mt == 11 && ml >= 6) {                            /* Certificate */
            size_t cl = stub_acme_be(m + 3, 3);
            if (6 + cl <= ml && cl <= cap) { memcpy(der, m + 6, cl); *len = cl; }
        }
        o += 4 + ml;
    }
}

/* Dial the daemon as a CA validating `name`, and whether what it presents
 * proves `keyauth`: acme-tls/1 chosen, and a certificate carrying the
 * id-pe-acmeIdentifier extension with the key authorization's SHA-256. */
static inline int stub_acme_validate(stub_acme *a, const char *name, const char *keyauth) {
    if (a->refuse) return 0;
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)a->daemon_port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) { if (fd >= 0) close(fd); return 0; }
    static const char *alpn_list[] = { OCN_TLS_ALPN_ACME, NULL };
    static stub_acme_tee t;
    memset(&t, 0, sizeof t);
    t.fd = fd;
    mbedtls_entropy_context ent; mbedtls_ctr_drbg_context rng; mbedtls_ssl_config conf; mbedtls_ssl_context ssl;
    mbedtls_entropy_init(&ent); mbedtls_ctr_drbg_init(&rng); mbedtls_ssl_config_init(&conf); mbedtls_ssl_init(&ssl);
    int ok = 0;
    if (mbedtls_ctr_drbg_seed(&rng, mbedtls_entropy_func, &ent, NULL, 0) == 0 &&
        mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) == 0) {
        mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &rng);
        mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_NONE);   /* what is shown is judged below */
        mbedtls_ssl_conf_min_tls_version(&conf, MBEDTLS_SSL_VERSION_TLS1_2);
        mbedtls_ssl_conf_max_tls_version(&conf, MBEDTLS_SSL_VERSION_TLS1_2);
        if (mbedtls_ssl_conf_alpn_protocols(&conf, alpn_list) == 0 && mbedtls_ssl_setup(&ssl, &conf) == 0 &&
            mbedtls_ssl_set_hostname(&ssl, name) == 0) {
            mbedtls_ssl_set_bio(&ssl, &t, stub_acme_tee_send, stub_acme_tee_recv, NULL);
            int h;
            do h = mbedtls_ssl_handshake(&ssl); while (h == MBEDTLS_ERR_SSL_WANT_READ || h == MBEDTLS_ERR_SSL_WANT_WRITE);
            char alpn[32] = "";
            static unsigned char der[8192];
            size_t dl = 0;
            stub_acme_flight(&t, alpn, sizeof alpn, der, sizeof der, &dl);
            static const uint8_t OID[] = { 0x06, 0x08, 0x2B, 0x06, 0x01, 0x05, 0x05, 0x07, 0x01, 0x1F };
            uint8_t digest[32];
            mbedtls_sha256((const unsigned char *)keyauth, strlen(keyauth), digest, 0);
            ok = !strcmp(alpn, OCN_TLS_ALPN_ACME) && dl && memmem(der, dl, OID, sizeof OID) && memmem(der, dl, digest, sizeof digest);
        }
    }
    mbedtls_ssl_free(&ssl); mbedtls_ssl_config_free(&conf); mbedtls_ctr_drbg_free(&rng); mbedtls_entropy_free(&ent);
    close(fd);
    return ok;
}

static inline void stub_acme_handle(void *ctx, const stub_req *rq, stub_resp *rs) {
    stub_acme *a = ctx;
    const char *J = "application/json";
    pthread_mutex_lock(&a->mu);
    stub_resp_header(rs, "Replay-Nonce: harness-nonce-%d", ++a->nonce_seq);
    if (a->fail_prefix[0] && !strncmp(rq->path, a->fail_prefix, strlen(a->fail_prefix))) {
        stub_resp_text(rs, a->fail_status, "application/problem+json", "{\"type\":\"urn:ietf:params:acme:error:serverInternal\",\"detail\":\"unavailable\"}");
        pthread_mutex_unlock(&a->mu);
        return;
    }
    static char prot[4096], payload[16384];
    if (!strcmp(rq->method, "POST")) stub_jws(rq->body, prot, sizeof prot, payload, sizeof payload);
    int k = 0, i = 0;
    if (stub_req_is(rq, "GET", "/directory")) {
        stub_resp_text(rs, 200, J, "{\"newNonce\":\"%s/new-nonce\",\"newAccount\":\"%s/new-account\",\"newOrder\":\"%s/new-order\","
                       "\"renewalInfo\":\"%s/renewal-info\"}", a->url, a->url, a->url, a->url);
    } else if (stub_req_is(rq, NULL, "/new-nonce")) {
        stub_resp_text(rs, 200, NULL, "");
    } else if (stub_req_is(rq, "POST", "/new-account")) {
        /* The account key, from the JWS's jwk: its thumbprint keys every
         * authorization's proof. */
        char crv[16], kty[16], x[64], y[64];
        if (stub_json_str(prot, "crv", crv, sizeof crv) && stub_json_str(prot, "kty", kty, sizeof kty) &&
            stub_json_str(prot, "x", x, sizeof x) && stub_json_str(prot, "y", y, sizeof y)) {
            char canon[300];
            snprintf(canon, sizeof canon, "{\"crv\":\"%s\",\"kty\":\"%s\",\"x\":\"%s\",\"y\":\"%s\"}", crv, kty, x, y);
            uint8_t h[32];
            mbedtls_sha256((const unsigned char *)canon, strlen(canon), h, 0);
            oc_b64url_encode(h, 32, a->thumb);
            a->thumb[43] = '\0';
        }
        a->accounts++;
        stub_resp_header(rs, "Location: %s/acct/1", a->url);
        stub_resp_text(rs, 201, J, "{\"status\":\"valid\"}");
    } else if (stub_req_is(rq, "POST", "/new-order")) {
        int slot = -1;
        for (int s = 0; s < STUB_ACME_ORDERS && slot < 0; s++) if (!a->o[s].used) slot = s;
        if (slot < 0) { stub_resp_text(rs, 429, J, "{}"); pthread_mutex_unlock(&a->mu); return; }
        memset(&a->o[slot], 0, sizeof a->o[slot]);
        a->o[slot].used = 1;
        for (const char *p = payload; (p = strstr(p, "\"value\":\"")) && a->o[slot].n < STUB_ACME_NAMES; ) {
            p += 9;
            int n = a->o[slot].n++;
            snprintf(a->o[slot].names[n], sizeof a->o[slot].names[n], "%.*s", (int)strcspn(p, "\""), p);
            snprintf(a->o[slot].token[n], sizeof a->o[slot].token[n], "harness-token-%d-%d", slot, n);
        }
        char authz[2048] = "";
        size_t o = 0;
        for (int n = 0; n < a->o[slot].n; n++)
            o += (size_t)snprintf(authz + o, sizeof authz - o, "%s\"%s/authz/%d/%d\"", n ? "," : "", a->url, slot, n);
        stub_resp_header(rs, "Location: %s/order/%d", a->url, slot);
        stub_resp_text(rs, 201, J, "{\"status\":\"pending\",\"authorizations\":[%s],\"finalize\":\"%s/order/%d/finalize\"}",
                       authz, a->url, slot);
    } else if (sscanf(rq->path, "/authz/%d/%d", &k, &i) == 2 && k >= 0 && k < STUB_ACME_ORDERS && i >= 0 && i < a->o[k].n) {
        int v = a->o[k].authz_valid[i];
        stub_resp_text(rs, 200, J, "{\"status\":\"%s\",\"identifier\":{\"type\":\"dns\",\"value\":\"%s\"},"
                       "\"challenges\":[{\"type\":\"tls-alpn-01\",\"url\":\"%s/chal/%d/%d\",\"token\":\"%s\",\"status\":\"%s\"%s%s%s}]}",
                       v == 1 ? "valid" : v == 2 ? "invalid" : "pending", a->o[k].names[i], a->url, k, i, a->o[k].token[i],
                       v == 1 ? "valid" : v == 2 ? "invalid" : "pending",
                       v == 2 ? ",\"error\":{\"detail\":\"" : "", v == 2 ? "the certificate did not prove the name" : "", v == 2 ? "\"}" : "");
    } else if (sscanf(rq->path, "/chal/%d/%d", &k, &i) == 2 && k >= 0 && k < STUB_ACME_ORDERS && i >= 0 && i < a->o[k].n) {
        char keyauth[160], name[256];
        snprintf(keyauth, sizeof keyauth, "%s.%s", a->o[k].token[i], a->thumb);
        snprintf(name, sizeof name, "%s", a->o[k].names[i]);
        pthread_mutex_unlock(&a->mu);
        int ok = stub_acme_validate(a, name, keyauth);
        pthread_mutex_lock(&a->mu);
        a->o[k].authz_valid[i] = ok ? 1 : 2;
        stub_resp_text(rs, 200, J, "{\"type\":\"tls-alpn-01\",\"status\":\"%s\"}", ok ? "valid" : "invalid");
    } else if (sscanf(rq->path, "/order/%d/finalize", &k) == 1 && strstr(rq->path, "/finalize") && k >= 0 && k < STUB_ACME_ORDERS && a->o[k].used) {
        int all = 1;
        for (int n = 0; n < a->o[k].n; n++) all = all && a->o[k].authz_valid[n] == 1;
        char csr64[8192];
        uint8_t der[4096];
        char names[2048] = "";
        size_t o = 0;
        for (int n = 0; n < a->o[k].n; n++) o += (size_t)snprintf(names + o, sizeof names - o, "%s%s", n ? "," : "", a->o[k].names[n]);
        int dl = stub_json_str(payload, "csr", csr64, sizeof csr64) ? stub_b64url_decode(csr64, der, sizeof der) : -1;
        if (!all || dl <= 0 || stub_issue_from_csr(&a->pki, der, (size_t)dl, names, a->o[k].chain, sizeof a->o[k].chain) != 0) {
            a->o[k].status = 2;
            stub_resp_text(rs, 403, "application/problem+json", "{\"type\":\"urn:ietf:params:acme:error:orderNotReady\"}");
        } else {
            a->o[k].status = 1;
            stub_resp_text(rs, 200, J, "{\"status\":\"valid\",\"certificate\":\"%s/cert/%d\"}", a->url, k);
        }
    } else if (sscanf(rq->path, "/order/%d", &k) == 1 && k >= 0 && k < STUB_ACME_ORDERS && a->o[k].used) {
        int s = a->o[k].status;
        if (s == 1) stub_resp_text(rs, 200, J, "{\"status\":\"valid\",\"certificate\":\"%s/cert/%d\"}", a->url, k);
        else stub_resp_text(rs, 200, J, "{\"status\":\"%s\"}", s == 2 ? "invalid" : "pending");
    } else if (sscanf(rq->path, "/cert/%d", &k) == 1 && k >= 0 && k < STUB_ACME_ORDERS && a->o[k].status == 1) {
        stub_resp_text(rs, 200, "application/pem-certificate-chain", "%s", a->o[k].chain);
    } else if (!strncmp(rq->path, "/renewal-info/", 14)) {
        if (a->window_start[0] && !a->window_for[0]) snprintf(a->window_for, sizeof a->window_for, "%s", rq->path);
        if (a->window_start[0] && !strcmp(a->window_for, rq->path))
            stub_resp_text(rs, 200, J, "{\"suggestedWindow\":{\"start\":\"%s\",\"end\":\"%s\"}}", a->window_start, a->window_end);
        else stub_resp_text(rs, 404, J, "{}");
    } else {
        stub_resp_text(rs, 404, J, "{}");
    }
    pthread_mutex_unlock(&a->mu);
}

static inline stub_acme *stub_acme_start(void) {
    stub_acme *a = calloc(1, sizeof *a);
    if (!a) return NULL;
    pthread_mutex_init(&a->mu, NULL);
    if (testpki_init(&a->pki) != 0) { free(a); return NULL; }
    /* Over TLS, as a CA's directory is (the daemon takes only https): a
     * certificate for acme.example.test from the test root, which the daemon
     * is given in OPENCHIME_EXTRA_CA and reaches through its resolver. */
    char chain[9000], kpem[4096], cert[400], key[400];
    if (oc_test_mkdtemp("ui-acme", a->dir, sizeof a->dir) != 0 ||
        testpki_leaf(&a->pki, "acme.example.test", 0, chain, sizeof chain, kpem, sizeof kpem) != 0 ||
        testpki_save(a->dir, "cert.pem", chain, cert, sizeof cert) != 0 ||
        testpki_save(a->dir, "key.pem", kpem, key, sizeof key) != 0 ||
        testpki_save(a->dir, "root.pem", testpki_root_cert(), a->ca_path, sizeof a->ca_path) != 0) {
        if (a->dir[0]) oc_test_rmtree(a->dir);
        testpki_free(&a->pki); free(a); return NULL;
    }
    a->http = stub_http_start(stub_acme_handle, a, cert, key);
    if (!a->http) { oc_test_rmtree(a->dir); testpki_free(&a->pki); free(a); return NULL; }
    snprintf(a->url, sizeof a->url, "https://acme.example.test:%d", stub_http_port(a->http));
    return a;
}

/* The root its certificate chains to (OPENCHIME_EXTRA_CA), and the daemon's
 * resolver entry that reaches it (OPENCHIME_DEV_HARNESS_RESOLVE). */
static inline const char *stub_acme_ca(const stub_acme *a) { return a->ca_path; }
static inline void stub_acme_resolve(const stub_acme *a, char *out, size_t cap) {
    snprintf(out, cap, "acme.example.test=driver:127.0.0.1:%d", stub_http_port(a->http));
}

/* The directory's URL, for OPENCHIME_TLS's `directory=`. */
static inline const char *stub_acme_directory(stub_acme *a) {
    static char d[128];
    snprintf(d, sizeof d, "%s/directory", a->url);
    return d;
}

/* Where it dials to validate: the daemon's protocol port. */
static inline void stub_acme_daemon(stub_acme *a, int port) { pthread_mutex_lock(&a->mu); a->daemon_port = port; pthread_mutex_unlock(&a->mu); }
static inline void stub_acme_refuse(stub_acme *a, int on) { pthread_mutex_lock(&a->mu); a->refuse = on; pthread_mutex_unlock(&a->mu); }

/* Every request whose path begins with `prefix` answered `status` (0 lifts it). */
static inline void stub_acme_fail(stub_acme *a, const char *prefix, int status) {
    pthread_mutex_lock(&a->mu);
    snprintf(a->fail_prefix, sizeof a->fail_prefix, "%s", status ? prefix : "");
    a->fail_status = status;
    pthread_mutex_unlock(&a->mu);
}

/* The renewal window it suggests (RFC 3339 times), or none (NULL): for the
 * certificate next asked about, not for one that replaces it. */
static inline void stub_acme_window(stub_acme *a, const char *start, const char *end) {
    pthread_mutex_lock(&a->mu);
    a->window_for[0] = '\0';
    snprintf(a->window_start, sizeof a->window_start, "%s", start ? start : "");
    snprintf(a->window_end, sizeof a->window_end, "%s", end ? end : "");
    pthread_mutex_unlock(&a->mu);
}

static inline int stub_acme_count(stub_acme *a, const char *prefix) { return stub_http_count(a->http, prefix); }

static inline void stub_acme_stop(stub_acme *a) {
    if (!a) return;
    stub_http_stop(a->http);
    if (a->dir[0]) oc_test_rmtree(a->dir);
    testpki_free(&a->pki);
    pthread_mutex_destroy(&a->mu);
    free(a);
}

#endif /* OC_NIGHTLY_STUBACME_H */
