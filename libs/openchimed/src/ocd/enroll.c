/* Enrollment client (ARCH-84). See enroll.h. Crypto is mbedTLS; the
 * outbound HTTP mirrors the S3 backend's blocking helpers (libs/openchimed/src/ocd/blob_backend.s3.c) over
 * the CA-verifying TLS wrapper (libs/ocnet/src/ocn/tls.c). JSON is emitted with snprintf and
 * parsed with the vendored jsmn (a self-contained static copy in this TU). */

#include "ocd/enroll.h"
#include "oct/json.h"
#include "ocw/central.h"
#include "ocn/tls.h"

#include <mbedtls/base64.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/ecp.h>
#include <mbedtls/entropy.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>

#define JSMN_HEADER
#include "jsmn.h"
#include "ocn/sock.h"   /* ocn_connect_any */
#include "ocd/https_client.h"   /* the outgoing-request hook */
#include "oct/url.h"    /* oct_url_authority, oct_url_hostheader */

#include <netdb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

/* --- RNG (the canonical entropy + ctr_drbg recipe) ------------------------- */

typedef struct {
    mbedtls_entropy_context  entropy;
    mbedtls_ctr_drbg_context drbg;
} enroll_rng;

static int rng_init(enroll_rng *r) {
    mbedtls_entropy_init(&r->entropy);
    mbedtls_ctr_drbg_init(&r->drbg);
    const char *pers = "oc-enroll";
    return mbedtls_ctr_drbg_seed(&r->drbg, mbedtls_entropy_func, &r->entropy,
                                 (const unsigned char *)pers, strlen(pers));
}

static void rng_free(enroll_rng *r) {
    mbedtls_ctr_drbg_free(&r->drbg);
    mbedtls_entropy_free(&r->entropy);
}

/* --- base64 (standard) + base64url encode ---------------------------------- */

static int b64_std(const uint8_t *in, size_t inlen, char *out, size_t outcap, size_t *outlen) {
    size_t ol = 0;
    if (mbedtls_base64_encode((unsigned char *)out, outcap, &ol, in, inlen) != 0) return -1;
    out[ol] = '\0';
    *outlen = ol;
    return 0;
}

static int b64url(const uint8_t *in, size_t inlen, char *out, size_t outcap, size_t *outlen) {
    if (b64_std(in, inlen, out, outcap, outlen) != 0) return -1;
    size_t w = 0;
    for (size_t i = 0; i < *outlen; i++) {
        char c = out[i];
        if (c == '+') c = '-';
        else if (c == '/') c = '_';
        else if (c == '=') continue;   /* url-safe, no padding */
        out[w++] = c;
    }
    out[w] = '\0';
    *outlen = w;
    return 0;
}

/* --- minimal JSON reads (flat top-level object), copied from libs/openchimed/src/ocd/jwt.c --- */

#define ENROLL_MAX_TOKENS 32

static int tok_eq(const char *js, const jsmntok_t *t, const char *s) {
    int len = t->end - t->start;
    return t->type == JSMN_STRING && len == (int)strlen(s) &&
           strncmp(js + t->start, s, (size_t)len) == 0;
}

static int skip_tok(const jsmntok_t *t, int i, int ntok) {
    if (i >= ntok) return i;
    if (t[i].type == JSMN_STRING || t[i].type == JSMN_PRIMITIVE) return i + 1;
    int j = i + 1;
    if (t[i].type == JSMN_OBJECT) {
        for (int c = 0; c < t[i].size; c++) { j = skip_tok(t, j, ntok); j = skip_tok(t, j, ntok); }
    } else if (t[i].type == JSMN_ARRAY) {
        for (int c = 0; c < t[i].size; c++) j = skip_tok(t, j, ntok);
    }
    return j;
}

static int find_value(const char *js, const jsmntok_t *t, int ntok, const char *key) {
    if (ntok < 1 || t[0].type != JSMN_OBJECT) return -1;
    int i = 1;
    for (int c = 0; c < t[0].size && i + 1 < ntok; c++) {
        int vidx = i + 1;
        if (tok_eq(js, &t[i], key)) return vidx;
        i = skip_tok(t, vidx, ntok);
    }
    return -1;
}

