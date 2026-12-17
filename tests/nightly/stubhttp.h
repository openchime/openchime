/* The driver's servers (docs/details/TESTING.md §2.2c): a small HTTP/1.1
 * server on loopback, in threads of the driver's own, that the stand-ins for
 * everything outside the run are built on -- central, an S3 endpoint, an ACME
 * directory, a summary endpoint, the sites a link preview fetches and the
 * targets an outgoing webhook posts to. Plain, or TLS with a certificate the
 * flow hands it (testpki.h), as the daemon is told to trust it in
 * OPENCHIME_EXTRA_CA.
 *
 * Each request is recorded whole -- method, path, head and body -- in the
 * order it came, and answered by the stub's handler. The server takes every
 * connection on a thread of its own, so a daemon that holds one open while it
 * opens another is never kept waiting, and the driver's own thread is never
 * one of them: a step that waits on the daemon (SYNC, CLOCK_ADVANCE) can wait
 * while the daemon talks to a stub.
 *
 * Nothing here waits on a clock: accept and read block until something comes.
 * Header-only; every function is static inline (a test folder holds no
 * helper .c). */
#ifndef OC_NIGHTLY_STUBHTTP_H
#define OC_NIGHTLY_STUBHTTP_H

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#include "ocn/tls.h"

typedef struct {
    char    method[16];
    char    path[2048];     /* with its query */
    char   *head;           /* the request line and headers, NUL-terminated */
    char   *body;           /* NUL-terminated beyond body_len */
    size_t  body_len;
} stub_req;

typedef struct {
    int     status;         /* 0: no answer, the connection closed as a refusal */
    char    headers[2048];  /* lines each ending "\r\n" */
    char   *body;           /* heap, the server frees it */
    size_t  body_len;
} stub_resp;

/* What a stub answers `rq` with: `rs` filled (stub_resp_text and the like). */
typedef void (*stub_handler)(void *ctx, const stub_req *rq, stub_resp *rs);

typedef struct stub_http {
    int             lfd, port, tls;
    ocn_tls_server  srv;
    stub_handler    fn;
    void           *ctx;
    pthread_t       th;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int             live;        /* connections being served */
    int             fds[256];    /* their sockets, shut at stop */
    volatile int    stop;
    char           *log;         /* every request: "METHOD PATH\n<head>\n<body>\n\x1e\n" */
    size_t          log_len, log_cap;
    int             n_req;
} stub_http;

/* ---- answers -------------------------------------------------------------- */

static inline void stub_resp_bytes(stub_resp *rs, int status, const char *ctype, const void *b, size_t n) {
    rs->status = status;
    free(rs->body);
    rs->body = malloc(n + 1);
    if (rs->body) { if (n) memcpy(rs->body, b, n); rs->body[n] = '\0'; rs->body_len = n; }
    if (ctype) snprintf(rs->headers + strlen(rs->headers), sizeof rs->headers - strlen(rs->headers), "Content-Type: %s\r\n", ctype);
}

static inline void stub_resp_text(stub_resp *rs, int status, const char *ctype, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    char *b = malloc((size_t)(n > 0 ? n : 0) + 1);
    if (!b) return;
    va_start(ap, fmt);
    vsnprintf(b, (size_t)n + 1, fmt, ap);
    va_end(ap);
    stub_resp_bytes(rs, status, ctype, b, (size_t)n);
    free(b);
}

static inline void stub_resp_header(stub_resp *rs, const char *fmt, ...) {
    size_t o = strlen(rs->headers);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(rs->headers + o, sizeof rs->headers - o, fmt, ap);
    va_end(ap);
    o = strlen(rs->headers);
    if (o + 2 < sizeof rs->headers) { rs->headers[o] = '\r'; rs->headers[o + 1] = '\n'; rs->headers[o + 2] = '\0'; }
}

/* A request header's value, trimmed, into `out`; 1 when present. */
static inline int stub_req_header(const stub_req *rq, const char *name, char *out, size_t cap) {
    size_t nl = strlen(name);
    for (const char *p = rq->head ? strstr(rq->head, "\r\n") : NULL; p && p[2]; ) {
        p += 2;
        if (!strncasecmp(p, name, nl) && p[nl] == ':') {
            const char *v = p + nl + 1;
            while (*v == ' ' || *v == '\t') v++;
            size_t l = strcspn(v, "\r\n");
            while (l && (v[l - 1] == ' ' || v[l - 1] == '\t')) l--;
            snprintf(out, cap, "%.*s", (int)l, v);
            return 1;
        }
        p = strstr(p, "\r\n");
    }
    return 0;
}

