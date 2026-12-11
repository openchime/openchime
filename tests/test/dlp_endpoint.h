/* A stand-in DLP endpoint (docs/details/DLP.md): there is no real one to test
 * against, so this is the contract's check. It is the peer of the kept
 * connection's dialer (https_client.h, ocd_https_dialer): the daemon's client
 * writes to it and reads from it on the test's own thread, with no socket and
 * no thread, and time passes only where it advances the held clock -- a slow
 * answer, a trickled body, a connect or a handshake that never finishes.
 *
 * Every request is held to DLP v1 as DLP.md writes it -- the method, path and
 * content type; each field's presence and type; the version, kind and event;
 * the signature (the operator's HMAC, or central's ARCH-85 one) and its
 * timestamp; a file's base64 and its SHA-256 -- and one that breaks it is
 * answered 400 and counted as a violation, which fails the test that sent it.
 *
 * What it answers is scripted, request by request: a verdict, a status, a raw
 * body, time passing first or between bytes, a close or a reset at any point.
 * With no script it is the reference endpoint REQ-277 asks for: a message
 * containing a US Social Security number is replaced with "[redacted SSN]" in
 * its place, a file containing one is blocked, anything else allowed. How a
 * connection is made is scripted too (refused, unresolved, too slow, a
 * certificate refused). Header-only; every function static. */
#ifndef OC_TEST_DLP_ENDPOINT_H
#define OC_TEST_DLP_ENDPOINT_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <mbedtls/base64.h>
#include <mbedtls/md.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>

#include "ocd/https_client.h"
#include "oct/json.h"
#include "ocs/clock.h"

#define DLPE_SSN       "123-45-6789"
#define DLPE_REDACTED  "[redacted SSN]"
#define DLPE_SCRIPTS   64
#define DLPE_KEEP      32           /* request bodies kept, the latest */
#define DLPE_HOST      "dlp.test"   /* the one host it answers as */

/* How one request is answered. A zeroed script is the reference endpoint's
 * answer, at once, the connection kept. */
typedef struct {
    int         status;          /* 0: 200 */
    const char *body;            /* the answer's body as it is; NULL: the reference verdict */
    const char *headers;         /* extra header lines, each ending "\r\n" */
    int         delay_ms;        /* the held clock moved this far before anything is answered */
    int         trickle_ms;      /* the body a byte at a time, the clock moved this far before each */
    int         no_answer;       /* the request read, then closed with nothing said */
    int         reset;           /* ...or reset */
    int         reset_mid;       /* the head and half the body, then a reset */
    int         chunked_cut;     /* chunked, closed before its last chunk */
    int         cl_more;         /* Content-Length says this many bytes more than come, then a close */
    int         cl_less;         /* Content-Length says this many bytes fewer than come */
    int         close_after;     /* the connection closed once answered, unannounced */
    int         no_length;       /* no Content-Length and not chunked: the close ends it */
    int         half_close;      /* once answered, closed for sending and still reading: a close the
                                    client's writes do not see */
} dlpe_script;

/* How the next connections are made. */
typedef struct {
    int refuse;                  /* this many refused */
    int slow_ms;                 /* each takes this long (the clock moved), then fails as too slow */
    int tls_refused;             /* this many with the certificate refused */
} dlpe_dials;

typedef struct dlpe_conn dlpe_conn;