static int json_get_str(const char *js, size_t jlen, const char *key, char *dst, size_t cap) {
    jsmntok_t toks[ENROLL_MAX_TOKENS];
    jsmn_parser p;
    jsmn_init(&p);
    int n = jsmn_parse(&p, js, jlen, toks, ENROLL_MAX_TOKENS);
    if (oct_json_well_formed(toks, n) != 0) return 0;
    int v = find_value(js, toks, n, key);
    if (v < 0 || toks[v].type != JSMN_STRING) return 0;
    size_t len = (size_t)(toks[v].end - toks[v].start);
    if (len >= cap) len = cap - 1;
    memcpy(dst, js + toks[v].start, len);
    dst[len] = '\0';
    return 1;
}

/* --- outbound HTTP over CA-verified TLS (adapted from libs/openchimed/src/ocd/blob_backend.s3.c) ----- */

typedef struct {
    char host[256];       /* host only, for connect() + SNI/cert check */
    char endpoint[300];   /* host[:port], as sent in the Host header */
    char port[16];
    int  use_tls;
    ocn_tls_client tls;    /* valid iff use_tls; CA-verifying config */
} enroll_ctx;

typedef struct {
    int         fd;
    int         tls;
    ocn_tls_conn conn;
} enroll_conn;

static int parse_url(const char *url, enroll_ctx *ctx) {
    memset(ctx, 0, sizeof *ctx);
    if (!oct_url_transport_ok(url)) return -1;   /* never in the clear but to loopback */
    const char *p = url;
    if (strncmp(p, "https://", 8) == 0) { p += 8; ctx->use_tls = 1; snprintf(ctx->port, sizeof ctx->port, "443"); }
    else if (strncmp(p, "http://", 7) == 0) { p += 7; ctx->use_tls = 0; snprintf(ctx->port, sizeof ctx->port, "80"); }
    else return -1;

    /* host, host:port, [v6] or [v6]:port (url.h); the Host header brackets v6. */
    size_t i = strcspn(p, "/");
    if (oct_url_authority(p, i, ctx->host, sizeof ctx->host, ctx->port, sizeof ctx->port) != 0) return -1;

    int is_default = (ctx->use_tls && strcmp(ctx->port, "443") == 0) ||
                     (!ctx->use_tls && strcmp(ctx->port, "80") == 0);
    if (oct_url_hostheader(ctx->host, is_default ? NULL : ctx->port,
                          ctx->endpoint, sizeof ctx->endpoint) != 0) return -1;
    return 0;
}

