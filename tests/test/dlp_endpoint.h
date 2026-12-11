/* A stand-in DLP endpoint (docs/details/DLP.md): there is no real one to test
 * against, so this is the contract's check. A loopback server, HTTPS with a
 * certificate the test's own root issued (trusted through OPENCHIME_DLP_CA) or
 * plain HTTP, each connection served on a thread of its own and kept open
 * between requests as a real endpoint's would be.
 *
 * Every request is held to DLP v1 as DLP.md writes it -- the method, path and
 * content type; each field's presence and type; the version, kind and event;
 * the signature (the operator's HMAC, or central's ARCH-85 one) and its
 * timestamp; a file's base64 and its SHA-256 -- and one that breaks it is
 * answered 400 and counted as a violation, which fails the test that sent it.
 *
 * What it answers is scripted, request by request: a verdict, a status, a raw
 * body, delays, a trickled body, a close or a reset at any point. With no
 * script it is the reference endpoint REQ-277 asks for: a message containing
 * a US Social Security number is replaced with "[redacted SSN]" in its place,
 * a file containing one is blocked, anything else allowed. Header-only;
 * every function static. */
#ifndef OC_TEST_DLP_ENDPOINT_H
#define OC_TEST_DLP_ENDPOINT_H

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <mbedtls/base64.h>
#include <mbedtls/md.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>

#include "ocn/tls.h"
#include "oct/json.h"
#include "ocs/clock.h"

#define DLPE_SSN       "123-45-6789"
#define DLPE_REDACTED  "[redacted SSN]"
#define DLPE_SCRIPTS   64
#define DLPE_KEEP      32           /* request bodies kept, the latest */
#define DLPE_BODY_MAX  (40u * 1024u * 1024u)

/* How one request is answered. A zeroed script is the reference endpoint's
 * answer, at once, the connection kept. */
typedef struct {
    int         status;          /* 0: 200 */
    const char *body;            /* the answer's body as it is; NULL: the reference verdict */
    const char *headers;         /* extra header lines, each ending "\r\n" */
    int         delay_ms;        /* before anything is answered */
    int         trickle_ms;      /* the body a byte at a time, this far apart */
    int         no_answer;       /* the request read, then closed with nothing said */
    int         reset;           /* ...or reset (RST) */
    int         reset_mid;       /* the head and half the body, then a reset */
    int         chunked_cut;     /* chunked, closed before its last chunk */
    int         cl_more;         /* Content-Length says this many bytes more than come, then a close */
    int         cl_less;         /* Content-Length says this many bytes fewer than come */
    int         close_after;     /* the connection closed once answered, unannounced */
    int         no_length;       /* no Content-Length and not chunked: the close ends it */
    int         half_close;      /* once answered, its sending side shut, still reading: a close the client's writes do not see */
} dlpe_script;

typedef struct dlp_endpoint {
    int             lfd, port, tls;
    ocn_tls_server  srv;
    int             have_srv;
    int             stall_tls;           /* connections taken, never handshaken */
    char            path[64];            /* the path requests must ask for */
    /* The signature expected: the HMAC's secret, or central's audience and
     * the enrollment key whose public half verifies. */
    char            secret[128];
    char            audience[160];
    mbedtls_pk_context pub;
    int             have_pub;
    long            skew_s;              /* added to the clock the timestamp is judged by */

    pthread_mutex_t mu;
    pthread_t       th;
    int             stop;
    dlpe_script     scripts[DLPE_SCRIPTS];
    int             n_scripts, next_script;
    /* What was seen. */
    int             requests;            /* requests read whole */
    int             connections;         /* connections taken */
    int             violations;          /* requests that broke the contract */
    char            violation[256];      /* the first broken rule */
    char           *bodies[DLPE_KEEP];   /* the latest requests' bodies, heap, oldest first */
    char            heads[DLPE_KEEP][2048];
    int             n_bodies;
    int             live;                /* connection threads still running */
} dlp_endpoint;

/* ---- the contract's check ---- */