/* Whether the path, its query left off, is `path`. */
static inline int stub_req_is(const stub_req *rq, const char *method, const char *path) {
    size_t l = strcspn(rq->path, "?");
    return (!method || !strcmp(rq->method, method)) && strlen(path) == l && !strncmp(rq->path, path, l);
}

/* A query parameter's value, as sent (not decoded), into `out`; 1 when present. */
static inline int stub_req_query(const stub_req *rq, const char *name, char *out, size_t cap) {
    const char *q = strchr(rq->path, '?');
    size_t nl = strlen(name);
    while (q && *q) {
        q++;
        if (!strncmp(q, name, nl) && q[nl] == '=') {
            size_t l = strcspn(q + nl + 1, "&#");
            snprintf(out, cap, "%.*s", (int)l, q + nl + 1);
            return 1;
        }
        q = strchr(q, '&');
    }
    return 0;
}

/* ---- the connection ---------------------------------------------------------- */

typedef struct {
    stub_http   *s;
    int          fd;
    ocn_tls_conn conn;
    int          tls;
    char        *buf;
    size_t       len, cap;
} stub_conn;

static inline int stub_conn_read(stub_conn *c) {
    if (c->len + 65536 + 1 > c->cap) {
        size_t cap = c->cap ? 2 * c->cap : 131072;
        char *p = realloc(c->buf, cap);
        if (!p) return -1;
        c->buf = p; c->cap = cap;
    }
    if (c->tls) {
        for (;;) {
            size_t k = 0;
            ocn_tls_status st = ocn_tls_read(&c->conn, c->buf + c->len, 65536, &k);
            if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
            if (st != OCN_TLS_OK || k == 0) return -1;
            c->len += k;
            return 0;
        }
    }
    ssize_t r = recv(c->fd, c->buf + c->len, 65536, 0);
    if (r <= 0) return -1;
    c->len += (size_t)r;
    return 0;
}

static inline int stub_conn_write(stub_conn *c, const void *b, size_t n) {
    const char *p = b;
    while (n) {
        if (c->tls) {
            size_t k = 0;
            ocn_tls_status st = ocn_tls_write(&c->conn, p, n, &k);
            if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
            if (st != OCN_TLS_OK) return -1;
            p += k; n -= k;
        } else {
            ssize_t w = send(c->fd, p, n, MSG_NOSIGNAL);
            if (w <= 0) return -1;
            p += w; n -= (size_t)w;
        }
    }
    return 0;
}

static inline void stub_record(stub_http *s, const stub_req *rq) {
    size_t need = strlen(rq->method) + strlen(rq->path) + strlen(rq->head) + rq->body_len + 16;
    pthread_mutex_lock(&s->mu);
    if (s->log_len + need + 1 > s->log_cap) {
        size_t cap = s->log_cap ? s->log_cap : 65536;
        while (cap < s->log_len + need + 1) cap *= 2;
        char *p = realloc(s->log, cap);
        if (p) { s->log = p; s->log_cap = cap; }
    }
    if (s->log_len + need + 1 <= s->log_cap) {
        int w = snprintf(s->log + s->log_len, s->log_cap - s->log_len, "%s %s\n%s\n", rq->method, rq->path, rq->head);
        s->log_len += (size_t)w;
        memcpy(s->log + s->log_len, rq->body, rq->body_len);
        s->log_len += rq->body_len;
        memcpy(s->log + s->log_len, "\n\x1e\n", 3);
        s->log_len += 3;
        s->log[s->log_len] = '\0';
    }
    s->n_req++;
    pthread_mutex_unlock(&s->mu);
}

