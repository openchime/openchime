/* Webhook forwarding (hookfwd.h): the contract's codec, a WebSocket client,
 * and the worker that holds the connection. */

#include "ocd/hookfwd.h"
#include "ocd/auth.h"      /* ocd_rand_bytes */
#include "ocd/enroll.h"    /* ocd_enroll_sign_hooks */
#include "ocd/harness.h"
#include "ocn/sock.h"
#include "ocn/tls.h"
#include "oct/json.h"
#include "oct/url.h"
#include "ocs/clock.h"
#include "ocw/central.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <mbedtls/base64.h>
#include <mbedtls/sha1.h>

/* ---- the codec ---------------------------------------------------------------- */

static const char *const HOP[] = { "connection", "keep-alive", "proxy-authenticate", "proxy-authorization",
                                   "te", "trailer", "transfer-encoding", "upgrade", "content-length" };

int ocd_hookfwd_hop_header(const char *name) {
    for (size_t i = 0; i < sizeof HOP / sizeof HOP[0]; i++) if (name && !strcasecmp(name, HOP[i])) return 1;
    return 0;
}

/* A JSON string of `s`, escaped, into b at *o (cap). -1 when it does not fit. */
static int put_json_str(char *b, size_t cap, size_t *o, const char *s) {
    if (*o + 1 >= cap) return -1;
    b[(*o)++] = '"';
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*o + 7 >= cap) return -1;
        if (*p == '"' || *p == '\\') { b[(*o)++] = '\\'; b[(*o)++] = (char)*p; }
        else if (*p < 0x20) *o += (size_t)snprintf(b + *o, cap - *o, "\\u%04x", *p);
        else b[(*o)++] = (char)*p;
    }
    if (*o + 1 >= cap) return -1;
    b[(*o)++] = '"';
    b[*o] = 0;
    return 0;
}

size_t ocd_hookfwd_hello(char *out, size_t cap, const char *audience, const char *privkey_pem, const char *nonce) {
    char sig[256];
    if (!out || !audience || !privkey_pem || !nonce || ocd_enroll_sign_hooks(privkey_pem, audience, nonce, sig, sizeof sig) != 0)
        return 0;
    size_t o = 0;
    o = (size_t)snprintf(out, cap, "{\"type\":\"hello\",\"audienceId\":");
    if (o >= cap || put_json_str(out, cap, &o, audience) != 0) return 0;
    int n = snprintf(out + o, cap - o, ",\"signature\":");
    if (n < 0 || (size_t)n >= cap - o) return 0;
    o += (size_t)n;
    if (put_json_str(out, cap, &o, sig) != 0 || o + 2 > cap) return 0;
    out[o++] = '}';
    out[o] = 0;
    return o;
}

void ocd_hookfwd_msg_free(ocd_hookfwd_msg *m) {
    if (!m) return;
    free(m->path);
    free(m->body);
    memset(m, 0, sizeof *m);
}

/* The string at token i, unescaped, on the heap: NULL when it is not one. */
static char *json_dup(const oct_json *d, int i, size_t max) {
    if (i < 0 || d->t[i].type != JSMN_STRING) return NULL;
    size_t n = (size_t)(d->t[i].end - d->t[i].start);
    if (n > max) return NULL;
    char *s = malloc(n + 1);
    if (!s) return NULL;
    long got = oct_json_unescape(d->js + d->t[i].start, n, s, n + 1);
    if (got < 0) { free(s); return NULL; }
    s[got] = 0;
    return s;
}