static int tcp_connect(const enroll_ctx *ctx) {
    /* Each address bounded (sock.h): a dead IPv6 route costs seconds, not minutes. */
    int fd = ocn_connect_any(ctx->host, atoi(ctx->port), OCN_CONNECT_PER_ADDR_MS);
    if (fd >= 0) {
        struct timeval tv = { 30, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    }
    return fd;
}

static int conn_open(enroll_conn *c, enroll_ctx *ctx) {
    memset(c, 0, sizeof *c);
    c->fd = tcp_connect(ctx);
    if (c->fd < 0) return -1;
    if (!ctx->use_tls) return 0;

    if (ocn_tls_conn_init(&c->conn, &ctx->tls.conf, c->fd) != 0) { close(c->fd); return -1; }
    if (ocn_tls_conn_set_hostname(&c->conn, ctx->host) != 0) { ocn_tls_conn_free(&c->conn); close(c->fd); return -1; }
    for (;;) {
        ocn_tls_status st = ocn_tls_handshake(&c->conn);
        if (st == OCN_TLS_OK) break;
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
        fprintf(stderr, "openchimed: enroll TLS handshake failed for %s\n", ctx->host);
        ocn_tls_conn_free(&c->conn); close(c->fd);
        return -1;
    }
    c->tls = 1;
    return 0;
}

static void conn_close(enroll_conn *c) {
    if (!c) return;
    if (c->tls) ocn_tls_conn_free(&c->conn);
    if (c->fd >= 0) close(c->fd);
    c->fd = -1; c->tls = 0;
}

static int conn_write(enroll_conn *c, const void *buf, size_t len) {
    const char *p = buf; size_t sent = 0;
    while (sent < len) {
        if (c->tls) {
            size_t n = 0;
            ocn_tls_status st = ocn_tls_write(&c->conn, p + sent, len - sent, &n);
            if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
            if (st != OCN_TLS_OK || n == 0) return -1;
            sent += n;
        } else {
            ssize_t n = write(c->fd, p + sent, len - sent);
            if (n <= 0) return -1;
            sent += (size_t)n;
        }
    }
    return 0;
}

static long conn_read(enroll_conn *c, void *buf, size_t cap) {
    if (c->tls) {
        for (;;) {
            size_t n = 0;
            ocn_tls_status st = ocn_tls_read(&c->conn, buf, cap, &n);
            if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
            if (st == OCN_TLS_CLOSED) return 0;
            if (st != OCN_TLS_OK) return -1;
            return (long)n;
        }
    }
    ssize_t n = read(c->fd, buf, cap);
    return (n < 0) ? -1 : (long)n;
}

/* POST a JSON body to `path`; fills *status and copies the (small) JSON reply
 * into `resp`. Returns 0 on a completed exchange, -1 on I/O error. */
static int post_json(enroll_ctx *ctx, const char *path, const char *body,
                     int *status, char *resp, size_t resp_cap, size_t *resp_len) {
    char req[1024];
    size_t blen = strlen(body);
    int n = snprintf(req, sizeof req,
        "POST %s HTTP/1.1\r\nHost: %s\r\nContent-Type: application/json\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n",
        path, ctx->endpoint, blen);
    if (n < 0 || n >= (int)sizeof req) return -1;
    {
        char url[700];
        snprintf(url, sizeof url, "%s://%s%s", ctx->use_tls ? "https" : "http", ctx->endpoint, path);
        ocd_https_req rq = { "POST", url, req, body, blen };
        ocd_https_resp hr;
        int h = ocd_https_seam_ask(&rq, &hr, NULL, 0);
        if (h == -1) return -1;
        if (h == 0) {
            size_t bl = hr.body_len < resp_cap - 1 ? hr.body_len : resp_cap - 1;
            memcpy(resp, hr.body, bl);
            resp[bl] = '\0';
            *resp_len = bl;
            *status = hr.status;
            ocd_https_resp_free(&hr);
            return 0;
        }
    }
    enroll_conn c;
    if (conn_open(&c, ctx) != 0) return -1;
    if (conn_write(&c, req, (size_t)n) != 0 || conn_write(&c, body, blen) != 0) {
        conn_close(&c);
        return -1;
    }

    /* Read the whole response (Connection: close → until EOF), then split head/body
     * and de-chunk if Transfer-Encoding: chunked. HTTP servers and proxies use
     * chunked for dynamic JSON, so there is no Content-Length to rely on. */
    char raw[16384];
    size_t total = 0;
    for (;;) {
        if (total >= sizeof raw - 1) break;
        long r = conn_read(&c, raw + total, sizeof raw - 1 - total);
        if (r < 0) { conn_close(&c); return -1; }
        if (r == 0) break;   /* EOF */
        total += (size_t)r;
    }
    conn_close(&c);
    raw[total] = '\0';

    char *term = strstr(raw, "\r\n\r\n");
    if (!term || strncmp(raw, "HTTP/1.", 7) != 0) return -1;
    *status = atoi(raw + 9);

    int chunked = 0;
    for (char *p = raw; p < term; ) {
        char *eol = strstr(p, "\r\n");
        if (!eol || eol > term) break;
        if (strncasecmp(p, "Transfer-Encoding:", 18) == 0 && strcasestr(p, "chunked")) chunked = 1;
        p = eol + 2;
    }

    char *respbody = term + 4;
    char *end = raw + total;
    size_t out = 0;
    if (chunked) {
        char *p = respbody;
        while (p < end) {
            char *nl = memchr(p, '\n', (size_t)(end - p));
            if (!nl) break;
            long sz = strtol(p, NULL, 16);   /* chunk size line (hex) */
            p = nl + 1;
            if (sz <= 0) break;              /* terminating 0-size chunk */
            if (p + sz > end) sz = (long)(end - p);
            if (out + (size_t)sz < resp_cap - 1) { memcpy(resp + out, p, (size_t)sz); out += (size_t)sz; }
            p += sz;
            if (p < end && *p == '\r') p++;
            if (p < end && *p == '\n') p++;  /* CRLF after chunk data */
        }
    } else {
        size_t blen = (size_t)(end - respbody);
        if (blen > resp_cap - 1) blen = resp_cap - 1;
        memcpy(resp, respbody, blen);
        out = blen;
    }
    resp[out] = '\0';
    *resp_len = out;
    return 0;
}

/* --- public: generate / build code / activate ------------------------------ */

int ocd_enroll_generate(char *privkey_pem, size_t privkey_cap,
                       char *audience, size_t audience_cap) {
    enroll_rng rng;
    if (rng_init(&rng) != 0) { rng_free(&rng); return -1; }

    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    int rc = -1;
    if (mbedtls_pk_setup(&pk, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) != 0) goto done;
    if (mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(pk),
                            mbedtls_ctr_drbg_random, &rng.drbg) != 0) goto done;
    if (mbedtls_pk_write_key_pem(&pk, (unsigned char *)privkey_pem, privkey_cap) != 0) goto done;

    uint8_t rnd[16];
    if (mbedtls_ctr_drbg_random(&rng.drbg, rnd, sizeof rnd) != 0) goto done;
    char b[32];
    size_t bl = 0;
    if (b64url(rnd, sizeof rnd, b, sizeof b, &bl) != 0) goto done;
    if (snprintf(audience, audience_cap, "ws_%s", b) >= (int)audience_cap) goto done;
    rc = 0;

done:
    mbedtls_pk_free(&pk);
    rng_free(&rng);
    return rc;
}