/* One request read whole from `c` into `rq`: 0, or -1 when the peer has gone. */
static inline int stub_read_request(stub_conn *c, stub_req *rq) {
    char *end;
    while (!(end = c->len ? memmem(c->buf, c->len, "\r\n\r\n", 4) : NULL))
        if (stub_conn_read(c) != 0) return -1;
    size_t hl = (size_t)(end - c->buf) + 4;
    memset(rq, 0, sizeof *rq);
    rq->head = malloc(hl + 1);
    if (!rq->head) return -1;
    memcpy(rq->head, c->buf, hl - 2);
    rq->head[hl - 2] = '\0';
    sscanf(rq->head, "%15s %2047s", rq->method, rq->path);
    char v[64];
    size_t clen = 0;
    int chunked = stub_req_header(rq, "Transfer-Encoding", v, sizeof v) && strstr(v, "chunked");
    if (stub_req_header(rq, "Content-Length", v, sizeof v)) clen = strtoull(v, NULL, 10);
    memmove(c->buf, c->buf + hl, c->len - hl);
    c->len -= hl;
    if (!chunked) {
        while (c->len < clen) if (stub_conn_read(c) != 0) return -1;
        rq->body = malloc(clen + 1);
        if (!rq->body) return -1;
        memcpy(rq->body, c->buf, clen);
        rq->body[clen] = '\0';
        rq->body_len = clen;
        memmove(c->buf, c->buf + clen, c->len - clen);
        c->len -= clen;
        return 0;
    }
    /* Chunked: each chunk's size line, its bytes, CRLF; a zero ends it. */
    size_t o = 0, bcap = 4096;
    rq->body = malloc(bcap);
    for (;;) {
        char *nl;
        while (!(nl = c->len ? memmem(c->buf, c->len, "\r\n", 2) : NULL)) if (stub_conn_read(c) != 0) return -1;
        size_t n = strtoull(c->buf, NULL, 16), sl = (size_t)(nl - c->buf) + 2;
        while (c->len < sl + n + 2) if (stub_conn_read(c) != 0) return -1;
        if (o + n + 1 > bcap) { while (o + n + 1 > bcap) bcap *= 2; rq->body = realloc(rq->body, bcap); if (!rq->body) return -1; }
        memcpy(rq->body + o, c->buf + sl, n);
        o += n;
        memmove(c->buf, c->buf + sl + n + 2, c->len - sl - n - 2);
        c->len -= sl + n + 2;
        if (!n) break;
    }
    rq->body[o] = '\0';
    rq->body_len = o;
    return 0;
}

static inline const char *stub_reason(int status) {
    switch (status) {
    case 200: return "OK"; case 201: return "Created"; case 202: return "Accepted"; case 204: return "No Content";
    case 301: return "Moved Permanently"; case 302: return "Found"; case 303: return "See Other";
    case 400: return "Bad Request"; case 401: return "Unauthorized"; case 403: return "Forbidden";
    case 404: return "Not Found"; case 409: return "Conflict"; case 422: return "Unprocessable Entity";
    case 429: return "Too Many Requests"; case 500: return "Internal Server Error"; case 503: return "Service Unavailable";
    default: return "Status";
    }
}

static inline void *stub_serve(void *arg) {
    stub_conn *c = arg;
    stub_http *s = c->s;
    int ok = 1;
    if (c->tls) {
        ok = ocn_tls_conn_init(&c->conn, &s->srv.conf, c->fd) == 0;
        if (ok) {
            ocn_tls_status st;
            do st = ocn_tls_handshake(&c->conn); while (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE);
            ok = st == OCN_TLS_OK;
        }
    }
    while (ok && !s->stop) {
        stub_req rq;
        memset(&rq, 0, sizeof rq);           /* a peer that closes before a request leaves it untouched */
        if (stub_read_request(c, &rq) != 0) { free(rq.head); free(rq.body); break; }
        stub_record(s, &rq);
        stub_resp rs;
        memset(&rs, 0, sizeof rs);
        s->fn(s->ctx, &rq, &rs);
        char v[32];
        int close_after = stub_req_header(&rq, "Connection", v, sizeof v) && !strcasecmp(v, "close");
        if (rs.status == 0) ok = 0;
        else {
            char head[4096];
            int n = snprintf(head, sizeof head, "HTTP/1.1 %d %s\r\n%sContent-Length: %zu\r\nConnection: %s\r\n\r\n",
                             rs.status, stub_reason(rs.status), rs.headers, rs.body_len, close_after ? "close" : "keep-alive");
            ok = stub_conn_write(c, head, (size_t)n) == 0 &&
                 (!strcmp(rq.method, "HEAD") || !rs.body_len || stub_conn_write(c, rs.body, rs.body_len) == 0) && !close_after;
        }
        free(rs.body);
        free(rq.head);
        free(rq.body);
    }
    if (c->tls) ocn_tls_conn_free(&c->conn);
    pthread_mutex_lock(&s->mu);
    for (int i = 0; i < 256; i++) if (s->fds[i] == c->fd) s->fds[i] = 0;
    pthread_mutex_unlock(&s->mu);
    close(c->fd);
    free(c->buf);
    free(c);
    pthread_mutex_lock(&s->mu);
    s->live--;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
    return NULL;
}