typedef struct dlp_endpoint {
    char            path[64];            /* the path requests must ask for */
    /* The signature expected: the HMAC's secret, or central's audience and
     * the enrollment key whose public half verifies. */
    char            secret[128];
    char            audience[160];
    mbedtls_pk_context pub;
    int             have_pub;
    long            skew_s;              /* added to the clock the timestamp is judged by */
    dlpe_script     scripts[DLPE_SCRIPTS];
    int             n_scripts, next_script;
    dlpe_dials      dials;
    /* What was seen. */
    int             requests;            /* requests read whole */
    int             connections;         /* connections made */
    int             violations;          /* requests that broke the contract */
    char            violation[256];      /* the first broken rule */
    char           *bodies[DLPE_KEEP];   /* the latest requests' bodies, heap, oldest first */
    int             n_bodies;
    dlpe_conn      *conns;               /* open, for the stop */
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
    if (!e->violations++) snprintf(e->violation, sizeof e->violation, "%s", why);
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

/* ---- the peer ---- */

struct dlpe_conn {
    dlp_endpoint *e;
    char        *in;           /* the request so far */
    size_t       in_len, in_cap;
    char        *out;          /* the answer to be read */
    size_t       out_len, out_off;
    int          delay_ms, trickle_ms;   /* still to pass, before the answer and between its bytes */
    int          end;          /* after the answer: 0 kept, 1 closed, 2 reset */
    int          closed;       /* the far end closed: reading gives 0, writing fails */
    int          half;         /* closed for sending, still reading */
    int          half_after;   /* ...once the answer has been read */
    int          reset;        /* reading gives -1 */
    dlpe_conn   *next;
};

static void dlpe_keep_body(dlp_endpoint *e, const char *body) {
    if (e->n_bodies == DLPE_KEEP) {
        free(e->bodies[0]);
        memmove(e->bodies, e->bodies + 1, (DLPE_KEEP - 1) * sizeof e->bodies[0]);
        e->n_bodies--;
    }
    e->bodies[e->n_bodies++] = strdup(body);
}

/* A whole request in `c->in`: answer it as its script says. */
static void dlpe_answer(dlpe_conn *c, const char *head, const char *body, size_t blen) {
    dlp_endpoint *e = c->e;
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
    e->requests++;
    dlpe_keep_body(e, body);
    if (e->next_script < e->n_scripts) s = e->scripts[e->next_script++];
    char *ref = NULL;
    const char *answer;
    int status = s.status ? s.status : 200;
    if (why) { dlpe_violate(e, why); status = 400; answer = why; }
    else answer = s.body ? s.body : (ref = dlpe_reference(body, blen, is_file));
    c->delay_ms = s.delay_ms;
    c->trickle_ms = s.trickle_ms;
    free(c->out);
    c->out = NULL; c->out_len = c->out_off = 0;
    if (s.reset || s.no_answer) { c->end = s.reset ? 2 : 1; free(ref); return; }
    size_t alen = answer ? strlen(answer) : 0;
    size_t cap = alen + 1024;
    c->out = malloc(cap);
    if (!c->out) { c->end = 2; free(ref); return; }
    int hn;
    if (s.chunked_cut)
        hn = snprintf(c->out, cap, "HTTP/1.1 %d X\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\n%s\r\n%zx\r\n",
                      status, s.headers ? s.headers : "", alen);
    else if (s.no_length)
        hn = snprintf(c->out, cap, "HTTP/1.1 %d X\r\nContent-Type: application/json\r\nConnection: close\r\n%s\r\n",
                      status, s.headers ? s.headers : "");
    else
        hn = snprintf(c->out, cap, "HTTP/1.1 %d X\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n%s\r\n",
                      status, alen + (size_t)s.cl_more - (alen >= (size_t)s.cl_less ? (size_t)s.cl_less : alen),
                      s.headers ? s.headers : "");
    size_t take = s.reset_mid ? alen / 2 : alen;
    memcpy(c->out + hn, answer ? answer : "", take);
    c->out_len = (size_t)hn + take;
    c->end = s.reset_mid ? 2 : (s.chunked_cut || s.cl_more || s.no_length || s.close_after) ? 1 : 0;
    if (s.half_close) c->half_after = 1;
    free(ref);
}

static void *dlpe_dial(void *ctx, const char *host, const char *port, int tls, int *cause) {
    dlp_endpoint *e = ctx;
    (void)port; (void)tls;
    if (strcasecmp(host, DLPE_HOST)) { *cause = OCD_HTTPS_CONNECT; return NULL; }          /* not found */
    if (e->dials.slow_ms) { ocs_clock_advance((uint64_t)e->dials.slow_ms); *cause = OCD_HTTPS_TIMEOUT; return NULL; }
    if (e->dials.refuse > 0) { e->dials.refuse--; *cause = OCD_HTTPS_CONNECT; return NULL; }
    if (e->dials.tls_refused > 0) { e->dials.tls_refused--; *cause = OCD_HTTPS_TLS; return NULL; }
    dlpe_conn *c = calloc(1, sizeof *c);
    if (!c) { *cause = OCD_HTTPS_CONNECT; return NULL; }
    c->e = e;
    c->next = e->conns;
    e->conns = c;
    e->connections++;
    return c;
}

static long dlpe_send(void *conn, const void *buf, size_t len) {
    dlpe_conn *c = conn;
    if (c->closed || c->reset) return -1;
    if (c->in_len + len + 1 > c->in_cap) {
        size_t cap = c->in_cap ? c->in_cap : 4096;
        while (cap < c->in_len + len + 1) cap *= 2;
        char *g = realloc(c->in, cap);
        if (!g) return -1;
        c->in = g; c->in_cap = cap;
    }
    memcpy(c->in + c->in_len, buf, len);
    c->in_len += len;
    c->in[c->in_len] = '\0';
    if (c->half || (c->half_after && c->out_off >= c->out_len)) { c->half = 1; return (long)len; }   /* taken, never answered */
    /* A whole request: its head, and as much body as it says. */
    char *end = strstr(c->in, "\r\n\r\n");
    if (end) {
        size_t hl = (size_t)(end - c->in) + 4;
        char cl[32];
        char save = c->in[hl - 2];
        c->in[hl - 2] = '\0';
        size_t want = dlpe_header(c->in, "Content-Length", cl, sizeof cl) ? (size_t)strtoull(cl, NULL, 10) : 0;
        c->in[hl - 2] = save;
        if (c->in_len - hl >= want) {
            char *head = strndup(c->in, hl), *body = strndup(c->in + hl, want);
            if (head && body) dlpe_answer(c, head, body, want);
            free(head); free(body);
            size_t rest = c->in_len - hl - want;
            memmove(c->in, c->in + hl + want, rest);
            c->in_len = rest;
        }
    }
    return (long)len;
}

static long dlpe_recv(void *conn, void *buf, size_t cap) {
    dlpe_conn *c = conn;
    if (c->reset) return -1;
    if (c->closed || c->half) return 0;
    if (c->delay_ms) { ocs_clock_advance((uint64_t)c->delay_ms); c->delay_ms = 0; }
    if (c->out_off < c->out_len) {
        size_t n = c->out_len - c->out_off;
        if (c->trickle_ms) { ocs_clock_advance((uint64_t)c->trickle_ms); n = 1; }
        if (n > cap) n = cap;
        memcpy(buf, c->out + c->out_off, n);
        c->out_off += n;
        return (long)n;
    }
    if (c->out) {                                     /* answered whole: then as the script ends it */
        free(c->out); c->out = NULL; c->out_len = c->out_off = 0;
        if (c->half_after) { c->half = 1; return 0; }
        if (c->end == 1) { c->closed = 1; return 0; }
        if (c->end == 2) { c->reset = 1; return -1; }
        return -2;
    }
    if (c->end == 1) { c->closed = 1; return 0; }
    if (c->end == 2) { c->reset = 1; return -1; }
    return -2;                                        /* nothing asked yet */
}

static int dlpe_idle_closed(void *conn) {
    dlpe_conn *c = conn;
    return c->closed || c->reset || c->half || ((c->end || c->half_after) && c->out_off >= c->out_len);
}

static void dlpe_close(void *conn) {
    dlpe_conn *c = conn;
    if (!c) return;
    for (dlpe_conn **pp = &c->e->conns; *pp; pp = &(*pp)->next) if (*pp == c) { *pp = c->next; break; }
    free(c->in);
    free(c->out);
    free(c);
}

/* The stand-in in place of every kept connection the daemon opens from now:
 * requests must ask for `path` and carry the HMAC of `secret`, or (secret
 * NULL) central's signature by `privkey_pem` for `audience`. 0, or -1. */
static int dlpe_start(dlp_endpoint *e, const char *path, const char *secret, const char *privkey_pem, const char *audience) {
    memset(e, 0, sizeof *e);
    snprintf(e->path, sizeof e->path, "%s", path);
    if (secret) snprintf(e->secret, sizeof e->secret, "%s", secret);
    if (privkey_pem) {
        mbedtls_pk_init(&e->pub);
        if (mbedtls_pk_parse_key(&e->pub, (const unsigned char *)privkey_pem, strlen(privkey_pem) + 1, NULL, 0, NULL, NULL) != 0)
            return -1;
        e->have_pub = 1;
        snprintf(e->audience, sizeof e->audience, "%s", audience ? audience : "");
    }
    ocd_https_dialer d = { dlpe_dial, dlpe_send, dlpe_recv, dlpe_idle_closed, dlpe_close, e };
    ocd_https_seam_set_dialer(&d);
    return 0;
}

/* Answer the next requests so, in order; past them, as the reference does. */
static void dlpe_script_add(dlp_endpoint *e, dlpe_script s) {
    if (e->n_scripts < DLPE_SCRIPTS) e->scripts[e->n_scripts++] = s;
}

/* Forget the scripts and what was seen; the connections stay. */
static void dlpe_reset_seen(dlp_endpoint *e) {
    e->n_scripts = e->next_script = 0;
    e->requests = e->connections = e->violations = 0;
    e->violation[0] = '\0';
    memset(&e->dials, 0, sizeof e->dials);
    for (int i = 0; i < e->n_bodies; i++) free(e->bodies[i]);
    e->n_bodies = 0;
}

static int dlpe_requests(dlp_endpoint *e) { return e->requests; }
OC_UNUSED static int dlpe_connections(dlp_endpoint *e) { return e->connections; }

static int dlpe_violations(dlp_endpoint *e) {
    if (e->violations) printf("  dlp endpoint: %d request(s) broke the contract; the first: %s\n", e->violations, e->violation);
    return e->violations;
}

/* The latest request's body (a copy, heap), or NULL. */
static char *dlpe_last_body(dlp_endpoint *e) {
    return e->n_bodies ? strdup(e->bodies[e->n_bodies - 1]) : NULL;
}

/* The network back; what it holds freed. A connection still open in a client
 * is its client's to close, which it does through the dialer it was made by:
 * stop the clients first. */
static void dlpe_stop(dlp_endpoint *e) {
    ocd_https_seam_set_dialer(NULL);
    for (int i = 0; i < e->n_bodies; i++) free(e->bodies[i]);
    e->n_bodies = 0;
    if (e->have_pub) mbedtls_pk_free(&e->pub);
}

#endif /* OC_TEST_DLP_ENDPOINT_H */