int ocd_enroll_build_code(const char *privkey_pem, const char *audience,
                         char *code, size_t code_cap) {
    enroll_rng rng;
    if (rng_init(&rng) != 0) { rng_free(&rng); return -1; }

    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    int rc = -1;
    if (mbedtls_pk_parse_key(&pk, (const unsigned char *)privkey_pem, strlen(privkey_pem) + 1,
                             NULL, 0, mbedtls_ctr_drbg_random, &rng.drbg) != 0) goto done;

    uint8_t der[256];
    int dl = mbedtls_pk_write_pubkey_der(&pk, der, sizeof der);
    if (dl < 0) goto done;
    const uint8_t *spki = der + sizeof der - dl;   /* written at the END of the buffer */

    char pk_b64[512];
    size_t pl = 0;
    if (b64_std(spki, (size_t)dl, pk_b64, sizeof pk_b64, &pl) != 0) goto done;

    char json[768];
    int jn = snprintf(json, sizeof json, "{\"aud\":\"%s\",\"pk\":\"%s\"}", audience, pk_b64);
    if (jn < 0 || jn >= (int)sizeof json) goto done;

    char payload[1100];
    size_t payl = 0;
    if (b64url((const uint8_t *)json, (size_t)jn, payload, sizeof payload, &payl) != 0) goto done;
    if (snprintf(code, code_cap, "oce1.%s", payload) >= (int)code_cap) goto done;
    rc = 0;

done:
    mbedtls_pk_free(&pk);
    rng_free(&rng);
    return rc;
}

/* Sign SHA-256("<prefix>|<aud>|<nonce>") → ASN.1 DER → base64. The prefix says
 * which proof it is, so a signature is good for that one and no other. */
static int sign_line(const char *privkey_pem, const char *prefix, const char *audience,
                     const char *nonce, char *sig_b64, size_t sig_cap) {
    enroll_rng rng;
    if (rng_init(&rng) != 0) { rng_free(&rng); return -1; }

    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    int rc = -1;
    if (mbedtls_pk_parse_key(&pk, (const unsigned char *)privkey_pem, strlen(privkey_pem) + 1,
                             NULL, 0, mbedtls_ctr_drbg_random, &rng.drbg) != 0) goto done;

    char msg[768];
    int mn = snprintf(msg, sizeof msg, "%s|%s|%s", prefix, audience, nonce);
    if (mn < 0 || mn >= (int)sizeof msg) goto done;

    uint8_t hash[32];
    if (mbedtls_sha256((const unsigned char *)msg, (size_t)mn, hash, 0) != 0) goto done;

    uint8_t der[MBEDTLS_PK_SIGNATURE_MAX_SIZE];
    size_t der_len = 0;
    if (mbedtls_pk_sign(&pk, MBEDTLS_MD_SHA256, hash, sizeof hash, der, sizeof der, &der_len,
                        mbedtls_ctr_drbg_random, &rng.drbg) != 0) goto done;

    size_t sl = 0;
    if (b64_std(der, der_len, sig_b64, sig_cap, &sl) != 0) goto done;
    rc = 0;

done:
    mbedtls_pk_free(&pk);
    rng_free(&rng);
    return rc;
}

int ocd_enroll_sign_proof(const char *privkey_pem, const char *audience, const char *nonce,
                         char *sig_b64, size_t sig_cap) {
    return sign_line(privkey_pem, "openchime-enroll-v1", audience, nonce, sig_b64, sig_cap);
}

int ocd_enroll_sign_address_proof(const char *privkey_pem, const char *audience, const char *nonce,
                                 char *sig_b64, size_t sig_cap) {
    return sign_line(privkey_pem, OCD_ADDRESS_PROOF_PREFIX, audience, nonce, sig_b64, sig_cap);
}

