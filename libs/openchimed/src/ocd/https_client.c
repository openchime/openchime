#include "ocd/https_client.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "ocd/harness.h"
#include "ocs/clock.h"  /* ocs_clock_real_ns: a network wait is on the real clock */
#include "ocn/sock.h"   /* ocn_connect_any */
#include "ocn/tls.h"
#include "oct/url.h"    /* oct_url_authority, oct_url_hostheader */

#include <fcntl.h>
#include <mbedtls/sha256.h>

/* A response larger than this is not an ACME object or a certificate chain. */
#define RESP_MAX (1024 * 1024)

static void fail(char *err, size_t cap, const char *fmt, ...) {
    if (!err || !cap) return;
    va_list ap; va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

typedef struct {
    int           fd, tls;
    ocn_tls_client cli;
    ocn_tls_conn   conn;
    char          *mem;          /* a hooked answer, read instead of the connection */
    size_t         mem_len, mem_off;
    /* With `stop`, every wait is made in slices, `stop` asked between them,
     * until `deadline_ns` (real time); `stopped` once it answered non-zero. */
    int          (*stop)(void *ctx);
    void          *stop_ctx;
    uint64_t       deadline_ns;
    int            stopped;
} hconn;

/* The longest one slice of a stoppable wait: how long a stop can wait. */
#define STOP_SLICE_MS 250

/* Until the connection is ready for `events` (POLLIN, POLLOUT): 0; -1 when the
 * time ran out, it failed, or `stop` said to stop (`stopped` set). Without
 * `stop` it returns at once, and the socket's own timeout bounds the wait. A
 * read needs no wait while TLS already holds bytes. */
static int hwait(hconn *c, short events) {
    if (!c->stop || c->mem) return 0;
    for (;;) {
        if ((events & POLLIN) && c->tls && ocn_tls_pending(&c->conn)) return 0;
        if (c->stop(c->stop_ctx)) { c->stopped = 1; return -1; }
        uint64_t now = ocs_clock_real_ns();
        if (now >= c->deadline_ns) return -1;
        uint64_t left_ms = (c->deadline_ns - now) / 1000000u;
        int slice = left_ms < STOP_SLICE_MS ? (int)left_ms + 1 : STOP_SLICE_MS;
        struct pollfd pf = { c->fd, events, 0 };
        int r = poll(&pf, 1, slice);
        if (r > 0) return 0;
        if (r < 0 && errno != EINTR) return -1;
    }
}

static int hwrite(hconn *c, const void *buf, size_t len) {
    const char *p = buf; size_t sent = 0;
    while (sent < len) {
        if (hwait(c, POLLOUT) != 0) return -1;
        if (c->tls) {
            size_t n = 0;
            ocn_tls_status st = ocn_tls_write(&c->conn, p + sent, len - sent, &n);
            if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
            if (st != OCN_TLS_OK || n == 0) return -1;
            sent += n;
        } else {
            ssize_t n = send(c->fd, p + sent, len - sent, MSG_NOSIGNAL);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;   /* a kept, non-blocking one */
            if (n <= 0) return -1;
            sent += (size_t)n;
        }
    }
    return 0;
}

static long hread(hconn *c, void *buf, size_t cap) {
    if (c->mem) {
        size_t n = c->mem_len - c->mem_off < cap ? c->mem_len - c->mem_off : cap;
        memcpy(buf, c->mem + c->mem_off, n);
        c->mem_off += n;
        return (long)n;
    }
    if (c->tls) {
        short want = POLLIN;
        for (;;) {
            if (hwait(c, want) != 0) return -1;
            size_t n = 0;
            ocn_tls_status st = ocn_tls_read(&c->conn, buf, cap, &n);
            if (st == OCN_TLS_WANT_READ) { want = POLLIN; continue; }
            if (st == OCN_TLS_WANT_WRITE) { want = POLLOUT; continue; }
            if (st == OCN_TLS_CLOSED) return 0;
            return st == OCN_TLS_OK ? (long)n : -1;
        }
    }
    for (;;) {
        if (hwait(c, POLLIN) != 0) return -1;
        ssize_t n = recv(c->fd, buf, cap, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;   /* a kept, non-blocking one */
        return n < 0 ? -1 : (long)n;
    }
}

/* See https_client.h. Content-Length or the last chunk ends a response rather
 * than the close: a server is asked to close after answering, but one
 * behind a proxy may keep the connection open, and waiting for the close
 * would then wait for the proxy's idle timeout. Without either, the close
 * ends it. */
int ocd_https_resp_complete(const char *buf, size_t len) {
    const char *end = strstr(buf, "\r\n\r\n");
    if (!end) return 0;
    size_t hlen = (size_t)(end - buf) + 4, body = len - hlen;
    for (const char *p = strstr(buf, "\r\n"); p && p < end; p = strstr(p + 2, "\r\n")) {
        const char *h = p + 2;
        if (!strncasecmp(h, "Content-Length:", 15)) return body >= strtoull(h + 15, NULL, 10);
        if (!strncasecmp(h, "Transfer-Encoding:", 18)) {
            const char *eol = strstr(h, "\r\n");
            char v[64];
            snprintf(v, sizeof v, "%.*s", (int)(eol - h - 18), h + 18);
            if (strcasestr(v, "chunked"))
                return body >= 5 && (!strncmp(buf + hlen, "0\r\n\r\n", 5) || strstr(buf + hlen, "\r\n0\r\n\r\n"));
        }
    }
    return 0;
}

/* Undo chunked transfer coding in place; the decoded length. */
static size_t dechunk(char *b, size_t len) {
    size_t in = 0, out = 0;
    while (in < len) {
        char *nl = memchr(b + in, '\n', len - in);
        if (!nl) break;
        long sz = strtol(b + in, NULL, 16);
        in = (size_t)(nl - b) + 1;
        if (sz <= 0) break;
        if ((size_t)sz > len - in) sz = (long)(len - in);
        memmove(b + out, b + in, (size_t)sz);
        out += (size_t)sz; in += (size_t)sz;
        if (in < len && b[in] == '\r') in++;
        if (in < len && b[in] == '\n') in++;
    }
    return out;
}

int ocd_https_resp_parse(const char *buf, size_t len, ocd_https_resp *r, char *err, size_t errcap) {
    memset(r, 0, sizeof *r);
    const char *end = strstr(buf, "\r\n\r\n");
    if (!end || strncmp(buf, "HTTP/1.", 7) != 0) { fail(err, errcap, "not an HTTP response"); return -1; }
    size_t hlen = (size_t)(end - buf) + 2;
    const char *b = end + 4;
    size_t blen = len - (size_t)(b - buf);
    r->head = malloc(hlen + 1);
    r->body = malloc(blen + 1);
    if (!r->head || !r->body) { fail(err, errcap, "out of memory"); ocd_https_resp_free(r); return -1; }
    memcpy(r->head, buf, hlen); r->head[hlen] = '\0';
    memcpy(r->body, b, blen);
    r->status = atoi(buf + 9);
    char te[64];
    if (ocd_https_header(r, "Transfer-Encoding", te, sizeof te) && strcasestr(te, "chunked"))
        blen = dechunk(r->body, blen);
    r->body[blen] = '\0';
    r->body_len = blen;
    return 0;
}



/* --- a kept connection ------------------------------------------------------ */

static int hc_connect_ms(const char *host, const char *port, int per_addr_ms);

#ifdef OC_TEST_SEAMS
static pthread_mutex_t       g_dialer_mu = PTHREAD_MUTEX_INITIALIZER;
static ocd_https_dialer      g_dialer;
static int                   g_have_dialer;

void ocd_https_seam_set_dialer(const ocd_https_dialer *d) {
    pthread_mutex_lock(&g_dialer_mu);
    g_have_dialer = d != NULL;
    if (d) g_dialer = *d;
    pthread_mutex_unlock(&g_dialer_mu);
}

static int dialer_get(ocd_https_dialer *out) {
    pthread_mutex_lock(&g_dialer_mu);
    int have = g_have_dialer;
    if (have) *out = g_dialer;
    pthread_mutex_unlock(&g_dialer_mu);
    return have;
}
#else
static int dialer_get(ocd_https_dialer *out) { (void)out; return 0; }
#endif

struct ocd_https_keep {
    char           *anchor;       /* the only roots trusted; NULL: the built-in ones */
    size_t          anchor_len;
    size_t          resp_max;
    /* The connection, while `open`: a socket and its TLS, or a test's peer. */
    int             fd, tls, have_cli, open;
    ocn_tls_client  cli;
    ocn_tls_conn    conn;
    ocd_https_dialer dialer;      /* the test's, while `fake` */
    void           *fake;
    char            origin[400];  /* scheme://host:port it is open to */
    uint32_t        connects;
    uint64_t        deadline_ms;  /* the request under way's, on the monotonic clock */
    int           (*stop)(void *ctx);   /* asked between waits; NULL: never */
    void           *stop_ctx;
};

/* A wait on the kept connection gives up when its deadline passes on the
 * monotonic clock (held in a test, which passes it by advancing the clock),
 * or when `stop` says so. */
#define KEEP_SLICE_MS 250

void ocd_https_keep_set_stop(ocd_https_keep *k, int (*stop)(void *ctx), void *ctx) {
    if (!k) return;
    k->stop = stop;
    k->stop_ctx = ctx;
}

ocd_https_keep *ocd_https_keep_new(const char *anchor_pem, size_t anchor_len, size_t resp_max) {
    ocd_https_keep *k = calloc(1, sizeof *k);
    if (!k) return NULL;
    if (anchor_pem && anchor_len) {
        if (!(k->anchor = malloc(anchor_len))) { free(k); return NULL; }
        memcpy(k->anchor, anchor_pem, anchor_len);
        k->anchor_len = anchor_len;
    }
    k->resp_max = resp_max ? resp_max : RESP_MAX;
    k->fd = -1;
    return k;
}

void ocd_https_keep_drop(ocd_https_keep *k) {
    if (!k || !k->open) return;
    if (k->fake) k->dialer.close(k->fake);
    if (k->tls) ocn_tls_conn_free(&k->conn);
    if (k->have_cli) ocn_tls_client_free(&k->cli);
    if (k->fd >= 0) close(k->fd);
    k->fake = NULL;
    k->fd = -1;
    k->open = k->tls = k->have_cli = 0;
    k->origin[0] = '\0';
}

void ocd_https_keep_free(ocd_https_keep *k) {
    if (!k) return;
    ocd_https_keep_drop(k);
    free(k->anchor);
    free(k);
}

uint32_t ocd_https_keep_connects(const ocd_https_keep *k) { return k ? k->connects : 0; }

static int keep_late(const ocd_https_keep *k) { return ocs_clock_mono_ms() >= k->deadline_ms; }
static int keep_stopped(const ocd_https_keep *k) { return k->stop && k->stop(k->stop_ctx); }

/* Until the socket is ready for `events`: 0; -1 past the deadline or stopped. */
static int kwait(ocd_https_keep *k, short events) {
    for (;;) {
        if ((events & POLLIN) && k->tls && ocn_tls_pending(&k->conn)) return 0;
        if (keep_stopped(k)) return -1;
        uint64_t now = ocs_clock_mono_ms();
        if (now >= k->deadline_ms) return -1;
        uint64_t left = k->deadline_ms - now;
        struct pollfd pf = { k->fd, events, 0 };
        int r = poll(&pf, 1, left < KEEP_SLICE_MS ? (int)left + 1 : KEEP_SLICE_MS);
        if (r > 0) return 0;
        if (r < 0 && errno != EINTR) return -1;
    }
}

/* Write all of `buf`: 0, or -1. */
static int kwrite(ocd_https_keep *k, const void *buf, size_t len) {
    const char *p = buf;
    size_t sent = 0;
    while (sent < len) {
        if (keep_late(k) || keep_stopped(k)) return -1;
        if (k->fake) {
            long n = k->dialer.send(k->fake, p + sent, len - sent);
            if (n <= 0) return -1;
            sent += (size_t)n;
            continue;
        }
        if (kwait(k, POLLOUT) != 0) return -1;
        if (k->tls) {
            size_t n = 0;
            ocn_tls_status st = ocn_tls_write(&k->conn, p + sent, len - sent, &n);
            if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
            if (st != OCN_TLS_OK || n == 0) return -1;
            sent += n;
        } else {
            ssize_t n = send(k->fd, p + sent, len - sent, MSG_NOSIGNAL);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
            if (n <= 0) return -1;
            sent += (size_t)n;
        }
    }
    return 0;
}

/* Bytes read (>0), 0 when the far end closed, -1 on an error, past the
 * deadline (`*late`) or stopped. */
static long kread(ocd_https_keep *k, void *buf, size_t cap, int *late) {
    *late = 0;
    if (k->fake) {
        for (unsigned spins = 0;; spins++) {
            long n = k->dialer.recv(k->fake, buf, cap);
            /* What came after the deadline was not in time, whatever it is. */
            if (keep_late(k)) { *late = 1; return -1; }
            if (n != -2) return n;
            if (keep_stopped(k) || spins > 100000) return -1;
        }
    }
    short want = POLLIN;
    for (;;) {
        if (kwait(k, want) != 0) { *late = keep_late(k); return -1; }
        if (k->tls) {
            size_t n = 0;
            ocn_tls_status st = ocn_tls_read(&k->conn, buf, cap, &n);
            if (st == OCN_TLS_WANT_READ) { want = POLLIN; continue; }
            if (st == OCN_TLS_WANT_WRITE) { want = POLLOUT; continue; }
            if (st == OCN_TLS_CLOSED) return 0;
            return st == OCN_TLS_OK ? (long)n : -1;
        }
        ssize_t n = recv(k->fd, buf, cap, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
        return n < 0 ? -1 : (long)n;
    }
}

/* Whether a kept connection was closed by the far end while it was idle: its
 * close (or TLS's close_notify) waiting to be read. */
static int keep_closed_idle(ocd_https_keep *k) {
    if (k->fake) return k->dialer.closed(k->fake);
    struct pollfd pf = { k->fd, POLLIN, 0 };
    return poll(&pf, 1, 0) != 0 || (k->tls && ocn_tls_pending(&k->conn));
}

/* Open `host`:`port` before the deadline: connect, then the handshake against
 * the anchor or the built-in roots, the host's name checked. 0, or -1 with
 * `*cause` and `err`. */
static int keep_open(ocd_https_keep *k, int tls, const char *host, const char *port, int *cause, char *err, size_t errcap) {
    if (keep_late(k)) { *cause = OCD_HTTPS_TIMEOUT; fail(err, errcap, "no time left to connect"); return -1; }
    if (dialer_get(&k->dialer)) {
        int c = OCD_HTTPS_CONNECT;
        k->fake = k->dialer.dial(k->dialer.ctx, host, port, tls, &c);
        if (!k->fake) {
            *cause = keep_late(k) ? OCD_HTTPS_TIMEOUT : c;
            fail(err, errcap, "could not connect to %s:%s", host, port);
            return -1;
        }
        k->connects++;
        k->open = 1;
        return 0;
    }
    uint64_t left = k->deadline_ms - ocs_clock_mono_ms();
    int per = left < OCN_CONNECT_PER_ADDR_MS ? (int)left + 1 : OCN_CONNECT_PER_ADDR_MS;
    k->fd = hc_connect_ms(host, port, per);
    if (k->fd < 0) {
        *cause = keep_late(k) ? OCD_HTTPS_TIMEOUT : OCD_HTTPS_CONNECT;
        fail(err, errcap, "could not connect to %s:%s", host, port);
        return -1;
    }
    k->connects++;
    k->open = 1;
    /* Non-blocking: every wait is kwait's, bounded by the deadline, never a
     * read or a handshake that sits in the kernel past it. */
    int fl = fcntl(k->fd, F_GETFL, 0);
    if (fl < 0 || fcntl(k->fd, F_SETFL, fl | O_NONBLOCK) != 0) {
        *cause = OCD_HTTPS_CONNECT; fail(err, errcap, "could not set up the connection");
        return -1;
    }
    if (!tls) return 0;
    k->have_cli = (k->anchor ? ocn_tls_client_init_anchor(&k->cli, k->anchor, k->anchor_len)
                             : ocn_tls_client_init_ca(&k->cli)) == 0;
    if (!k->have_cli || ocn_tls_conn_init(&k->conn, &k->cli.conf, k->fd) != 0 ||
        (k->tls = 1, ocn_tls_conn_set_hostname(&k->conn, host) != 0)) {
        *cause = OCD_HTTPS_TLS; fail(err, errcap, "TLS setup failed");
        return -1;
    }
    for (short want = 0;;) {
        if (want && kwait(k, want) != 0) {
            *cause = OCD_HTTPS_TIMEOUT; fail(err, errcap, "TLS handshake with %s timed out", host);
            return -1;
        }
        ocn_tls_status st = ocn_tls_handshake(&k->conn);
        if (st == OCN_TLS_OK) return 0;
        if (st == OCN_TLS_WANT_READ) { want = POLLIN; continue; }
        if (st == OCN_TLS_WANT_WRITE) { want = POLLOUT; continue; }
        *cause = OCD_HTTPS_TLS;
        fail(err, errcap, "TLS handshake with %s failed%s", host,
             ocn_tls_conn_cert_rejected(&k->conn) ? " (certificate not trusted)" : "");
        return -1;
    }
}

/* Where a whole response ends in `buf` (`len` bytes, NUL-terminated): its
 * length, 0 while it is not whole, (size_t)-1 when it can never be framed on a
 * kept connection (no Content-Length and not chunked: only a close ends it). */
static size_t keep_framed(const char *buf, size_t len) {
    const char *end = strstr(buf, "\r\n\r\n");
    if (!end) return 0;
    size_t hlen = (size_t)(end - buf) + 4;
    for (const char *p = strstr(buf, "\r\n"); p && p < end; p = strstr(p + 2, "\r\n")) {
        const char *h = p + 2;
        if (!strncasecmp(h, "Content-Length:", 15)) {
            unsigned long long cl = strtoull(h + 15, NULL, 10);
            return len - hlen >= cl ? hlen + (size_t)cl : 0;
        }
        if (!strncasecmp(h, "Transfer-Encoding:", 18)) {
            const char *eol = strstr(h, "\r\n");
            char v[64];
            snprintf(v, sizeof v, "%.*s", (int)(eol - h - 18), h + 18);
            if (!strcasestr(v, "chunked")) continue;
            /* Walk the chunks: each size line, its bytes and CRLF; the last is 0. */
            size_t at = hlen;
            for (;;) {
                const char *nl = memchr(buf + at, '\n', len - at);
                if (!nl) return 0;
                unsigned long sz = strtoul(buf + at, NULL, 16);
                at = (size_t)(nl - buf) + 1;
                if (sz == 0) {
                    /* Trailers, then the blank line. */
                    for (;;) {
                        const char *tl = memchr(buf + at, '\n', len - at);
                        if (!tl) return 0;
                        size_t line = (size_t)(tl - (buf + at));
                        at = (size_t)(tl - buf) + 1;
                        if (line == 0 || (line == 1 && buf[at - 2] == '\r')) return at;
                    }
                }
                if (len - at < sz + 2) return 0;
                at += sz + 2;
            }
        }
    }
    return (size_t)-1;
}

int ocd_https_keep_post(ocd_https_keep *k, const char *url, const char *ctype, const void *body, size_t body_len,
                       const char *extra, uint64_t deadline_ms, ocd_https_resp *r, int *cause, char *err, size_t errcap) {
    int dummy;
    if (!cause) cause = &dummy;
    *cause = 0;
    memset(r, 0, sizeof *r);
    if (!k || !url) { *cause = OCD_HTTPS_CONNECT; fail(err, errcap, "no address"); return -1; }
    int tls;
    char host[256], port[8], hosthdr[300];
    const char *p = url;
    if (!strncmp(p, "https://", 8)) { tls = 1; p += 8; snprintf(port, sizeof port, "443"); }
    else if (!strncmp(p, "http://", 7)) { tls = 0; p += 7; snprintf(port, sizeof port, "80"); }
    else { *cause = OCD_HTTPS_CONNECT; fail(err, errcap, "not an http(s) URL"); return -1; }
    size_t alen = strcspn(p, "/?#");
    if (oct_url_authority(p, alen, host, sizeof host, port, sizeof port) != 0) {
        *cause = OCD_HTTPS_CONNECT; fail(err, errcap, "bad address"); return -1;
    }
    const char *path = p[alen] ? p + alen : "/";
    if (!tls && strcmp(host, "127.0.0.1") && strcmp(host, "::1") && strcmp(host, "localhost")) {
        *cause = OCD_HTTPS_CONNECT; fail(err, errcap, "refusing plain http to %s", host); return -1;
    }
    int def = (tls && !strcmp(port, "443")) || (!tls && !strcmp(port, "80"));
    if (oct_url_hostheader(host, def ? NULL : port, hosthdr, sizeof hosthdr) != 0) {
        *cause = OCD_HTTPS_CONNECT; fail(err, errcap, "bad host"); return -1;
    }
    size_t hcap = 1024 + (extra ? strlen(extra) : 0);
    char *head = malloc(hcap);
    if (!head) { *cause = OCD_HTTPS_CONNECT; fail(err, errcap, "out of memory"); return -1; }
    int n = snprintf(head, hcap, "POST %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: openchimed\r\nAccept: */*\r\n"
                     "Connection: keep-alive\r\n%s%s%sContent-Length: %zu\r\n%s\r\n",
                     path, hosthdr, ctype ? "Content-Type: " : "", ctype ? ctype : "", ctype ? "\r\n" : "",
                     body ? body_len : 0, extra ? extra : "");
    if (n < 0 || (size_t)n >= hcap) { free(head); *cause = OCD_HTTPS_CONNECT; fail(err, errcap, "request too long"); return -1; }
    {
        ocd_https_req rq = { "POST", url, head, body, body ? body_len : 0 };
        int h = ocd_https_seam_ask(&rq, r, err, errcap);
        if (h != 1) {
            free(head);
            if (h != 0) *cause = OCD_HTTPS_CONNECT;
            return h;
        }
    }
    char origin[400];
    snprintf(origin, sizeof origin, "%s://%s:%s", tls ? "https" : "http", host, port);
    if (k->open && strcmp(origin, k->origin) != 0) ocd_https_keep_drop(k);
    int rc = -1;
    char *buf = NULL;
    /* A kept connection the far end closed while it was idle fails the first
     * write or the first read with nothing read: that is no failure of this
     * request, which goes again once on a new connection. */
    /* A kept connection the far end closed while it was idle shows as
     * readable (its close, or TLS's close_notify): opened again before the
     * request, which is no failure of it. One closed while the request is
     * under way is a failure. */
    k->deadline_ms = deadline_ms;
    if (k->open && keep_closed_idle(k)) ocd_https_keep_drop(k);
    for (int attempt = 0; attempt < 2; attempt++) {
        int reused = k->open;
        if (!k->open) {
            if (keep_open(k, tls, host, port, cause, err, errcap) != 0) { ocd_https_keep_drop(k); goto out; }
            snprintf(k->origin, sizeof k->origin, "%s", origin);
        }
        if (kwrite(k, head, (size_t)n) != 0 || (body && body_len && kwrite(k, body, body_len) != 0)) {
            int timed = keep_late(k);
            ocd_https_keep_drop(k);
            if (reused && !timed) continue;
            *cause = timed ? OCD_HTTPS_TIMEOUT : OCD_HTTPS_IO;
            fail(err, errcap, timed ? "sending timed out" : "could not send");
            goto out;
        }
        size_t cap = 16384, len = 0;
        free(buf);
        buf = malloc(cap + 1);
        if (!buf) { ocd_https_keep_drop(k); *cause = OCD_HTTPS_IO; fail(err, errcap, "out of memory"); goto out; }
        buf[0] = '\0';
        int closed = 0;
        size_t whole = 0;
        for (;;) {
            if (len == cap) {
                if (cap >= k->resp_max + 4096) { ocd_https_keep_drop(k); *cause = OCD_HTTPS_TOO_LARGE; fail(err, errcap, "response too large"); goto out; }
                char *nb = realloc(buf, cap * 2 + 1);
                if (!nb) { ocd_https_keep_drop(k); *cause = OCD_HTTPS_IO; fail(err, errcap, "out of memory"); goto out; }
                buf = nb; cap *= 2;
            }
            int timed = 0;
            long got = kread(k, buf + len, cap - len, &timed);
            if (got < 0) {
                ocd_https_keep_drop(k);
                (void)reused;
                *cause = timed ? OCD_HTTPS_TIMEOUT : OCD_HTTPS_IO;
                fail(err, errcap, timed ? "no answer in time" : "reading the answer failed");
                goto out;
            }
            if (got == 0) { closed = 1; break; }
            len += (size_t)got;
            buf[len] = '\0';
            whole = keep_framed(buf, len);
            if (whole && whole != (size_t)-1) break;
        }
        if (closed && len == 0) {
            ocd_https_keep_drop(k);
            *cause = OCD_HTTPS_IO; fail(err, errcap, "closed without an answer"); goto out;
        }
        if (closed) {
            ocd_https_keep_drop(k);
            whole = keep_framed(buf, len);
            if (whole == (size_t)-1) whole = len;                /* framed by the close */
            else if (whole == 0) { *cause = OCD_HTTPS_IO; fail(err, errcap, "answer cut short"); goto out; }
        }
        if (whole != len) {
            /* Bytes past the answer: nothing else was asked for. */
            ocd_https_keep_drop(k);
            *cause = OCD_HTTPS_IO; fail(err, errcap, "answer longer than it said"); goto out;
        }
        if (ocd_https_resp_parse(buf, len, r, err, errcap) != 0) { ocd_https_keep_drop(k); *cause = OCD_HTTPS_IO; goto out; }
        if (r->body_len > k->resp_max) {
            ocd_https_resp_free(r); memset(r, 0, sizeof *r);
            ocd_https_keep_drop(k); *cause = OCD_HTTPS_TOO_LARGE; fail(err, errcap, "response too large"); goto out;
        }
        char conn_h[32];
        if (ocd_https_header(r, "Connection", conn_h, sizeof conn_h) && !strcasecmp(conn_h, "close")) ocd_https_keep_drop(k);
        rc = 0;
        goto out;
    }
    *cause = OCD_HTTPS_IO;
    fail(err, errcap, "the connection was closed");
out:
    free(buf);
    free(head);
    return rc;
}

/* --- the hook --------------------------------------------------------------- */
#ifdef OC_TEST_SEAMS

static pthread_mutex_t   g_hook_mu = PTHREAD_MUTEX_INITIALIZER;
static ocd_https_hook_fn g_hook;
static void             *g_hook_ctx;

void ocd_https_seam_set_hook(ocd_https_hook_fn fn, void *ctx) {
    pthread_mutex_lock(&g_hook_mu);
    g_hook = fn;
    g_hook_ctx = ctx;
    pthread_mutex_unlock(&g_hook_mu);
}

int ocd_https_seam_ask(const ocd_https_req *rq, ocd_https_resp *r, char *err, size_t errcap) {
    pthread_mutex_lock(&g_hook_mu);
    ocd_https_hook_fn fn = g_hook;
    void *ctx = g_hook_ctx;
    pthread_mutex_unlock(&g_hook_mu);
    if (!fn) return 1;
    memset(r, 0, sizeof *r);
    char e[200] = "";
    if (fn(ctx, rq, r, e, sizeof e) != 0) {
        ocd_https_resp_free(r);
        fail(err, errcap, "%s", e[0] ? e : "no answer");
        return -1;
    }
    return 0;
}
#endif /* OC_TEST_SEAMS */

int ocd_https_resp_set(ocd_https_resp *r, int status, const char *headers,
                       const void *body, size_t body_len) {
    ocd_https_resp_free(r);
    const char *h = headers ? headers : "";
    size_t hl = strlen(h);
    r->head = malloc(hl + 32);
    r->body = malloc(body_len + 1);
    if (!r->head || !r->body) { ocd_https_resp_free(r); return -1; }
    snprintf(r->head, hl + 32, "HTTP/1.1 %d X\r\n%s", status, h);
    if (body_len) memcpy(r->body, body, body_len);
    r->body[body_len] = '\0';
    r->body_len = body_len;
    r->status = status;
    return 0;
}
/* Dial `host` on `port`: in the harness, a name its resolver maps is dialled
 * at the address it maps to (harness.h), the name still the one TLS checks. */
static int hc_connect_ms(const char *host, const char *port, int per_addr_ms) {
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    char a[128], p[16];
    int hr = ocd_harness_resolve(host, a, sizeof a, p, sizeof p);
    if (hr == 0) return -1;
    if (hr >= 1) return ocn_connect_any(a, atoi(hr == 2 ? p : port), per_addr_ms);
#endif
    return ocn_connect_any(host, atoi(port), per_addr_ms);
}

static int hc_connect(const char *host, const char *port) {
    return hc_connect_ms(host, port, OCN_CONNECT_PER_ADDR_MS);
}

int ocd_https_request(const char *method, const char *url, const char *ctype,
                     const void *body, size_t body_len, const char *extra,
                     int timeout_ms, ocd_https_resp *r, char *err, size_t errcap) {
    return ocd_https_request_stop(method, url, ctype, body, body_len, extra, timeout_ms, NULL, NULL, r, err, errcap);
}

int ocd_https_request_stop(const char *method, const char *url, const char *ctype,
                          const void *body, size_t body_len, const char *extra,
                          int timeout_ms, int (*stop)(void *ctx), void *stop_ctx,
                          ocd_https_resp *r, char *err, size_t errcap) {
    memset(r, 0, sizeof *r);
    int tls;
    char host[256], port[8], hosthdr[300];
    const char *p = url;
    if (!strncmp(p, "https://", 8)) { tls = 1; p += 8; snprintf(port, sizeof port, "443"); }
    else if (!strncmp(p, "http://", 7)) { tls = 0; p += 7; snprintf(port, sizeof port, "80"); }
    else { fail(err, errcap, "not an http(s) URL: %s", url); return -1; }
    size_t alen = strcspn(p, "/?#");
    if (oct_url_authority(p, alen, host, sizeof host, port, sizeof port) != 0) {
        fail(err, errcap, "bad address in %s", url); return -1;
    }
    const char *path = p[alen] ? p + alen : "/";
    if (!tls) {
        /* Plain HTTP only to loopback: a test's fake CA. */
        if (strcmp(host, "127.0.0.1") && strcmp(host, "::1") && strcmp(host, "localhost")) {
            fail(err, errcap, "refusing plain http to %s", host); return -1;
        }
    }
    int def = (tls && !strcmp(port, "443")) || (!tls && !strcmp(port, "80"));
    if (oct_url_hostheader(host, def ? NULL : port, hosthdr, sizeof hosthdr) != 0) {
        fail(err, errcap, "bad host %s", host); return -1;
    }

    /* The request's head, the extra lines and the blank line after them, as
     * one piece: what the hook is shown and what is sent. */
    size_t hcap = 2048 + (extra ? strlen(extra) : 0);
    char *head = malloc(hcap);
    if (!head) { fail(err, errcap, "out of memory"); return -1; }
    int n = snprintf(head, hcap, "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: openchimed\r\n"
                     "Accept: */*\r\nConnection: close\r\n%s%s%s",
                     method, path, hosthdr, ctype ? "Content-Type: " : "", ctype ? ctype : "",
                     ctype ? "\r\n" : "");
    if (n >= 0 && (size_t)n < hcap && (body || !strcmp(method, "POST")))
        n += snprintf(head + n, hcap - (size_t)n, "Content-Length: %zu\r\n", body ? body_len : 0);
    if (n >= 0 && (size_t)n < hcap)
        n += snprintf(head + n, hcap - (size_t)n, "%s\r\n", extra ? extra : "");
    if (n < 0 || (size_t)n >= hcap) { free(head); fail(err, errcap, "request too long"); return -1; }
    {
        ocd_https_req rq = { method, url, head, body, body ? body_len : 0 };
        int h = ocd_https_seam_ask(&rq, r, err, errcap);
        if (h != 1) { free(head); return h; }
    }

    hconn c; memset(&c, 0, sizeof c);
    c.stop = stop; c.stop_ctx = stop_ctx;
    c.deadline_ns = ocs_clock_real_ns() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * 1000000u;
    if (stop && stop(stop_ctx)) { free(head); fail(err, errcap, "stopped"); return -1; }
    c.fd = hc_connect(host, port);
    if (c.fd < 0) { free(head); fail(err, errcap, "could not connect to %s:%s", host, port); return -1; }
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    setsockopt(c.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(c.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int rc = -1, have_cli = 0;
    char *buf = NULL;
    if (tls) {
        have_cli = ocn_tls_client_init_ca(&c.cli) == 0;
        if (!have_cli || ocn_tls_conn_init(&c.conn, &c.cli.conf, c.fd) != 0) {
            fail(err, errcap, "TLS setup failed"); goto out;
        }
        c.tls = 1;
        if (ocn_tls_conn_set_hostname(&c.conn, host) != 0) { fail(err, errcap, "TLS setup failed"); goto out; }
        for (short want = 0;;) {
            if (want && hwait(&c, want) != 0) { fail(err, errcap, c.stopped ? "stopped" : "TLS handshake with %s timed out", host); goto out; }
            ocn_tls_status st = ocn_tls_handshake(&c.conn);
            if (st == OCN_TLS_OK) break;
            if (st == OCN_TLS_WANT_READ) { want = POLLIN; continue; }
            if (st == OCN_TLS_WANT_WRITE) { want = POLLOUT; continue; }
            fail(err, errcap, "TLS handshake with %s failed%s", host,
                 ocn_tls_conn_cert_rejected(&c.conn) ? " (certificate not trusted)" : "");
            goto out;
        }
    }

    if (hwrite(&c, head, (size_t)n) != 0 ||
        (body && body_len && hwrite(&c, body, body_len) != 0)) {
        if (c.stopped) fail(err, errcap, "stopped");
        else fail(err, errcap, "could not send to %s", host);
        goto out;
    }

    size_t cap = 16384, len = 0;
    buf = malloc(cap + 1);
    if (!buf) { fail(err, errcap, "out of memory"); goto out; }
    for (;;) {
        if (len == cap) {
            if (cap >= RESP_MAX) { fail(err, errcap, "response too large"); goto out; }
            char *nb = realloc(buf, cap * 2 + 1);
            if (!nb) { fail(err, errcap, "out of memory"); goto out; }
            buf = nb; cap *= 2;
        }
        long got = hread(&c, buf + len, cap - len);
        if (got < 0) {
            if (c.stopped) fail(err, errcap, "stopped");
            else fail(err, errcap, "read from %s failed", host);
            goto out;
        }
        if (got == 0) break;
        len += (size_t)got;
        buf[len] = '\0';
        if (ocd_https_resp_complete(buf, len)) break;
    }
    buf[len] = '\0';
    if (ocd_https_resp_parse(buf, len, r, err, errcap) != 0) goto out;
    rc = 0;
out:
    free(buf);
    free(head);
    if (c.tls) ocn_tls_conn_free(&c.conn);
    if (have_cli) ocn_tls_client_free(&c.cli);
    close(c.fd);
    return rc;
}

int ocd_https_header(const ocd_https_resp *r, const char *name, char *out, size_t cap) {
    if (!r || !r->head || !cap) return 0;
    size_t nl = strlen(name);
    const char *p = strstr(r->head, "\r\n");
    while (p && p[2]) {
        const char *line = p + 2;
        const char *eol = strstr(line, "\r\n");
        if (!eol) break;
        if ((size_t)(eol - line) > nl && !strncasecmp(line, name, nl) && line[nl] == ':') {
            const char *v = line + nl + 1;
            while (v < eol && (*v == ' ' || *v == '\t')) v++;
            const char *e = eol;
            while (e > v && (e[-1] == ' ' || e[-1] == '\t')) e--;
            size_t n = (size_t)(e - v);
            if (n >= cap) n = cap - 1;
            memcpy(out, v, n); out[n] = '\0';
            return 1;
        }
        p = eol;
    }
    return 0;
}

void ocd_https_resp_free(ocd_https_resp *r) {
    if (!r) return;
    free(r->head); free(r->body);
    r->head = r->body = NULL;
    r->body_len = 0;
}

/* --- a file, streamed to disk (the summary model's first-setup fetch) --------- */

/* Connect and send a GET for `url`; the connection is left open for reading. */
static int get_open(const char *url, int timeout_ms, hconn *c, int *have_cli, char *host, size_t hcap,
                    char *err, size_t errcap) {
    int tls;
    char port[8], hosthdr[300];
    const char *p = url;
    if (!strncmp(p, "https://", 8)) { tls = 1; p += 8; snprintf(port, sizeof port, "443"); }
    else if (!strncmp(p, "http://", 7)) { tls = 0; p += 7; snprintf(port, sizeof port, "80"); }
    else { fail(err, errcap, "not an http(s) URL: %s", url); return -1; }
    size_t alen = strcspn(p, "/?#");
    if (oct_url_authority(p, alen, host, hcap, port, sizeof port) != 0) { fail(err, errcap, "bad address in %s", url); return -1; }
    const char *path = p[alen] ? p + alen : "/";
    if (!tls && strcmp(host, "127.0.0.1") && strcmp(host, "::1") && strcmp(host, "localhost")) {
        fail(err, errcap, "refusing plain http to %s", host);
        return -1;
    }
    int def = (tls && !strcmp(port, "443")) || (!tls && !strcmp(port, "80"));
    if (oct_url_hostheader(host, def ? NULL : port, hosthdr, sizeof hosthdr) != 0) { fail(err, errcap, "bad host %s", host); return -1; }
    char head[4096];
    int n = snprintf(head, sizeof head, "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: openchimed\r\n"
                     "Accept: */*\r\nConnection: close\r\n\r\n", path, hosthdr);
    if (n < 0 || (size_t)n >= sizeof head) { fail(err, errcap, "request too long"); return -1; }
    memset(c, 0, sizeof *c);
    c->fd = -1;
    {
        /* A hooked answer is read back from memory as the network's would be. */
        ocd_https_req rq = { "GET", url, head, NULL, 0 };
        ocd_https_resp hr;
        int h = ocd_https_seam_ask(&rq, &hr, err, errcap);
        if (h == -1) return -1;
        if (h == 0) {
            size_t hl = strlen(hr.head);
            c->mem = malloc(hl + 2 + hr.body_len);
            if (!c->mem) { ocd_https_resp_free(&hr); fail(err, errcap, "out of memory"); return -1; }
            memcpy(c->mem, hr.head, hl);
            memcpy(c->mem + hl, "\r\n", 2);
            memcpy(c->mem + hl + 2, hr.body, hr.body_len);
            c->mem_len = hl + 2 + hr.body_len;
            ocd_https_resp_free(&hr);
            return 0;
        }
    }
    c->fd = hc_connect(host, port);
    if (c->fd < 0) { fail(err, errcap, "could not connect to %s:%s", host, port); return -1; }
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (tls) {
        *have_cli = ocn_tls_client_init_ca(&c->cli) == 0;
        if (!*have_cli || ocn_tls_conn_init(&c->conn, &c->cli.conf, c->fd) != 0) { fail(err, errcap, "TLS setup failed"); return -1; }
        c->tls = 1;
        if (ocn_tls_conn_set_hostname(&c->conn, host) != 0) { fail(err, errcap, "TLS setup failed"); return -1; }
        for (;;) {
            ocn_tls_status st = ocn_tls_handshake(&c->conn);
            if (st == OCN_TLS_OK) break;
            if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
            fail(err, errcap, "TLS handshake with %s failed%s", host,
                 ocn_tls_conn_cert_rejected(&c->conn) ? " (certificate not trusted)" : "");
            return -1;
        }
    }
    if (hwrite(c, head, (size_t)n) != 0) { fail(err, errcap, "could not send to %s", host); return -1; }
    return 0;
}

static void get_close(hconn *c, int have_cli) {
    free(c->mem);
    c->mem = NULL;
    if (c->tls) ocn_tls_conn_free(&c->conn);
    if (have_cli) ocn_tls_client_free(&c->cli);
    if (c->fd > 0) close(c->fd);
}

int ocd_https_download(const char *url, const char *path, uint64_t max_bytes, int timeout_ms,
                      const volatile int *stop, unsigned char sha256[32], char *err, size_t errcap) {
    char cur[2048];
    snprintf(cur, sizeof cur, "%s", url);
    for (int hop = 0; hop < 6; hop++) {
        hconn c;
        int have_cli = 0, rc = -1, fd = -1;
        char host[256];
        memset(&c, 0, sizeof c);
        c.fd = -1;
        if (get_open(cur, timeout_ms, &c, &have_cli, host, sizeof host, err, errcap) != 0) { get_close(&c, have_cli); return -1; }
        /* The head, then the body straight to the file. */
        char buf[65536];
        size_t len = 0;
        char *end = NULL;
        while (!end) {
            if (len == sizeof buf - 1) { fail(err, errcap, "headers too long from %s", host); goto done; }
            long got = hread(&c, buf + len, sizeof buf - 1 - len);
            if (got <= 0) { fail(err, errcap, "read from %s failed", host); goto done; }
            len += (size_t)got;
            buf[len] = '\0';
            end = strstr(buf, "\r\n\r\n");
        }
        if (strncmp(buf, "HTTP/1.", 7) != 0) { fail(err, errcap, "not an HTTP response"); goto done; }
        int status = atoi(buf + 9);
        ocd_https_resp hr;
        memset(&hr, 0, sizeof hr);
        *end = '\0';
        hr.head = buf;
        if (status >= 300 && status < 400) {
            char loc[2048];
            if (!ocd_https_header(&hr, "Location", loc, sizeof loc)) { fail(err, errcap, "a redirect without a place"); goto done; }
            if (loc[0] == '/') {
                /* Relative: same scheme and host. */
                const char *sch = strstr(cur, "://");
                size_t pre = sch ? (size_t)(strchr(sch + 3, '/') ? strchr(sch + 3, '/') - cur : (long)strlen(cur)) : 0;
                char nu[sizeof cur];
                size_t ll = strlen(loc);
                if (pre + ll + 1 > sizeof nu) { fail(err, errcap, "a redirect too long"); goto done; }
                memcpy(nu, cur, pre);
                memcpy(nu + pre, loc, ll + 1);
                memcpy(cur, nu, pre + ll + 1);
            } else {
                snprintf(cur, sizeof cur, "%s", loc);
            }
            get_close(&c, have_cli);
            continue;
        }
        if (status != 200) { fail(err, errcap, "%s answered %d", host, status); goto done; }
        char te[64];
        if (ocd_https_header(&hr, "Transfer-Encoding", te, sizeof te) && strcasestr(te, "chunked")) {
            fail(err, errcap, "%s sent the file chunked, which is not supported", host);
            goto done;
        }
        char cl[32];
        uint64_t want = ocd_https_header(&hr, "Content-Length", cl, sizeof cl) ? strtoull(cl, NULL, 10) : 0;
        if (want > max_bytes) { fail(err, errcap, "the file is larger than expected"); goto done; }
        fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) { fail(err, errcap, "cannot write %s", path); goto done; }
        mbedtls_sha256_context sh;
        mbedtls_sha256_init(&sh);
        mbedtls_sha256_starts(&sh, 0);
        uint64_t total = 0;
        char *b = end + 4;
        size_t have = len - (size_t)(b - buf);
        for (;;) {
            if (have) {
                total += have;
                if (total > max_bytes) { fail(err, errcap, "the file is larger than expected"); mbedtls_sha256_free(&sh); goto done; }
                mbedtls_sha256_update(&sh, (const unsigned char *)b, have);
                for (size_t off = 0; off < have; ) {
                    ssize_t wn = write(fd, b + off, have - off);
                    if (wn <= 0) { fail(err, errcap, "writing %s failed", path); mbedtls_sha256_free(&sh); goto done; }
                    off += (size_t)wn;
                }
            }
            if (want && total >= want) break;
            if (stop && *stop) { fail(err, errcap, "stopped"); mbedtls_sha256_free(&sh); goto done; }
            long got = hread(&c, buf, sizeof buf);
            if (got < 0) { fail(err, errcap, "read from %s failed", host); mbedtls_sha256_free(&sh); goto done; }
            if (got == 0) break;
            b = buf;
            have = (size_t)got;
        }
        mbedtls_sha256_finish(&sh, sha256);
        mbedtls_sha256_free(&sh);
        if (want && total != want) { fail(err, errcap, "the download from %s stopped short", host); goto done; }
        rc = 0;
    done:
        if (fd >= 0 && close(fd) != 0 && rc == 0) { fail(err, errcap, "writing %s failed", path); rc = -1; }
        get_close(&c, have_cli);
        return rc;
    }
    fail(err, errcap, "too many redirects");
    return -1;
}