static inline void *stub_accept(void *arg) {
    stub_http *s = arg;
    for (;;) {
        int fd = accept4(s->lfd, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) { if (errno == EINTR) continue; break; }
        if (s->stop) { close(fd); break; }
        stub_conn *c = calloc(1, sizeof *c);
        if (!c) { close(fd); continue; }
        c->s = s; c->fd = fd; c->tls = s->tls;
        pthread_mutex_lock(&s->mu);
        s->live++;
        for (int i = 0; i < 256; i++) if (!s->fds[i]) { s->fds[i] = fd; break; }
        pthread_mutex_unlock(&s->mu);
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &at, stub_serve, c) != 0) {
            close(fd); free(c);
            pthread_mutex_lock(&s->mu); s->live--; pthread_mutex_unlock(&s->mu);
        }
        pthread_attr_destroy(&at);
    }
    return NULL;
}

/* A server on 127.0.0.1, answering through `fn`; TLS with the certificate
 * and key at `cert_path` and `key_path` (PEM files), or plain when they are
 * NULL. NULL when it could not listen. */
static inline stub_http *stub_http_start(stub_handler fn, void *ctx, const char *cert_path, const char *key_path) {
    stub_http *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->fn = fn; s->ctx = ctx;
    pthread_mutex_init(&s->mu, NULL);
    pthread_cond_init(&s->cv, NULL);
    if (cert_path && key_path) {
        if (ocn_tls_server_init(&s->srv, cert_path, key_path) != 0) { free(s); return NULL; }
        s->srv.conf.MBEDTLS_PRIVATE(alpn_list) = NULL;   /* a web server: it takes no protocol of ours */
        s->tls = 1;
    }
    s->lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int one = 1;
    setsockopt(s->lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof a;
    if (s->lfd < 0 || bind(s->lfd, (struct sockaddr *)&a, sizeof a) != 0 || listen(s->lfd, 64) != 0 ||
        getsockname(s->lfd, (struct sockaddr *)&a, &al) != 0 || pthread_create(&s->th, NULL, stub_accept, s) != 0) {
        if (s->lfd >= 0) close(s->lfd);
        if (s->tls) ocn_tls_server_free(&s->srv);
        free(s);
        return NULL;
    }
    s->port = ntohs(a.sin_port);
    return s;
}

static inline int stub_http_port(const stub_http *s) { return s ? s->port : 0; }

/* How many requests have come whose path begins with `prefix` (NULL: all). */
static inline int stub_http_count(stub_http *s, const char *prefix) {
    int n = 0;
    pthread_mutex_lock(&s->mu);
    for (const char *p = s->log; p && *p; ) {
        const char *sp = strchr(p, ' ');
        if (sp && (!prefix || !strncmp(sp + 1, prefix, strlen(prefix)))) n++;
        const char *e = strstr(p, "\n\x1e\n");
        p = e ? e + 3 : NULL;
    }
    pthread_mutex_unlock(&s->mu);
    return n;
}

/* Every request so far, as recorded (heap). */
static inline char *stub_http_log(stub_http *s) {
    pthread_mutex_lock(&s->mu);
    char *out = strdup(s->log ? s->log : "");
    pthread_mutex_unlock(&s->mu);
    return out;
}

/* The body of the last request whose path begins with `prefix` (heap), or NULL. */
static inline char *stub_http_last_body(stub_http *s, const char *prefix) {
    char *out = NULL;
    pthread_mutex_lock(&s->mu);
    for (const char *p = s->log; p && *p; ) {
        const char *sp = strchr(p, ' '), *e = strstr(p, "\n\x1e\n"), *line = strchr(p, '\n');
        if (sp && line && e && (!prefix || !strncmp(sp + 1, prefix, strlen(prefix)))) {
            /* The head ends with its last header's CRLF, then the recorder's LF. */
            const char *body = strstr(line + 1, "\r\n\n");
            if (body && body < e) { free(out); out = strndup(body + 3, (size_t)(e - body - 3)); }
        }
        p = e ? e + 3 : NULL;
    }
    pthread_mutex_unlock(&s->mu);
    return out;
}

static inline void stub_http_stop(stub_http *s) {
    if (!s) return;
    s->stop = 1;
    shutdown(s->lfd, SHUT_RDWR);
    close(s->lfd);
    pthread_join(s->th, NULL);
    pthread_mutex_lock(&s->mu);
    /* A connection kept open waits on its peer: shut, so it ends. */
    for (int i = 0; i < 256; i++) if (s->fds[i]) shutdown(s->fds[i], SHUT_RDWR);
    while (s->live) pthread_cond_wait(&s->cv, &s->mu);
    pthread_mutex_unlock(&s->mu);
    if (s->tls) ocn_tls_server_free(&s->srv);
    free(s->log);
    pthread_mutex_destroy(&s->mu);
    pthread_cond_destroy(&s->cv);
    free(s);
}

#endif /* OC_NIGHTLY_STUBHTTP_H */