int ocd_enroll_sign_hooks(const char *privkey_pem, const char *audience, const char *nonce,
                          char *sig_b64, size_t sig_cap) {
    return sign_line(privkey_pem, OCD_HOOKS_PREFIX, audience, nonce, sig_b64, sig_cap);
}

int ocd_enroll_nonce_ok(const char *nonce, size_t len) {
    if (len != OCD_ADDRESS_NONCE_LEN) return 0;
    for (size_t i = 0; i < len; i++) {
        char c = nonce[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '_')) return 0;
    }
    return 1;
}

int ocd_enroll_address_body(const char *workspace_address, const char *tls_names, int port,
                           char *out, size_t cap) {
    if (!out || cap == 0) return -1;
    const char *from = workspace_address && workspace_address[0] ? workspace_address : tls_names;
    if (from) while (*from == ' ') from++;
    if (!from || !*from) {                       /* no name of its own */
        if (cap < 3) return -1;
        memcpy(out, "{}", 3);
        return 0;
    }
    size_t n = 0;
    while (from[n] && from[n] != ',' && from[n] != ' ') n++;
    if (n == 0 || n > 253) return -1;
    int dot = 0;
    for (size_t i = 0; i < n; i++) {
        char c = from[i];
        if (c == '.') dot = 1;
        else if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
            return -1;
    }
    if (!dot || from[0] == '-' || from[0] == '.' || from[n - 1] == '.' || from[n - 1] == '-') return -1;
    char host[254];
    for (size_t i = 0; i < n; i++) host[i] = (char)tolower((unsigned char)from[i]);
    host[n] = '\0';
    int w = port > 0 && port != 443 ? snprintf(out, cap, "{\"address\":\"%s:%d\"}", host, port)
                                    : snprintf(out, cap, "{\"address\":\"%s\"}", host);
    return w > 0 && (size_t)w < cap ? 0 : -1;
}

/* base64url (no padding) -> bytes. Returns the count, or -1. */
static long b64url_decode(const char *in, uint8_t *out, size_t cap) {
    size_t o = 0; uint32_t buf = 0; int bits = 0;
    for (const char *p = in; *p; p++) {
        int v;
        char c = *p;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '-') v = 62;
        else if (c == '_') v = 63;
        else return -1;
        buf = (buf << 6) | (uint32_t)v; bits += 6;
        if (bits >= 8) { bits -= 8; if (o >= cap) return -1; out[o++] = (uint8_t)((buf >> bits) & 0xFFu); }
    }
    return (long)o;
}

int ocd_enroll_sign_claim(const char *privkey_pem, const char *audience, const char *ticket_b64url,
                         char *pubkey_b64, size_t pubkey_cap, char *sig_b64, size_t sig_cap) {
    enroll_rng rng;
    if (rng_init(&rng) != 0) { rng_free(&rng); return -1; }

    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    int rc = -1;
    uint8_t ticket[64];
    long tl = b64url_decode(ticket_b64url, ticket, sizeof ticket);
    if (tl <= 0) goto done;
    if (mbedtls_pk_parse_key(&pk, (const unsigned char *)privkey_pem, strlen(privkey_pem) + 1,
                             NULL, 0, mbedtls_ctr_drbg_random, &rng.drbg) != 0) goto done;

    uint8_t der[256];
    int dl = mbedtls_pk_write_pubkey_der(&pk, der, sizeof der);
    if (dl < 0) goto done;
    const uint8_t *spki = der + sizeof der - dl;   /* written at the END of the buffer */
    size_t pl = 0;
    if (b64_std(spki, (size_t)dl, pubkey_b64, pubkey_cap, &pl) != 0) goto done;

    uint8_t th[32], kh[32];
    char th64[48], kh64[48];
    size_t n = 0;
    if (mbedtls_sha256(ticket, (size_t)tl, th, 0) != 0 ||
        mbedtls_sha256(spki, (size_t)dl, kh, 0) != 0) goto done;
    if (b64url(th, sizeof th, th64, sizeof th64, &n) != 0 ||
        b64url(kh, sizeof kh, kh64, sizeof kh64, &n) != 0) goto done;

    char msg[512];
    int mn = snprintf(msg, sizeof msg, "openchime-claim-v1|%s|%s|%s", audience, th64, kh64);
    if (mn < 0 || mn >= (int)sizeof msg) goto done;
    uint8_t hash[32];
    if (mbedtls_sha256((const unsigned char *)msg, (size_t)mn, hash, 0) != 0) goto done;

    uint8_t sig[MBEDTLS_PK_SIGNATURE_MAX_SIZE];
    size_t sig_len = 0;
    if (mbedtls_pk_sign(&pk, MBEDTLS_MD_SHA256, hash, sizeof hash, sig, sizeof sig, &sig_len,
                        mbedtls_ctr_drbg_random, &rng.drbg) != 0) goto done;
    size_t sl = 0;
    if (b64_std(sig, sig_len, sig_b64, sig_cap, &sl) != 0) goto done;
    rc = 0;

done:
    memset(ticket, 0, sizeof ticket);
    mbedtls_pk_free(&pk);
    rng_free(&rng);
    return rc;
}