static int dlpe_hex_n(const char *s, size_t n) {
    if (strlen(s) != n) return 0;
    for (size_t i = 0; i < n; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return 0;
    return 1;
}

static int dlpe_is(const oct_json *d, int i, int type) { return i >= 0 && i < d->n && (int)d->t[i].type == type; }

static int dlpe_num(const oct_json *d, int i) {
    uint64_t v;
    return dlpe_is(d, i, JSMN_PRIMITIVE) && oct_json_u64(d, i, &v) == 0;
}

static void dlpe_violate(dlp_endpoint *e, const char *why) {
    pthread_mutex_lock(&e->mu);
    if (!e->violations++) snprintf(e->violation, sizeof e->violation, "%s", why);
    pthread_mutex_unlock(&e->mu);
}

/* A header's value from `head`, trimmed; 1 if present. */
static int dlpe_header(const char *head, const char *name, char *out, size_t cap) {
    size_t nl = strlen(name);
    for (const char *p = strstr(head, "\r\n"); p; p = strstr(p + 2, "\r\n")) {
        const char *h = p + 2;
        if (!strncasecmp(h, name, nl) && h[nl] == ':') {
            const char *v = h + nl + 1;
            while (*v == ' ') v++;
            size_t n = strcspn(v, "\r\n");
            if (n >= cap) n = cap - 1;
            memcpy(out, v, n);
            out[n] = '\0';
            return 1;
        }
    }
    return 0;
}

/* The signature: 0 good, or the rule broken. */
static const char *dlpe_check_sig(dlp_endpoint *e, const char *head, const char *body, size_t len) {
    char ts[32], sig[600];
    if (!dlpe_header(head, "X-OpenChime-Timestamp", ts, sizeof ts)) return "no timestamp";
    long t = atol(ts);
    long now = (long)ocs_clock_wall_s() + e->skew_s;
    if (t < now - 300 || t > now + 300) return "timestamp more than 5 minutes off";
    if (!dlpe_header(head, "X-OpenChime-Signature", sig, sizeof sig)) return "no signature";
    if (e->secret[0]) {
        const mbedtls_md_info_t *sha = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
        mbedtls_md_context_t c;
        unsigned char mac[32];
        char pre[48];
        int pn = snprintf(pre, sizeof pre, "v0:%ld:", t);
        mbedtls_md_init(&c);
        int bad = mbedtls_md_setup(&c, sha, 1) || mbedtls_md_hmac_starts(&c, (const unsigned char *)e->secret, strlen(e->secret)) ||
                  mbedtls_md_hmac_update(&c, (const unsigned char *)pre, (size_t)pn) ||
                  mbedtls_md_hmac_update(&c, (const unsigned char *)body, len) || mbedtls_md_hmac_finish(&c, mac);
        mbedtls_md_free(&c);
        if (bad) return "HMAC failed";
        char want[3 + 65];
        memcpy(want, "v0=", 3);
        for (int i = 0; i < 32; i++) snprintf(want + 3 + 2 * i, 3, "%02x", mac[i]);
        return strcmp(sig, want) ? "HMAC signature does not match" : NULL;
    }
    if (!e->have_pub) return "no key to verify central's signature";
    char aud[200], ver[8];
    if (!dlpe_header(head, "X-OpenChime-Audience", aud, sizeof aud) || strcmp(aud, e->audience)) return "wrong audience";
    if (!dlpe_header(head, "X-OpenChime-Signature-Version", ver, sizeof ver) || strcmp(ver, "2")) return "not signature version 2";
    uint8_t bh[32], h[32], raw[200];
    size_t rawlen = 0;
    mbedtls_sha256((const unsigned char *)body, len, bh, 0);
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", bh[i]);
    char canon[800];
    int cn = snprintf(canon, sizeof canon, "openchime-machine-v2|POST|%s|%s|%ld|%s", e->path, e->audience, t, hex);
    mbedtls_sha256((const unsigned char *)canon, (size_t)cn, h, 0);
    if (mbedtls_base64_decode(raw, sizeof raw, &rawlen, (const unsigned char *)sig, strlen(sig)) != 0) return "signature not base64";
    return mbedtls_pk_verify(&e->pub, MBEDTLS_MD_SHA256, h, sizeof h, raw, rawlen) ? "central's signature does not verify" : NULL;
}

/* The body against DLP v1: NULL, or the rule broken. */
static const char *dlpe_check_body(const char *body, size_t len, int *is_file) {
    oct_json d;
    *is_file = 0;
    if (oct_json_parse(&d, body, len) != 0) return "not JSON";
    const char *why = NULL;
    char s[160];
    uint64_t v = 0;
    int i;
    if (!dlpe_is(&d, 0, JSMN_OBJECT)) { why = "not an object"; goto out; }
    if ((i = oct_json_get(&d, 0, "version")) < 0 || oct_json_u64(&d, i, &v) || v != 1) { why = "version is not 1"; goto out; }
    if (oct_json_get_str(&d, 0, "kind", s, sizeof s)) { why = "no kind"; goto out; }
    *is_file = !strcmp(s, "file");
    if (!*is_file && strcmp(s, "message")) { why = "unknown kind"; goto out; }
    if (oct_json_get_str(&d, 0, "request_id", s, sizeof s) || !dlpe_hex_n(s, 32)) { why = "request_id is not 32 hex digits"; goto out; }
    if (!dlpe_is(&d, oct_json_get(&d, 0, "workspace"), JSMN_STRING)) { why = "no workspace"; goto out; }
    int ch = oct_json_get(&d, 0, "channel"), au = oct_json_get(&d, 0, "author");
    if (!dlpe_is(&d, ch, JSMN_OBJECT) || !dlpe_num(&d, oct_json_get(&d, ch, "id")) ||
        oct_json_get_str(&d, ch, "kind", s, sizeof s) ||
        (strcmp(s, "public") && strcmp(s, "private") && strcmp(s, "dm") && strcmp(s, "group_dm")) ||
        !dlpe_is(&d, oct_json_get(&d, ch, "name"), JSMN_STRING)) { why = "channel is not {id, kind, name}"; goto out; }
    if (!dlpe_is(&d, au, JSMN_OBJECT) || !dlpe_num(&d, oct_json_get(&d, au, "id")) ||
        !dlpe_is(&d, oct_json_get(&d, au, "name"), JSMN_STRING) ||
        !dlpe_is(&d, oct_json_get(&d, au, "email"), JSMN_STRING)) { why = "author is not {id, name, email}"; goto out; }
    if (!dlpe_num(&d, oct_json_get(&d, 0, "ts"))) { why = "no ts"; goto out; }
    if (!*is_file) {
        if (oct_json_get_str(&d, 0, "event", s, sizeof s) ||
            (strcmp(s, "send") && strcmp(s, "edit") && strcmp(s, "schedule") && strcmp(s, "webhook") &&
             strcmp(s, "widget") && strcmp(s, "transcript"))) { why = "unknown event"; goto out; }
        if (!dlpe_num(&d, oct_json_get(&d, 0, "thread_root")) || !dlpe_num(&d, oct_json_get(&d, 0, "message_id"))) {
            why = "no thread_root or message_id"; goto out;
        }
        if (!dlpe_is(&d, oct_json_get(&d, 0, "text"), JSMN_STRING)) { why = "text is not a string"; goto out; }
        int x = oct_json_get(&d, 0, "extra_text"), a = oct_json_get(&d, 0, "attachments");
        if (!dlpe_is(&d, x, JSMN_ARRAY) || !dlpe_is(&d, a, JSMN_ARRAY)) { why = "extra_text or attachments is not an array"; goto out; }
        for (int k = 0, j = x + 1; k < d.t[x].size; k++, j = oct_json_skip(&d, j))
            if (!dlpe_is(&d, j, JSMN_STRING)) { why = "extra_text holds a non-string"; goto out; }
        for (int k = 0, j = a + 1; k < d.t[a].size; k++, j = oct_json_skip(&d, j))
            if (!dlpe_num(&d, j)) { why = "attachments holds a non-number"; goto out; }
    } else {
        int f = oct_json_get(&d, 0, "file");
        uint64_t size = 0;
        char sha[80];
        if (!dlpe_is(&d, f, JSMN_OBJECT) || !dlpe_num(&d, oct_json_get(&d, f, "id")) ||
            !dlpe_is(&d, oct_json_get(&d, f, "name"), JSMN_STRING) || !dlpe_is(&d, oct_json_get(&d, f, "mime"), JSMN_STRING) ||
            oct_json_u64(&d, oct_json_get(&d, f, "size"), &size) || oct_json_get_str(&d, f, "sha256", sha, sizeof sha) ||
            !dlpe_hex_n(sha, 64)) { why = "file is not {id, name, mime, size, sha256}"; goto out; }
        int c = oct_json_get(&d, 0, "content_base64");
        if (!dlpe_is(&d, c, JSMN_STRING)) { why = "no content_base64"; goto out; }
        size_t b64n = (size_t)(d.t[c].end - d.t[c].start), got = 0;
        unsigned char *raw = malloc(b64n + 1);
        if (!raw || mbedtls_base64_decode(raw, b64n + 1, &got, (const unsigned char *)body + d.t[c].start, b64n) != 0) {
            free(raw); why = "content_base64 is not base64"; goto out;
        }
        uint8_t h[32];
        mbedtls_sha256(raw, got, h, 0);
        free(raw);
        char hx[65];
        for (int k = 0; k < 32; k++) snprintf(hx + 2 * k, 3, "%02x", h[k]);
        if (got != size) why = "content's length is not the file's size";
        else if (strcmp(hx, sha)) why = "content's SHA-256 is not the file's";
    }
out:
    oct_json_free(&d);
    return why;
}

/* `s` with every SSN replaced, JSON-escaped and quoted, appended to `out`. */
static void dlpe_redact_json(const char *s, size_t n, char *out, size_t cap) {
    size_t o = strlen(out);
    if (o + 2 >= cap) return;
    out[o++] = '"';
    for (size_t i = 0; i < n && o + 20 < cap; ) {
        if (n - i >= 11 && !memcmp(s + i, DLPE_SSN, 11)) {
            o += (size_t)snprintf(out + o, cap - o, "%s", DLPE_REDACTED);
            i += 11;
            continue;
        }
        unsigned char ch = (unsigned char)s[i++];
        if (ch == '"' || ch == '\\') { out[o++] = '\\'; out[o++] = (char)ch; }
        else if (ch == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (ch < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", ch);
        else out[o++] = (char)ch;
    }
    out[o++] = '"';
    out[o] = '\0';
}

/* The reference endpoint's verdict for a request that kept the contract. */
static char *dlpe_reference(const char *body, size_t len, int is_file) {
    size_t cap = len * 2 + 256;
    char *a = calloc(1, cap);
    if (!a) return NULL;
    oct_json d;
    if (oct_json_parse(&d, body, len) != 0) { snprintf(a, cap, "{\"verdict\":\"allow\"}"); return a; }
    if (is_file) {
        int c = oct_json_get(&d, 0, "content_base64");
        size_t b64n = (size_t)(d.t[c].end - d.t[c].start), got = 0;
        unsigned char *raw = malloc(b64n + 1);
        int has = raw && mbedtls_base64_decode(raw, b64n + 1, &got, (const unsigned char *)body + d.t[c].start, b64n) == 0 &&
                  memmem(raw, got, DLPE_SSN, 11) != NULL;
        free(raw);
        snprintf(a, cap, has ? "{\"version\":1,\"verdict\":\"block\",\"reason\":\"contains a US Social Security number\"}"
                             : "{\"version\":1,\"verdict\":\"allow\"}");
        oct_json_free(&d);
        return a;
    }
    /* A message: any of its texts holding one is replaced, every text given back. */
    int ti = oct_json_get(&d, 0, "text"), xi = oct_json_get(&d, 0, "extra_text");
    size_t tl = 0;
    char *t = malloc((size_t)(d.t[ti].end - d.t[ti].start) + 1);
    long tn = t ? oct_json_unescape(body + d.t[ti].start, (size_t)(d.t[ti].end - d.t[ti].start), t, (size_t)(d.t[ti].end - d.t[ti].start) + 1) : -1;
    if (tn >= 0) tl = (size_t)tn;
    int found = tn >= 0 && memmem(t, tl, DLPE_SSN, 11) != NULL;
    for (int k = 0, j = xi + 1; k < d.t[xi].size; k++, j = oct_json_skip(&d, j))
        if (memmem(body + d.t[j].start, (size_t)(d.t[j].end - d.t[j].start), DLPE_SSN, 11)) found = 1;
    if (!found) { snprintf(a, cap, "{\"version\":1,\"verdict\":\"allow\"}"); free(t); oct_json_free(&d); return a; }
    snprintf(a, cap, "{\"version\":1,\"verdict\":\"replace\",\"text\":");
    dlpe_redact_json(t ? t : "", tl, a, cap);
    strncat(a, ",\"extra_text\":[", cap - strlen(a) - 1);
    for (int k = 0, j = xi + 1; k < d.t[xi].size; k++, j = oct_json_skip(&d, j)) {
        size_t rn = (size_t)(d.t[j].end - d.t[j].start);
        char *x = malloc(rn + 1);
        long xn = x ? oct_json_unescape(body + d.t[j].start, rn, x, rn + 1) : -1;
        if (k) strncat(a, ",", cap - strlen(a) - 1);
        dlpe_redact_json(x ? x : "", xn > 0 ? (size_t)xn : 0, a, cap);
        free(x);
    }
    strncat(a, "]}", cap - strlen(a) - 1);
    free(t);
    oct_json_free(&d);
    return a;
}

/* ---- the server ---- */

typedef struct { dlp_endpoint *e; int fd; ocn_tls_conn tc; int tls; } dlpe_conn;

static long dlpe_read(dlpe_conn *c, void *buf, size_t cap) {
    if (!c->tls) {
        ssize_t n = recv(c->fd, buf, cap, 0);
        return n < 0 ? -1 : (long)n;
    }
    for (;;) {
        size_t n = 0;
        ocn_tls_status st = ocn_tls_read(&c->tc, buf, cap, &n);
        if (st == OCN_TLS_OK) return (long)n;
        if (st == OCN_TLS_CLOSED) return 0;
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) {
            struct pollfd pf = { c->fd, (short)(st == OCN_TLS_WANT_READ ? POLLIN : POLLOUT), 0 };
            if (poll(&pf, 1, 100) < 0) return -1;
            if (__atomic_load_n(&c->e->stop, __ATOMIC_ACQUIRE)) return -1;
            continue;
        }
        return -1;
    }
}

static int dlpe_write(dlpe_conn *c, const void *buf, size_t len) {
    const char *p = buf;
    while (len) {
        size_t n = 0;
        if (c->tls) {
            ocn_tls_status st = ocn_tls_write(&c->tc, p, len, &n);
            if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) {
                struct pollfd pf = { c->fd, POLLOUT, 0 };
                poll(&pf, 1, 100);
                continue;
            }
            if (st != OCN_TLS_OK) return -1;
        } else {
            ssize_t w = send(c->fd, p, len, MSG_NOSIGNAL);
            if (w <= 0) return -1;
            n = (size_t)w;
        }
        p += n; len -= n;
    }
    return 0;
}

static void dlpe_sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

static void dlpe_reset(int fd) {
    struct linger l = { 1, 0 };
    setsockopt(fd, SOL_SOCKET, SO_LINGER, &l, sizeof l);
}

/* One request read whole: its head and body (heap). 1, 0 at a clean close, -1. */
static int dlpe_read_request(dlpe_conn *c, char **head, char **body, size_t *blen) {
    size_t cap = 8192, n = 0;
    char *b = malloc(cap + 1);
    if (!b) return -1;
    for (;;) {
        char *end = n ? memmem(b, n, "\r\n\r\n", 4) : NULL;
        if (end) {
            size_t hl = (size_t)(end - b) + 4;
            b[hl - 2] = '\0';
            char cl[32];
            size_t want = dlpe_header(b, "Content-Length", cl, sizeof cl) ? (size_t)strtoull(cl, NULL, 10) : 0;
            b[hl - 2] = '\r';
            if (want > DLPE_BODY_MAX) { free(b); return -1; }
            if (n - hl >= want) {
                *head = malloc(hl + 1);
                *body = malloc(want + 1);
                if (!*head || !*body) { free(*head); free(*body); free(b); return -1; }
                memcpy(*head, b, hl); (*head)[hl] = '\0';
                memcpy(*body, b + hl, want); (*body)[want] = '\0';
                *blen = want;
                free(b);
                return 1;
            }
            if (hl + want > cap) {
                char *g = realloc(b, hl + want + 1);
                if (!g) { free(b); return -1; }
                b = g; cap = hl + want;
            }
        } else if (n == cap) {
            char *g = realloc(b, cap * 2 + 1);
            if (!g) { free(b); return -1; }
            b = g; cap *= 2;
        }
        long got = dlpe_read(c, b + n, cap - n);
        if (got <= 0) { free(b); return n ? -1 : 0; }
        n += (size_t)got;
    }
}

static void *dlpe_conn_main(void *arg) {
    dlpe_conn *c = arg;
    dlp_endpoint *e = c->e;
    if (c->tls) {
        if (ocn_tls_conn_init(&c->tc, &e->srv.conf, c->fd) != 0) goto done;
        for (;;) {
            ocn_tls_status st = ocn_tls_handshake(&c->tc);
            if (st == OCN_TLS_OK) break;
            if (st != OCN_TLS_WANT_READ && st != OCN_TLS_WANT_WRITE) goto done;
            struct pollfd pf = { c->fd, (short)(st == OCN_TLS_WANT_READ ? POLLIN : POLLOUT), 0 };
            poll(&pf, 1, 100);
            if (__atomic_load_n(&e->stop, __ATOMIC_ACQUIRE)) goto done;
        }
    }
    for (;;) {
        char *head = NULL, *body = NULL;
        size_t blen = 0;
        int r = dlpe_read_request(c, &head, &body, &blen);
        if (r <= 0) break;
        /* The contract, then the script. */
        int is_file = 0;
        const char *why = NULL;
        char path[256] = "", ctype[64] = "";
        sscanf(head, "POST %255s HTTP/1.1", path);
        if (strncmp(head, "POST ", 5)) why = "not a POST";
        else if (strcmp(path, e->path)) why = "not the endpoint's path";
        else if (!dlpe_header(head, "Content-Type", ctype, sizeof ctype) || strcmp(ctype, "application/json")) why = "not application/json";
        else if (!(why = dlpe_check_body(body, blen, &is_file))) why = dlpe_check_sig(e, head, body, blen);
        dlpe_script s;
        memset(&s, 0, sizeof s);
        pthread_mutex_lock(&e->mu);
        e->requests++;
        if (e->n_bodies == DLPE_KEEP) {
            free(e->bodies[0]);
            memmove(e->bodies, e->bodies + 1, (DLPE_KEEP - 1) * sizeof e->bodies[0]);
            memmove(e->heads, e->heads + 1, (DLPE_KEEP - 1) * sizeof e->heads[0]);
            e->n_bodies--;
        }
        e->bodies[e->n_bodies] = strdup(body);
        snprintf(e->heads[e->n_bodies], sizeof e->heads[0], "%s", head);
        e->n_bodies++;
        if (e->next_script < e->n_scripts) s = e->scripts[e->next_script++];
        pthread_mutex_unlock(&e->mu);
        char *ref = NULL;
        const char *answer;
        int status = s.status ? s.status : 200;
        if (why) {
            dlpe_violate(e, why);
            status = 400;
            answer = why;
        } else {
            answer = s.body ? s.body : (ref = dlpe_reference(body, blen, is_file));
        }
        free(head);
        free(body);
        if (s.delay_ms) dlpe_sleep_ms(s.delay_ms);
        if (s.reset || s.no_answer) {
            if (s.reset) dlpe_reset(c->fd);
            free(ref);
            break;
        }
        size_t alen = answer ? strlen(answer) : 0;
        char h[1024];
        int hn;
        if (s.chunked_cut)
            hn = snprintf(h, sizeof h, "HTTP/1.1 %d X\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\n%s\r\n%zx\r\n",
                          status, s.headers ? s.headers : "", alen);
        else if (s.no_length)
            hn = snprintf(h, sizeof h, "HTTP/1.1 %d X\r\nContent-Type: application/json\r\nConnection: close\r\n%s\r\n",
                          status, s.headers ? s.headers : "");
        else
            hn = snprintf(h, sizeof h, "HTTP/1.1 %d X\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n%s%s\r\n",
                          status, alen + (size_t)s.cl_more - (alen >= (size_t)s.cl_less ? (size_t)s.cl_less : alen),
                          "", s.headers ? s.headers : "");
        int ok = dlpe_write(c, h, (size_t)hn) == 0;
        if (ok && s.reset_mid) {
            dlpe_write(c, answer, alen / 2);
            dlpe_reset(c->fd);
            free(ref);
            break;
        }
        if (ok && s.trickle_ms) {
            for (size_t k = 0; ok && k < alen; k++) {
                dlpe_sleep_ms(s.trickle_ms);
                ok = dlpe_write(c, answer + k, 1) == 0;
            }
        } else if (ok && alen) ok = dlpe_write(c, answer, alen) == 0;
        free(ref);
        if (ok && s.half_close) { shutdown(c->fd, SHUT_WR); continue; }
        if (!ok || s.chunked_cut || s.cl_more || s.no_length || s.close_after) break;
    }
done:
    if (c->tls) ocn_tls_conn_free(&c->tc);
    close(c->fd);
    pthread_mutex_lock(&e->mu);
    e->live--;
    pthread_mutex_unlock(&e->mu);
    free(c);
    return NULL;
}

static void *dlpe_accept_main(void *arg) {
    dlp_endpoint *e = arg;
    while (!__atomic_load_n(&e->stop, __ATOMIC_ACQUIRE)) {
        struct pollfd pf = { e->lfd, POLLIN, 0 };
        if (poll(&pf, 1, 50) <= 0) continue;
        int fd = accept(e->lfd, NULL, NULL);
        if (fd < 0) continue;
        pthread_mutex_lock(&e->mu);
        e->connections++;
        int stall = e->stall_tls;
        pthread_mutex_unlock(&e->mu);
        if (stall) {
            /* Taken and held: no handshake ever comes. Closed at the end. */
            pthread_mutex_lock(&e->mu);
            e->live++;
            pthread_mutex_unlock(&e->mu);
            dlpe_conn *c = calloc(1, sizeof *c);
            if (!c) { close(fd); continue; }
            c->e = e; c->fd = fd;
            while (!__atomic_load_n(&e->stop, __ATOMIC_ACQUIRE)) dlpe_sleep_ms(20);
            close(fd);
            free(c);
            pthread_mutex_lock(&e->mu);
            e->live--;
            pthread_mutex_unlock(&e->mu);
            continue;
        }
        dlpe_conn *c = calloc(1, sizeof *c);
        if (!c) { close(fd); continue; }
        c->e = e; c->fd = fd; c->tls = e->tls;
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        pthread_mutex_lock(&e->mu);
        e->live++;
        pthread_mutex_unlock(&e->mu);
        pthread_t t;
        if (pthread_create(&t, NULL, dlpe_conn_main, c) != 0) {
            close(fd); free(c);
            pthread_mutex_lock(&e->mu);
            e->live--;
            pthread_mutex_unlock(&e->mu);
            continue;
        }
        pthread_detach(t);
    }
    return NULL;
}

/* Start on loopback: HTTPS with the certificate and key files given, or plain
 * HTTP when `cert` is NULL. Requests must ask for `path` and carry the HMAC of
 * `secret`, or (secret NULL) central's signature by `privkey_pem` for
 * `audience`. 0, or -1. */
static int dlpe_start(dlp_endpoint *e, const char *cert, const char *key, const char *path,
                      const char *secret, const char *privkey_pem, const char *audience) {
    memset(e, 0, sizeof *e);
    pthread_mutex_init(&e->mu, NULL);
    snprintf(e->path, sizeof e->path, "%s", path);
    if (secret) snprintf(e->secret, sizeof e->secret, "%s", secret);
    if (privkey_pem) {
        mbedtls_pk_init(&e->pub);
        if (mbedtls_pk_parse_key(&e->pub, (const unsigned char *)privkey_pem, strlen(privkey_pem) + 1, NULL, 0, NULL, NULL) != 0)
            return -1;
        e->have_pub = 1;
        snprintf(e->audience, sizeof e->audience, "%s", audience ? audience : "");
    }
    if (cert) {
        if (ocn_tls_server_init(&e->srv, cert, key) != 0) return -1;
        e->have_srv = e->tls = 1;
    }
    e->lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (e->lfd < 0) return -1;
    int one = 1;
    setsockopt(e->lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof a;
    if (bind(e->lfd, (struct sockaddr *)&a, sizeof a) != 0 || listen(e->lfd, 64) != 0 ||
        getsockname(e->lfd, (struct sockaddr *)&a, &al) != 0) return -1;
    e->port = ntohs(a.sin_port);
    return pthread_create(&e->th, NULL, dlpe_accept_main, e) == 0 ? 0 : -1;
}

/* Answer the next requests so, in order; past them, as the reference does. */
static void dlpe_script_add(dlp_endpoint *e, dlpe_script s) {
    pthread_mutex_lock(&e->mu);
    if (e->n_scripts < DLPE_SCRIPTS) e->scripts[e->n_scripts++] = s;
    pthread_mutex_unlock(&e->mu);
}

/* Forget the scripts and what was seen; the connections stay. */
static void dlpe_reset_seen(dlp_endpoint *e) {
    pthread_mutex_lock(&e->mu);
    e->n_scripts = e->next_script = 0;
    e->requests = e->connections = e->violations = 0;
    e->violation[0] = '\0';
    for (int i = 0; i < e->n_bodies; i++) free(e->bodies[i]);
    e->n_bodies = 0;
    pthread_mutex_unlock(&e->mu);
}

static int dlpe_requests(dlp_endpoint *e) {
    pthread_mutex_lock(&e->mu);
    int n = e->requests;
    pthread_mutex_unlock(&e->mu);
    return n;
}

OC_UNUSED static int dlpe_connections(dlp_endpoint *e) {
    pthread_mutex_lock(&e->mu);
    int n = e->connections;
    pthread_mutex_unlock(&e->mu);
    return n;
}

static int dlpe_violations(dlp_endpoint *e) {
    pthread_mutex_lock(&e->mu);
    int n = e->violations;
    if (n) printf("  dlp endpoint: %d request(s) broke the contract; the first: %s\n", n, e->violation);
    pthread_mutex_unlock(&e->mu);
    return n;
}

/* The latest request's body (a copy, heap), or NULL. */
static char *dlpe_last_body(dlp_endpoint *e) {
    pthread_mutex_lock(&e->mu);
    char *b = e->n_bodies ? strdup(e->bodies[e->n_bodies - 1]) : NULL;
    pthread_mutex_unlock(&e->mu);
    return b;
}

static void dlpe_stop(dlp_endpoint *e) {
    __atomic_store_n(&e->stop, 1, __ATOMIC_RELEASE);
    pthread_join(e->th, NULL);
    for (int i = 0; i < 200; i++) {
        pthread_mutex_lock(&e->mu);
        int live = e->live;
        pthread_mutex_unlock(&e->mu);
        if (!live) break;
        dlpe_sleep_ms(10);
    }
    if (e->lfd >= 0) close(e->lfd);
    for (int i = 0; i < e->n_bodies; i++) free(e->bodies[i]);
    if (e->have_srv) ocn_tls_server_free(&e->srv);
    if (e->have_pub) mbedtls_pk_free(&e->pub);
    pthread_mutex_destroy(&e->mu);
}

#endif /* OC_TEST_DLP_ENDPOINT_H */