int ocd_hookfwd_parse(const char *json, size_t len, ocd_hookfwd_msg *m) {
    oct_json d;
    memset(m, 0, sizeof *m);
    if (!json || !len || oct_json_parse(&d, json, len) != 0) return OCD_HOOKFWD_MSG_BAD;
    int kind = OCD_HOOKFWD_MSG_BAD;
    if (d.n < 1 || d.t[0].type != JSMN_OBJECT || oct_json_get_str(&d, 0, "type", m->type, sizeof m->type) != 0) goto done;
    if (!strcmp(m->type, "challenge")) {
        if (oct_json_get_str(&d, 0, "nonce", m->nonce, sizeof m->nonce) == 0 && m->nonce[0]) kind = OCD_HOOKFWD_MSG_CHALLENGE;
    } else if (!strcmp(m->type, "ready")) {
        kind = OCD_HOOKFWD_MSG_READY;
    } else if (!strcmp(m->type, "request")) {
        if (oct_json_get_str(&d, 0, "id", m->id, sizeof m->id) != 0 || !m->id[0]) goto done;
        oct_json_get_str(&d, 0, "method", m->method, sizeof m->method);
        m->path = json_dup(&d, oct_json_get(&d, 0, "path"), 8192);
        if (!m->path || m->path[0] != '/') goto done;
        int hs = oct_json_get(&d, 0, "headers");
        if (hs >= 0) {
            if (d.t[hs].type != JSMN_ARRAY) goto done;
            int e = hs + 1;
            for (int i = 0; i < d.t[hs].size; i++, e = oct_json_skip(&d, e)) {
                char name[128], value[128];
                if (d.t[e].type != JSMN_ARRAY || d.t[e].size != 2 ||
                    oct_json_str(&d, e + 1, name, sizeof name) != 0) goto done;
                if (!strcasecmp(name, "content-type") && oct_json_str(&d, e + 2, value, sizeof value) == 0)
                    snprintf(m->ctype, sizeof m->ctype, "%s", value);
            }
        }
        int b = oct_json_get(&d, 0, "body");
        if (b >= 0) {
            if (d.t[b].type != JSMN_STRING) goto done;
            size_t bn = (size_t)(d.t[b].end - d.t[b].start), out = 0;
            m->body = malloc(bn / 4 * 3 + 4);
            if (!m->body) goto done;
            if (bn && mbedtls_base64_decode((unsigned char *)m->body, bn / 4 * 3 + 4, &out,
                                            (const unsigned char *)d.js + d.t[b].start, bn) != 0) goto done;
            if (out > OCD_HOOKFWD_BODY_MAX) goto done;
            m->body_len = out;
            m->body[out] = 0;
        }
        kind = OCD_HOOKFWD_MSG_REQUEST;
    } else {
        kind = OCD_HOOKFWD_MSG_OTHER;
    }
done:
    oct_json_free(&d);
    if (kind == OCD_HOOKFWD_MSG_BAD) ocd_hookfwd_msg_free(m);
    m->kind = kind;
    return kind;
}

char *ocd_hookfwd_response(const char *id, int status, const char *ctype, const char *body, size_t blen, size_t *len) {
    if (blen > OCD_HOOKFWD_BODY_MAX) { status = 502; blen = 0; ctype = NULL; }
    if (status < 100 || status > 599) status = 502;
    size_t b64 = 4 * ((blen + 2) / 3) + 1, cap = b64 + strlen(id) * 6 + 512 + (ctype ? strlen(ctype) * 6 : 0);
    if (cap > OCD_HOOKFWD_MSG_MAX) return NULL;
    char *out = malloc(cap);
    if (!out) return NULL;
    size_t o = (size_t)snprintf(out, cap, "{\"type\":\"response\",\"id\":");
    if (put_json_str(out, cap, &o, id) != 0) { free(out); return NULL; }
    o += (size_t)snprintf(out + o, cap - o, ",\"status\":%d,\"headers\":[", status);
    if (ctype && ctype[0]) {
        o += (size_t)snprintf(out + o, cap - o, "[\"Content-Type\",");
        if (put_json_str(out, cap, &o, ctype) != 0) { free(out); return NULL; }
        out[o++] = ']';
    }
    o += (size_t)snprintf(out + o, cap - o, "],\"body\":\"");
    size_t w = 0;
    if (blen && mbedtls_base64_encode((unsigned char *)out + o, cap - o, &w, (const unsigned char *)body, blen) != 0) {
        free(out); return NULL;
    }
    o += w;
    if (o + 3 > cap) { free(out); return NULL; }
    out[o++] = '"'; out[o++] = '}'; out[o] = 0;
    *len = o;
    return out;
}

/* ---- handlers for other types --------------------------------------------------- */

enum { HANDLERS_MAX = 8 };
static struct { char type[32]; ocd_hookfwd_handler fn; void *ctx; } g_handlers[HANDLERS_MAX];
static int g_n_handlers;
static pthread_mutex_t g_handlers_mu = PTHREAD_MUTEX_INITIALIZER;

int ocd_hookfwd_on(const char *type, ocd_hookfwd_handler fn, void *ctx) {
    int rc = -1;
    pthread_mutex_lock(&g_handlers_mu);
    for (int i = 0; i < g_n_handlers; i++)
        if (!strcmp(g_handlers[i].type, type)) { g_handlers[i].fn = fn; g_handlers[i].ctx = ctx; rc = 0; }
    if (rc && g_n_handlers < HANDLERS_MAX && strlen(type) < sizeof g_handlers[0].type) {
        snprintf(g_handlers[g_n_handlers].type, sizeof g_handlers[0].type, "%s", type);
        g_handlers[g_n_handlers].fn = fn; g_handlers[g_n_handlers].ctx = ctx;
        g_n_handlers++;
        rc = 0;
    }
    pthread_mutex_unlock(&g_handlers_mu);
    return rc;
}

static void dispatch_other(const char *type, const char *json, size_t len) {
    ocd_hookfwd_handler fn = NULL;
    void *ctx = NULL;
    pthread_mutex_lock(&g_handlers_mu);
    for (int i = 0; i < g_n_handlers; i++) if (!strcmp(g_handlers[i].type, type)) { fn = g_handlers[i].fn; ctx = g_handlers[i].ctx; }
    pthread_mutex_unlock(&g_handlers_mu);
    if (fn) fn(ctx, json, len);
}

