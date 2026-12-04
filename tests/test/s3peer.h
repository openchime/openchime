/* An S3 endpoint in process, behind the S3 backend's dialer
 * (libs/openchimed/src/ocd/blob_backend.h, ocd_s3_dialer): each connection the
 * backend dials is a pair of buffers here, no socket and no thread. What the
 * backend sends is kept; when it reads, the request that has arrived whole is
 * handed to the suite's `serve`, whose answer is what the read returns. A read
 * with no whole request to answer fails, as a real connection would after its
 * timeout: the backend never waits on a peer that has nothing to say.
 *
 * `serve` answers with s3peer_respond and returns what becomes of the
 * connection: S3PEER_KEEP, S3PEER_CLOSE after the answer, or S3PEER_DROP, closed
 * with no answer at all (a kept connection gone stale). */
#ifndef OC_TEST_S3PEER_H
#define OC_TEST_S3PEER_H

#include "ocd/blob_backend.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

enum { S3PEER_KEEP = 0, S3PEER_CLOSE = 1, S3PEER_DROP = -1 };

typedef struct s3peer s3peer;

typedef struct {
    s3peer  *srv;
    uint8_t *in;  size_t in_len, in_cap;     /* sent by the backend, not yet answered */
    uint8_t *out; size_t out_len, out_off;   /* the answers, not yet read */
    int      closed;                         /* by the peer: reads end once `out` is read */
    int      nth;                            /* requests taken on it, this one included */
} s3peer_conn;

/* One whole request: its method, its target (path and query), its header block
 * (NUL-terminated, the blank line left off) and its body. */
typedef int (*s3peer_serve_fn)(void *ctx, s3peer_conn *c, const char *method, const char *target,
                               const char *head, const uint8_t *body, size_t blen);

struct s3peer {
    s3peer_serve_fn serve;
    void           *ctx;
    int             dials;      /* connections the backend opened */
    ocd_s3_dialer   dialer;
};

/* Append `n` bytes to a growing buffer; 0, or -1 out of memory. */
static inline int s3peer_append(uint8_t **buf, size_t *len, size_t *cap, const void *p, size_t n) {
    if (*len + n > *cap) {
        size_t nc = *cap ? *cap : 4096;
        while (nc < *len + n) nc *= 2;
        uint8_t *g = realloc(*buf, nc);
        if (!g) return -1;
        *buf = g;
        *cap = nc;
    }
    memcpy(*buf + *len, p, n);
    *len += n;
    return 0;
}

/* The answer to the request being served: `status` ("200 OK"), any further
 * header lines (each ending "\r\n", or ""), and the body. */
static inline void s3peer_respond(s3peer_conn *c, const char *status, const char *headers,
                                  const void *body, size_t len) {
    char head[512];
    int n = snprintf(head, sizeof head, "HTTP/1.1 %s\r\nContent-Length: %zu\r\n%s\r\n", status, len,
                     headers ? headers : "");
    if (c->out_off == c->out_len) c->out_off = c->out_len = 0;   /* all read: start over */
    size_t have = c->out_len;
    uint8_t *grown = realloc(c->out, have + (size_t)n + len + 1);
    if (!grown) return;
    c->out = grown;
    memcpy(c->out + have, head, (size_t)n);
    if (len) memcpy(c->out + have + (size_t)n, body, len);
    c->out_len = have + (size_t)n + len;
}

/* Header `name`'s value in a header block, into `out` ("" when absent). */
static inline void s3peer_header(const char *head, const char *name, char *out, size_t cap) {
    out[0] = '\0';
    size_t nl = strlen(name);
    for (const char *p = head; *p; p++) {
        if ((p == head || p[-1] == '\n') && strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
            const char *v = p + nl + 1;
            while (*v == ' ') v++;
            const char *e = strpbrk(v, "\r\n");
            size_t l = e ? (size_t)(e - v) : strlen(v);
            if (l >= cap) l = cap - 1;
            memcpy(out, v, l);
            out[l] = '\0';
            return;
        }
    }
}

/* Serve the first whole request waiting on `c`: 1 if there was one, 0 if not. */
static inline int s3peer_take(s3peer_conn *c) {
    if (c->in_len < 4) return 0;
    size_t hlen = 0;
    for (size_t i = 0; i + 4 <= c->in_len; i++)
        if (memcmp(c->in + i, "\r\n\r\n", 4) == 0) { hlen = i; break; }
    if (!hlen) return 0;
    char *head = malloc(hlen + 1);
    if (!head) return 0;
    memcpy(head, c->in, hlen);
    head[hlen] = '\0';
    char cl[32];
    s3peer_header(head, "Content-Length", cl, sizeof cl);
    size_t blen = cl[0] ? (size_t)strtoull(cl, NULL, 10) : 0;
    if (c->in_len < hlen + 4 + blen) { free(head); return 0; }
    char method[16] = "", target[2048] = "";
    if (sscanf(head, "%15s %2047s", method, target) != 2) { free(head); return 0; }
    c->nth++;
    int what = c->srv->serve(c->srv->ctx, c, method, target, head, c->in + hlen + 4, blen);
    free(head);
    size_t used = hlen + 4 + blen;
    memmove(c->in, c->in + used, c->in_len - used);
    c->in_len -= used;
    if (what != S3PEER_KEEP) c->closed = 1;
    return 1;
}

static inline void *s3peer_dial(void *ctx) {
    s3peer *p = ctx;
    s3peer_conn *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->srv = p;
    p->dials++;
    return c;
}

static inline long s3peer_send(void *conn, const void *buf, size_t len) {
    s3peer_conn *c = conn;
    if (c->closed) { errno = EPIPE; return -1; }
    return s3peer_append(&c->in, &c->in_len, &c->in_cap, buf, len) == 0 ? (long)len : -1;
}

static inline long s3peer_recv(void *conn, void *buf, size_t cap) {
    s3peer_conn *c = conn;
    for (;;) {
        if (c->out_off < c->out_len) {
            size_t n = c->out_len - c->out_off < cap ? c->out_len - c->out_off : cap;
            memcpy(buf, c->out + c->out_off, n);
            c->out_off += n;
            return (long)n;
        }
        if (c->closed) return 0;
        if (!s3peer_take(c)) { errno = ETIMEDOUT; return -1; }
    }
}

static inline int s3peer_readable(void *conn) {
    s3peer_conn *c = conn;
    return c->closed || c->out_off < c->out_len;
}

static inline void s3peer_close(void *conn) {
    s3peer_conn *c = conn;
    if (!c) return;
    free(c->in);
    free(c->out);
    free(c);
}

/* Put `p` behind the S3 backend: every S3 store opened after dials it. */
static inline void s3peer_install(s3peer *p, s3peer_serve_fn serve, void *ctx) {
    memset(p, 0, sizeof *p);
    p->serve = serve;
    p->ctx = ctx;
    p->dialer.dial = s3peer_dial;
    p->dialer.send = s3peer_send;
    p->dialer.recv = s3peer_recv;
    p->dialer.readable = s3peer_readable;
    p->dialer.close = s3peer_close;
    p->dialer.ctx = p;
    ocd_blob_s3_seam_set_dialer(&p->dialer);
}

/* The network back for stores opened after. */
static inline void s3peer_remove(void) { ocd_blob_s3_seam_set_dialer(NULL); }

#endif