ocd_enroll_result ocd_enroll_claim(const char *central_url, const char *audience,
                                 const char *privkey_pem, const char *ticket_b64url) {
    enroll_ctx ctx;
    if (parse_url(central_url, &ctx) != 0) return OCD_ENROLL_FAILED;
    if (ctx.use_tls && ocn_tls_client_init_ca(&ctx.tls) != 0) return OCD_ENROLL_FAILED;

    ocd_enroll_result result = OCD_ENROLL_FAILED;
    char pub[512], sig[256], body[1400];
    if (ocd_enroll_sign_claim(privkey_pem, audience, ticket_b64url, pub, sizeof pub, sig, sizeof sig) != 0)
        goto done;
    if (snprintf(body, sizeof body,
                 "{\"audienceId\":\"%s\",\"ticket\":\"%s\",\"publicKey\":\"%s\",\"signature\":\"%s\"}",
                 audience, ticket_b64url, pub, sig) >= (int)sizeof body) goto done;

    int status = 0;
    char resp[1024];
    size_t rlen = 0;
    if (post_json(&ctx, OCW_CENTRAL_ENROLL_CLAIM, body, &status, resp, sizeof resp, &rlen) != 0) {
        result = OCD_ENROLL_PENDING;          /* unreachable: worth another try */
        goto done;
    }
    if (status == 200) result = OCD_ENROLL_ACTIVE;
    else if (status == 429 || status >= 500) result = OCD_ENROLL_PENDING;
    else result = OCD_ENROLL_FAILED;          /* the ticket was refused; it will be again */

done:
    memset(body, 0, sizeof body);
    if (ctx.use_tls) ocn_tls_client_free(&ctx.tls);
    return result;
}

ocd_enroll_result ocd_enroll_activate(const char *central_url, const char *audience,
                                    const char *privkey_pem) {
    enroll_ctx ctx;
    if (parse_url(central_url, &ctx) != 0) return OCD_ENROLL_FAILED;
    if (ctx.use_tls && ocn_tls_client_init_ca(&ctx.tls) != 0) return OCD_ENROLL_FAILED;

    ocd_enroll_result result = OCD_ENROLL_FAILED;

    /* 1. challenge → nonce (404 = not yet reserved by the operator). */
    char body[256];
    if (snprintf(body, sizeof body, "{\"audienceId\":\"%s\"}", audience) >= (int)sizeof body) goto done;
    int status = 0;
    char resp[2048];
    size_t rlen = 0;
    if (post_json(&ctx, OCW_CENTRAL_ENROLL_CHALLENGE, body, &status, resp, sizeof resp, &rlen) != 0) goto done;
    if (status == 404) { result = OCD_ENROLL_PENDING; goto done; }
    if (status != 200) goto done;

    char nonce[256];
    if (!json_get_str(resp, rlen, "nonce", nonce, sizeof nonce)) goto done;

    /* 2. sign the proof. */
    char sig_b64[256];
    if (ocd_enroll_sign_proof(privkey_pem, audience, nonce, sig_b64, sizeof sig_b64) != 0) goto done;

    /* 3. confirm. */
    char body2[768];
    if (snprintf(body2, sizeof body2, "{\"audienceId\":\"%s\",\"nonce\":\"%s\",\"signature\":\"%s\"}",
                 audience, nonce, sig_b64) >= (int)sizeof body2) goto done;
    int status2 = 0;
    char resp2[1024];
    size_t rlen2 = 0;
    if (post_json(&ctx, OCW_CENTRAL_ENROLL_CONFIRM, body2, &status2, resp2, sizeof resp2, &rlen2) != 0) goto done;
    result = (status2 == 200) ? OCD_ENROLL_ACTIVE : OCD_ENROLL_FAILED;

done:
    if (ctx.use_tls) ocn_tls_client_free(&ctx.tls);
    return result;
}