/* ---- the WebSocket client ---------------------------------------------------------- */

typedef struct {
    int            fd, tls, have_cli;
    ocn_tls_client cli;
    ocn_tls_conn   conn;
    uint8_t       *in;             /* bytes read, not yet a whole frame */
    size_t         in_len, in_cap;
    uint8_t       *msg;            /* a fragmented message so far */
    size_t         msg_len;
    int            msg_op;
} wsconn;

static void ws_close(wsconn *c) {
    if (c->tls) ocn_tls_conn_free(&c->conn);
    if (c->have_cli) ocn_tls_client_free(&c->cli);
    if (c->fd >= 0) close(c->fd);
    free(c->in); free(c->msg);
    memset(c, 0, sizeof *c);
    c->fd = -1;
}

/* Bytes read into buf: >0, 0 for none now, -1 closed or failed. */
static long ws_read_some(wsconn *c, void *buf, size_t cap) {
    if (c->tls) {
        size_t n = 0;
        ocn_tls_status st = ocn_tls_read(&c->conn, buf, cap, &n);
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) return 0;
        if (st != OCN_TLS_OK || n == 0) return -1;
        return (long)n;
    }
    ssize_t n = recv(c->fd, buf, cap, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    return n <= 0 ? -1 : (long)n;
}

static int ws_write_all(wsconn *c, const void *buf, size_t len) {
    const uint8_t *p = buf;
    size_t sent = 0;
    uint64_t until = ocs_clock_mono_ms() + 10000;
    while (sent < len) {
        long n;
        if (c->tls) {
            size_t w = 0;
            ocn_tls_status st = ocn_tls_write(&c->conn, p + sent, len - sent, &w);
            if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) n = 0;
            else if (st != OCN_TLS_OK) return -1;
            else n = (long)w;
        } else {
            ssize_t w = send(c->fd, p + sent, len - sent, MSG_NOSIGNAL);
            if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) n = 0;
            else if (w <= 0) return -1;
            else n = (long)w;
        }
        if (n == 0) {
            if (ocs_clock_mono_ms() > until) return -1;
            struct pollfd pf = { c->fd, POLLOUT | POLLIN, 0 };
            poll(&pf, 1, 100);
            continue;
        }
        sent += (size_t)n;
    }
    return 0;
}

/* One frame, masked as a client's must be. */
static int ws_send(wsconn *c, int op, const void *data, size_t len) {
    if (len > OCD_HOOKFWD_MSG_MAX) return -1;
    uint8_t hdr[14], mask[4];
    size_t h = 0;
    hdr[h++] = (uint8_t)(0x80 | op);
    if (len < 126) hdr[h++] = (uint8_t)(0x80 | len);
    else if (len < 65536) { hdr[h++] = 0x80 | 126; hdr[h++] = (uint8_t)(len >> 8); hdr[h++] = (uint8_t)len; }
    else { hdr[h++] = 0x80 | 127; for (int i = 7; i >= 0; i--) hdr[h++] = (uint8_t)((uint64_t)len >> (8 * i)); }
    if (ocd_rand_bytes(mask, 4) != 0) return -1;
    memcpy(hdr + h, mask, 4); h += 4;
    uint8_t *f = malloc(h + len);
    if (!f) return -1;
    memcpy(f, hdr, h);
    const uint8_t *d = data;
    for (size_t i = 0; i < len; i++) f[h + i] = d[i] ^ mask[i & 3];
    int rc = ws_write_all(c, f, h + len);
    free(f);
    return rc;
}

static int ws_send_close(wsconn *c, int code) {
    uint8_t b[2] = { (uint8_t)(code >> 8), (uint8_t)code };
    return ws_send(c, 0x8, b, 2);
}

/* Open `url`'s origin's `path` as a WebSocket. 0, or -1 with why in err. */
static int ws_open(wsconn *c, const char *url, const char *path, char *err, size_t errcap) {
    memset(c, 0, sizeof *c);
    c->fd = -1;
    int tls;
    char host[256], port[8], hosthdr[300];
    const char *p = url;
    if (!strncmp(p, "https://", 8)) { tls = 1; p += 8; snprintf(port, sizeof port, "443"); }
    else if (!strncmp(p, "http://", 7)) { tls = 0; p += 7; snprintf(port, sizeof port, "80"); }
    else { snprintf(err, errcap, "not an http(s) origin"); return -1; }
    size_t alen = strcspn(p, "/?#");
    if (oct_url_authority(p, alen, host, sizeof host, port, sizeof port) != 0) { snprintf(err, errcap, "bad address"); return -1; }
    if (!tls && strcmp(host, "127.0.0.1") && strcmp(host, "::1") && strcmp(host, "localhost")) {
        snprintf(err, errcap, "refusing ws:// to %.60s", host); return -1;
    }
    int def = (tls && !strcmp(port, "443")) || (!tls && !strcmp(port, "80"));
    if (oct_url_hostheader(host, def ? NULL : port, hosthdr, sizeof hosthdr) != 0) { snprintf(err, errcap, "bad host"); return -1; }
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    {
        char a[128], hp[16];
        int hr = ocd_harness_resolve(host, a, sizeof a, hp, sizeof hp);
        if (hr == 0) { snprintf(err, errcap, "could not connect"); return -1; }
        if (hr >= 1) c->fd = ocn_connect_any(a, atoi(hr == 2 ? hp : port), OCN_CONNECT_PER_ADDR_MS);
        else c->fd = ocn_connect_any(host, atoi(port), OCN_CONNECT_PER_ADDR_MS);
    }
#else
    c->fd = ocn_connect_any(host, atoi(port), OCN_CONNECT_PER_ADDR_MS);
#endif
    if (c->fd < 0) { snprintf(err, errcap, "could not connect to %.60s:%s", host, port); return -1; }
    struct timeval tv = { 10, 0 };
    setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (tls) {
        c->have_cli = ocn_tls_client_init_ca(&c->cli) == 0;
        if (!c->have_cli || ocn_tls_conn_init(&c->conn, &c->cli.conf, c->fd) != 0) { snprintf(err, errcap, "TLS setup failed"); return -1; }
        c->tls = 1;
        if (ocn_tls_conn_set_hostname(&c->conn, host) != 0) { snprintf(err, errcap, "TLS setup failed"); return -1; }
        for (;;) {
            ocn_tls_status st = ocn_tls_handshake(&c->conn);
            if (st == OCN_TLS_OK) break;
            if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
            snprintf(err, errcap, "TLS handshake with %.60s failed%s", host,
                     ocn_tls_conn_cert_rejected(&c->conn) ? " (certificate not trusted)" : "");
            return -1;
        }
    }
    uint8_t keyraw[16];
    char key[32], want[40], head[1024];
    size_t kl = 0, wl = 0;
    if (ocd_rand_bytes(keyraw, sizeof keyraw) != 0 ||
        mbedtls_base64_encode((unsigned char *)key, sizeof key, &kl, keyraw, sizeof keyraw) != 0) {
        snprintf(err, errcap, "no randomness"); return -1;
    }
    key[kl] = 0;
    {
        static const char GUID[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        char cat[80];
        unsigned char sha[20];
        int cn = snprintf(cat, sizeof cat, "%s%s", key, GUID);
        if (mbedtls_sha1((const unsigned char *)cat, (size_t)cn, sha) != 0 ||
            mbedtls_base64_encode((unsigned char *)want, sizeof want, &wl, sha, sizeof sha) != 0) {
            snprintf(err, errcap, "handshake key failed"); return -1;
        }
        want[wl] = 0;
    }
    int hn = snprintf(head, sizeof head, "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: openchimed\r\nUpgrade: websocket\r\n"
                      "Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n", path, hosthdr, key);
    if (hn < 0 || (size_t)hn >= sizeof head || ws_write_all(c, head, (size_t)hn) != 0) { snprintf(err, errcap, "could not send"); return -1; }
    /* The answer's head, a byte at a time so nothing after it is taken. */
    char resp[2048];
    size_t rl = 0;
    uint64_t until = ocs_clock_mono_ms() + 10000;
    while (rl + 1 < sizeof resp) {
        long n = ws_read_some(c, resp + rl, 1);
        if (n < 0 || (n == 0 && !c->tls) || ocs_clock_mono_ms() > until) {
            snprintf(err, errcap, "the connection closed during the handshake"); return -1;
        }
        if (n == 0) continue;
        rl++;
        if (rl >= 4 && !memcmp(resp + rl - 4, "\r\n\r\n", 4)) break;
    }
    resp[rl] = 0;
    if (strncmp(resp, "HTTP/1.1 101", 12)) {
        int st = !strncmp(resp, "HTTP/1.1 ", 9) ? atoi(resp + 9) : 0;
        snprintf(err, errcap, "central answered %d", st);
        return -1;
    }
    char *acc = strcasestr(resp, "\r\nSec-WebSocket-Accept:");
    if (!acc) { snprintf(err, errcap, "no Sec-WebSocket-Accept"); return -1; }
    acc += 23;
    while (*acc == ' ') acc++;
    if (strncmp(acc, want, wl) || (acc[wl] != '\r' && acc[wl] != ' ')) { snprintf(err, errcap, "a wrong Sec-WebSocket-Accept"); return -1; }
    int fl = fcntl(c->fd, F_GETFL, 0);
    fcntl(c->fd, F_SETFL, fl | O_NONBLOCK);
    return 0;
}

/* A whole message, or a control frame, from what has been read:
 *   1  a text message in *msg (heap), its length in *mlen;
 *   2  a close, its code in *code;
 *   0  nothing whole yet;
 *  -1  a broken frame, or a message over OCD_HOOKFWD_IN_MAX (*code 1002 or 1009).
 * A ping is answered with its pong here. */
static int ws_next(wsconn *c, char **msg, size_t *mlen, int *code) {
    for (;;) {
        if (c->in_len < 2) return 0;
        uint8_t b0 = c->in[0], b1 = c->in[1];
        int fin = b0 & 0x80, op = b0 & 0x0F, masked = b1 & 0x80;
        uint64_t len = b1 & 0x7F;
        size_t h = 2;
        if (len == 126) { if (c->in_len < 4) return 0; len = ((uint64_t)c->in[2] << 8) | c->in[3]; h = 4; }
        else if (len == 127) {
            if (c->in_len < 10) return 0;
            len = 0;
            for (int i = 0; i < 8; i++) len = (len << 8) | c->in[2 + i];
            h = 10;
        }
        if (masked) h += 4;                       /* a server's frames are not masked, but tolerate it */
        if (len > OCD_HOOKFWD_IN_MAX) { *code = 1009; return -1; }
        if (c->in_len < h + len) return 0;
        uint8_t *pl = c->in + h;
        if (masked) for (uint64_t i = 0; i < len; i++) pl[i] ^= c->in[h - 4 + (i & 3)];
        int ret = 0;
        if (op == 0x9) {                          /* ping: its pong */
            ws_send(c, 0xA, pl, (size_t)len);
        } else if (op == 0xA) {
            /* a pong to a ping of ours */
        } else if (op == 0x8) {
            *code = len >= 2 ? (pl[0] << 8) | pl[1] : 1005;
            ret = 2;
        } else if (op == 0x1 || op == 0x2 || op == 0x0) {
            if (op != 0x0) { free(c->msg); c->msg = NULL; c->msg_len = 0; c->msg_op = op; }
            if (c->msg_len + len > OCD_HOOKFWD_IN_MAX) { *code = 1009; return -1; }
            uint8_t *m = realloc(c->msg, c->msg_len + len + 1);
            if (!m) { *code = 1009; return -1; }
            c->msg = m;
            memcpy(c->msg + c->msg_len, pl, (size_t)len);
            c->msg_len += (size_t)len;
            c->msg[c->msg_len] = 0;
            if (fin) {
                ret = c->msg_op == 0x1 ? 1 : 0;   /* a binary message is not the contract's */
                if (ret) { *msg = (char *)c->msg; *mlen = c->msg_len; c->msg = NULL; }
                else { free(c->msg); c->msg = NULL; }
                c->msg_len = 0;
            }
        } else { *code = 1002; return -1; }
        memmove(c->in, c->in + h + len, c->in_len - h - (size_t)len);
        c->in_len -= h + (size_t)len;
        if (ret) return ret;
    }
}

/* Read what is there into c->in. 0, or -1 when the connection is gone. */
static int ws_fill(wsconn *c) {
    for (;;) {
        if (c->in_cap - c->in_len < 16384) {
            size_t cap = c->in_cap ? c->in_cap * 2 : 65536;
            if (cap > OCD_HOOKFWD_IN_MAX + 64) cap = OCD_HOOKFWD_IN_MAX + 64;
            if (cap <= c->in_len) return -1;
            uint8_t *n = realloc(c->in, cap);
            if (!n) return -1;
            c->in = n; c->in_cap = cap;
        }
        long n = ws_read_some(c, c->in + c->in_len, c->in_cap - c->in_len);
        if (n < 0) return -1;
        if (n == 0) return 0;
        c->in_len += (size_t)n;
        if (!c->tls || !ocn_tls_pending(&c->conn)) {
            if (n < 16384) return 0;
        }
    }
}

/* ---- the worker ----------------------------------------------------------------------- */

typedef struct qitem {
    struct qitem *next;
    uint64_t      seq;
    int           status;
    char          ctype[128];
    char         *path, *body;
    size_t        body_len;
} qitem;

typedef struct { uint64_t seq; char id[128]; } pending;

struct ocd_hookfwd {
    char            url[512], audience[128];
    char           *privkey;
    pthread_t       th;
    int             stop;
    int             in_fd;            /* net thread: requests wait */
    int             out_fd;           /* worker: answers wait */
    pthread_mutex_t mu;
    pthread_cond_t  cv;               /* the state changed */
    qitem          *in_head, *in_tail, *out_head, *out_tail;
    int             state, code;
    char            ready_json[1024];
    uint64_t        next_seq;
    pending        *pend;             /* the worker's: requests handed on, not yet answered */
    size_t          n_pend, cap_pend;
};

static void push(qitem **head, qitem **tail, qitem *it) {
    it->next = NULL;
    if (*tail) (*tail)->next = it; else *head = it;
    *tail = it;
}

static qitem *pop(qitem **head, qitem **tail) {
    qitem *it = *head;
    if (it) { *head = it->next; if (!*head) *tail = NULL; }
    return it;
}

static void bump(int fd) { uint64_t one = 1; ssize_t w = write(fd, &one, sizeof one); (void)w; }

static void qfree(qitem *it) { if (it) { free(it->path); free(it->body); free(it); } }

int ocd_hookfwd_eventfd(const ocd_hookfwd *h) { return h ? h->in_fd : -1; }

int ocd_hookfwd_take(ocd_hookfwd *h, ocd_hookfwd_req *out) {
    memset(out, 0, sizeof *out);
    if (!h) return 0;
    pthread_mutex_lock(&h->mu);
    qitem *it = pop(&h->in_head, &h->in_tail);
    pthread_mutex_unlock(&h->mu);
    if (!it) return 0;
    out->seq = it->seq;
    out->path = it->path; it->path = NULL;
    snprintf(out->ctype, sizeof out->ctype, "%s", it->ctype);
    out->body = it->body; it->body = NULL;
    out->body_len = it->body_len;
    qfree(it);
    return 1;
}

void ocd_hookfwd_req_free(ocd_hookfwd_req *r) {
    if (!r) return;
    free(r->path); free(r->body);
    memset(r, 0, sizeof *r);
}

void ocd_hookfwd_answer(ocd_hookfwd *h, uint64_t seq, int status, const char *ctype, const char *body, size_t len) {
    if (!h) return;
    qitem *it = calloc(1, sizeof *it);
    if (!it) return;
    it->seq = seq & ~OCD_HOOKFWD_CONN_BIT;
    it->status = status;
    snprintf(it->ctype, sizeof it->ctype, "%s", ctype ? ctype : "");
    if (len) { it->body = malloc(len); if (it->body) { memcpy(it->body, body, len); it->body_len = len; } }
    pthread_mutex_lock(&h->mu);
    push(&h->out_head, &h->out_tail, it);
    pthread_mutex_unlock(&h->mu);
    bump(h->out_fd);
}

int ocd_hookfwd_state(ocd_hookfwd *h, int *code) {
    if (!h) return OCD_HOOKFWD_STOPPED;
    pthread_mutex_lock(&h->mu);
    int s = h->state;
    if (code) *code = h->code;
    pthread_mutex_unlock(&h->mu);
    return s;
}

int ocd_hookfwd_ready_field(ocd_hookfwd *h, const char *name, char *out, size_t cap) {
    if (!h || !out || !cap) return -1;
    char js[sizeof h->ready_json];
    pthread_mutex_lock(&h->mu);
    memcpy(js, h->ready_json, sizeof js);
    pthread_mutex_unlock(&h->mu);
    oct_json d;
    if (!js[0] || oct_json_parse(&d, js, strlen(js)) != 0) return -1;
    int rc = d.n > 0 && d.t[0].type == JSMN_OBJECT ? oct_json_get_str(&d, 0, name, out, cap) : -1;
    oct_json_free(&d);
    return rc;
}

static void set_state(ocd_hookfwd *h, int s, int code) {
    pthread_mutex_lock(&h->mu);
    h->state = s; h->code = code;
    pthread_cond_broadcast(&h->cv);
    pthread_mutex_unlock(&h->mu);
}

int ocd_hookfwd_wait_state(ocd_hookfwd *h, int want) {
    if (!h) return -1;
    pthread_mutex_lock(&h->mu);
    while (h->state != want) pthread_cond_wait(&h->cv, &h->mu);
    int code = h->code;
    pthread_mutex_unlock(&h->mu);
    return code;
}

/* Answer `id` from the worker itself. */
static int answer_direct(wsconn *c, const char *id, int status, const char *text) {
    size_t n = 0;
    char *r = ocd_hookfwd_response(id, status, "text/plain", text, strlen(text), &n);
    int rc = r ? ws_send(c, 0x1, r, n) : -1;
    free(r);
    fprintf(stderr, "hooks: answered %d, %zu bytes\n", status, strlen(text));
    return rc;
}

/* A request from central: a webhook, handed to the net thread; anything else, 404. */
static int on_request(ocd_hookfwd *h, wsconn *c, ocd_hookfwd_msg *m) {
    static const char PFX[] = "/webhook/";
    if (strncmp(m->path, PFX, sizeof PFX - 1) || strcasecmp(m->method, "POST"))
        return answer_direct(c, m->id, 404, "not found\n");
    if (h->n_pend == h->cap_pend) {
        size_t cap = h->cap_pend ? h->cap_pend * 2 : 16;
        pending *p = realloc(h->pend, cap * sizeof *p);
        if (!p) return answer_direct(c, m->id, 503, "busy\n");
        h->pend = p; h->cap_pend = cap;
    }
    qitem *it = calloc(1, sizeof *it);
    if (!it) return answer_direct(c, m->id, 503, "busy\n");
    it->seq = ++h->next_seq & ~OCD_HOOKFWD_CONN_BIT;
    it->path = m->path; m->path = NULL;
    it->body = m->body; m->body = NULL;
    it->body_len = m->body_len;
    snprintf(it->ctype, sizeof it->ctype, "%s", m->ctype);
    h->pend[h->n_pend].seq = it->seq;
    snprintf(h->pend[h->n_pend].id, sizeof h->pend[0].id, "%s", m->id);
    h->n_pend++;
    pthread_mutex_lock(&h->mu);
    push(&h->in_head, &h->in_tail, it);
    pthread_mutex_unlock(&h->mu);
    bump(h->in_fd);
    return 0;
}

/* The net thread's answers, sent to central by their requests' ids. */
static int send_answers(ocd_hookfwd *h, wsconn *c) {
    uint64_t cnt;
    while (read(h->out_fd, &cnt, sizeof cnt) > 0) {}
    for (;;) {
        pthread_mutex_lock(&h->mu);
        qitem *it = pop(&h->out_head, &h->out_tail);
        pthread_mutex_unlock(&h->mu);
        if (!it) return 0;
        size_t k = 0;
        while (k < h->n_pend && h->pend[k].seq != it->seq) k++;
        if (k < h->n_pend) {          /* one from an earlier connection is dropped, as central would */
            size_t n = 0;
            char *r = ocd_hookfwd_response(h->pend[k].id, it->status, it->ctype, it->body, it->body_len, &n);
            h->pend[k] = h->pend[--h->n_pend];
            int rc = r ? ws_send(c, 0x1, r, n) : 0;
            free(r);
            fprintf(stderr, "hooks: answered %d, %zu bytes\n", it->status, it->body_len);
            if (rc != 0) { qfree(it); return -1; }
        }
        qfree(it);
    }
}

static int stopping(ocd_hookfwd *h) { return __atomic_load_n(&h->stop, __ATOMIC_ACQUIRE); }

/* Between connections: `ms`, or until told to stop. Shown as WAITING once the
 * time it ends at is settled. What was still to be answered on the last
 * connection is dropped by the next (send_answers). */
static void nap(ocd_hookfwd *h, unsigned ms) {
    pthread_mutex_lock(&h->mu);
    uint64_t until = ocs_clock_mono_ms() + ms;
    h->state = OCD_HOOKFWD_WAITING; h->code = 0;
    pthread_cond_broadcast(&h->cv);
    while (!stopping(h) && ocs_clock_wait_until(&h->cv, &h->mu, CLOCK_REALTIME, until) == 0) {}
    pthread_mutex_unlock(&h->mu);
}

/* One connection, from the handshake to its close. The close code, 0 when the
 * connection failed or broke without one. */
static int one_connection(ocd_hookfwd *h) {
    wsconn c;
    char err[160];
    if (ws_open(&c, h->url, OCW_CENTRAL_HOOKS_CONNECT, err, sizeof err) != 0) {
        fprintf(stderr, "hooks: %s\n", err);
        ws_close(&c);
        return 0;
    }
    int code = 0, said_hello = 0, ready = 0;
    uint64_t hello_by = ocs_clock_mono_ms() + 10000;
    h->n_pend = 0;
    while (!stopping(h)) {
        if (!ready && ocs_clock_mono_ms() > hello_by) { fprintf(stderr, "hooks: no challenge or ready in time\n"); break; }
        struct pollfd pf[2] = { { c.fd, POLLIN, 0 }, { h->out_fd, POLLIN, 0 } };
        int pending_tls = c.tls && ocn_tls_pending(&c.conn) > 0;
        if (!pending_tls) poll(pf, 2, 500);
        if (pf[1].revents && send_answers(h, &c) != 0) break;
        if (!pending_tls && !(pf[0].revents & (POLLIN | POLLHUP | POLLERR))) continue;
        if (ws_fill(&c) != 0 && c.in_len == 0) { fprintf(stderr, "hooks: the connection closed\n"); break; }
        char *msg = NULL;
        size_t mlen = 0;
        int r;
        int broken = 0;
        while ((r = ws_next(&c, &msg, &mlen, &code)) != 0) {
            if (r < 0) { ws_send_close(&c, code); broken = 1; break; }
            if (r == 2) { ws_send_close(&c, code == 1005 ? 1000 : code); broken = 1; break; }
            ocd_hookfwd_msg m;
            int kind = ocd_hookfwd_parse(msg, mlen, &m);
            if (kind == OCD_HOOKFWD_MSG_CHALLENGE && !said_hello) {
                char hello[512];
                size_t hn = ocd_hookfwd_hello(hello, sizeof hello, h->audience, h->privkey, m.nonce);
                if (!hn || ws_send(&c, 0x1, hello, hn) != 0) { free(msg); ocd_hookfwd_msg_free(&m); broken = 1; break; }
                said_hello = 1;
            } else if (kind == OCD_HOOKFWD_MSG_READY && said_hello) {
                ready = 1;
                pthread_mutex_lock(&h->mu);
                snprintf(h->ready_json, sizeof h->ready_json, "%.*s", (int)(mlen < sizeof h->ready_json ? mlen : sizeof h->ready_json - 1), msg);
                h->state = OCD_HOOKFWD_READY; h->code = 0;
                pthread_cond_broadcast(&h->cv);
                pthread_mutex_unlock(&h->mu);
                fprintf(stderr, "hooks: forwarding on\n");
                dispatch_other("ready", msg, mlen);        /* what it says of this box, to whoever wants it */
            } else if (kind == OCD_HOOKFWD_MSG_REQUEST && ready) {
                if (on_request(h, &c, &m) != 0) { free(msg); ocd_hookfwd_msg_free(&m); broken = 1; break; }
            } else if (kind == OCD_HOOKFWD_MSG_OTHER && ready) {
                dispatch_other(m.type, msg, mlen);
            }
            /* Anything else -- unreadable, or out of turn -- is dropped. */
            ocd_hookfwd_msg_free(&m);
            free(msg);
            msg = NULL;
        }
        if (broken) break;
        if (c.in_len == 0 && !(c.tls && ocn_tls_pending(&c.conn)) && (pf[0].revents & (POLLHUP | POLLERR))) break;
    }
    if (stopping(h)) ws_send_close(&c, 1001);
    ws_close(&c);
    if (code == 1008 || code == 1009) fprintf(stderr, "hooks: central closed the connection (%d)\n", code);
    return code;
}

static void *worker(void *arg) {
    ocd_hookfwd *h = arg;
    unsigned backoff = 1000;
    while (!stopping(h)) {
        set_state(h, OCD_HOOKFWD_CONNECTING, 0);
        uint64_t began = ocs_clock_mono_ms();
        int code = one_connection(h);
        if (stopping(h)) break;
        if (code == 4001 || code == 4002) {
            set_state(h, OCD_HOOKFWD_STOPPED, code);
            fprintf(stderr, "hooks: %s; not reconnecting\n", code == 4001 ? "replaced by a newer connection" : "the enrollment was revoked");
            pthread_mutex_lock(&h->mu);
            while (!stopping(h)) pthread_cond_wait(&h->cv, &h->mu);
            pthread_mutex_unlock(&h->mu);
            break;
        }
        if (ocs_clock_mono_ms() - began > 60000) backoff = 1000;     /* it held: start over */
        nap(h, backoff);
        backoff = backoff >= 60000 ? 60000 : backoff * 2;
    }
    return NULL;
}

ocd_hookfwd *ocd_hookfwd_start(const char *central_url, const char *audience, const char *privkey_pem) {
    if (!central_url || !audience || !privkey_pem || strlen(central_url) >= 512 || strlen(audience) >= 128) return NULL;
    ocd_hookfwd *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    snprintf(h->url, sizeof h->url, "%s", central_url);
    snprintf(h->audience, sizeof h->audience, "%s", audience);
    h->privkey = strdup(privkey_pem);
    h->in_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    h->out_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    pthread_mutex_init(&h->mu, NULL);
    pthread_cond_init(&h->cv, NULL);
    if (!h->privkey || h->in_fd < 0 || h->out_fd < 0 || pthread_create(&h->th, NULL, worker, h) != 0) {
        if (h->in_fd >= 0) close(h->in_fd);
        if (h->out_fd >= 0) close(h->out_fd);
        free(h->privkey);
        pthread_mutex_destroy(&h->mu);
        pthread_cond_destroy(&h->cv);
        free(h);
        return NULL;
    }
    return h;
}

void ocd_hookfwd_stop(ocd_hookfwd *h) {
    if (!h) return;
    pthread_mutex_lock(&h->mu);
    __atomic_store_n(&h->stop, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&h->cv);
    pthread_mutex_unlock(&h->mu);
    bump(h->out_fd);
    pthread_join(h->th, NULL);
    for (qitem *it; (it = pop(&h->in_head, &h->in_tail)) != NULL;) qfree(it);
    for (qitem *it; (it = pop(&h->out_head, &h->out_tail)) != NULL;) qfree(it);
    close(h->in_fd); close(h->out_fd);
    free(h->pend);
    if (h->privkey) { memset(h->privkey, 0, strlen(h->privkey)); free(h->privkey); }
    pthread_mutex_destroy(&h->mu);
    pthread_cond_destroy(&h->cv);
    free(h);
}
