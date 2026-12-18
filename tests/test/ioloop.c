/* The I/O threads' work (libs/openchimed/src/ocd/ioloop.c), driven a step at a
 * time on this thread: a pool started with no threads, a TLS client on one end
 * of a socket pair and the other end handed over, each turn of the pool run
 * with ocd_ioloop_step, and the events read back as the event loop reads them.
 * Checks that a connection opens with the protocol it negotiated; that frames
 * split at awkward places arrive whole and in order, and sends leave in order;
 * that a paused connection delivers nothing until resumed; that output held by
 * a reader that does not read is reported written once it drains; that
 * close_after closes after the last byte; that a peer's close is reported once
 * and the socket kept until the loop closes it; and that a command for a
 * connection already closed is ignored. And HTTP (ARCH-32): a request for a
 * loop route is parsed there, sent in pieces or at once, and reported once; a
 * static route is answered there; every refusal -- 400, 404, 405, 408, 413 --
 * is answered there and never reported; one request per connection; a request
 * not whole by its deadline on the held clock is answered 408; and a plaintext
 * socket (the health port, ARCH-25) is served its own site. Then the read
 * budget: a turn reads no more than a budget's worth of one connection, the
 * rest on the turns after; and the WebSocket transport, the browser client's. */

#include "ocd/ioloop.h"
#include "ocd/appsocket.h"
#include "ocd/config.h"
#include "ocd/netloop.h"   /* ocd_netloop_stats: what each turn read */
#include "ocs/clock.h"
#include "ocw/framebuf.h"
#include "ocw/protocol.h"
#include "ocn/tls.h"
#include "check.h"
#include "testenv.h"
#include "testpki.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

/* Turns of the pool until a turn finds nothing to do: everything sent to it
 * has been taken in, and everything it could write is written. 0, or -1 if it
 * never came to rest. */
static int settle(ocd_ioloop *io) {
    for (int turns = 0; turns < 100000; turns++)
        if (ocd_ioloop_step(io) == 0) return 0;
    return -1;
}

/* After a settle: the next event of `kind`, skipping any other, or NULL when
 * none has been posted. */
static ocd_io_event *take_kind(ocd_ioloop *io, ocd_io_kind kind) {
    if (settle(io) != 0) return NULL;
    for (;;) {
        ocd_io_event *e = ocd_ioloop_next(io);
        if (!e || e->kind == kind) return e;
        ocd_io_event_free(e);
    }
}

/* After a settle: how many events of `kind` for `id` are waiting, all of them
 * taken. */
static int count_kind(ocd_ioloop *io, ocd_io_kind kind, uint64_t id) {
    int n = 0;
    if (settle(io) != 0) return -1;
    for (ocd_io_event *e; (e = ocd_ioloop_next(io)) != NULL; ocd_io_event_free(e))
        if (e->kind == kind && e->conn_id == id) n++;
    return n;
}

/* Bytes waiting in a socket's receive queue, not yet read by its owner. */
static int unread_bytes(int fd) {
    int n = 0;
    return ioctl(fd, FIONREAD, &n) == 0 ? n : -1;
}

static int nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    return fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0 ? -1 : 0;
}

/* A client's end: its socket, and TLS over it. */
typedef struct { int fd; ocn_tls_client cli; ocn_tls_conn conn; ocw_framebuf fb; } tclient;

static void tclient_close(tclient *c) {
    ocw_framebuf_free(&c->fb);
    ocn_tls_conn_free(&c->conn);
    ocn_tls_client_free(&c->cli);
    close(c->fd);
}

/* Write all of `b`, letting the pool take in what the socket cannot hold. */
static int twrite(ocd_ioloop *io, tclient *c, const uint8_t *b, size_t len) {
    size_t sent = 0;
    int stuck = 0;
    while (sent < len) {
        size_t n = 0;
        ocn_tls_status st = ocn_tls_write(&c->conn, b + sent, len - sent, &n);
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) {
            if (stuck++ || settle(io) != 0) return -1;   /* a turn of the pool frees the socket */
            continue;
        }
        if (st != OCN_TLS_OK) return -1;
        sent += n;
        stuck = 0;
    }
    return 0;
}

/* Read what has arrived, letting the pool write more when nothing has. OK with
 * *n set; WANT_READ when the pool has nothing more to send; or the read's
 * status. */
static ocn_tls_status tread(ocd_ioloop *io, tclient *c, void *buf, size_t cap, size_t *n) {
    for (;;) {
        *n = 0;
        ocn_tls_status st = ocn_tls_read(&c->conn, buf, cap, n);
        if (st != OCN_TLS_WANT_READ && st != OCN_TLS_WANT_WRITE) return st;
        if (unread_bytes(c->fd) > 0) continue;
        if (settle(io) != 0 || unread_bytes(c->fd) <= 0) return st;
    }
}

/* The next frame's payload as a u32 (the tests' frames carry one), -1 at close
 * or when the pool has sent nothing more. */
static long tread_u32(ocd_ioloop *io, tclient *c) {
    for (;;) {
        const uint8_t *f; size_t fl;
        int r = ocw_framebuf_next(&c->fb, &f, &fl);
        if (r < 0) return -1;
        if (r == 1) {
            ocw_header h; ocw_rbuf p;
            if (ocw_parse_frame(f, fl, &h, &p) != OCW_OK) return -1;
            return (long)ocw_r_u32(&p);
        }
        uint8_t buf[16384]; size_t n = 0;
        if (tread(io, c, buf, sizeof buf, &n) != OCN_TLS_OK || !n) return -1;
        if (ocw_framebuf_push(&c->fb, buf, n) != 0) return -1;
    }
}

/* Everything the peer sends until it closes, as a string. */
static size_t tread_all(ocd_ioloop *io, tclient *c, char *buf, size_t cap) {
    size_t got = 0;
    while (got + 1 < cap) {
        size_t n = 0;
        if (tread(io, c, buf + got, cap - 1 - got, &n) != OCN_TLS_OK || !n) break;
        got += n;
    }
    buf[got] = 0;
    return got;
}

/* A frame whose payload is `v` and `pad` bytes more, big-endian. */
static size_t mk_frame(uint8_t *out, size_t cap, uint32_t v, size_t pad) {
    ocw_wbuf w; ocw_wbuf_init(&w, out, cap);
    ocw_w_u32(&w, (uint32_t)(4 + 4 + pad));
    ocw_w_u16(&w, OCW_PROTOCOL_VERSION);
    ocw_w_u16(&w, OCW_MSG_TYPING);
    ocw_w_u32(&w, v);
    for (size_t i = 0; i < pad; i++) ocw_w_u8(&w, (uint8_t)i);
    return w.overflow ? 0 : w.len;
}

static uint32_t frame_u32(const ocd_io_event *e) {
    ocw_header h; ocw_rbuf p;
    if (ocw_parse_frame(e->data, e->len, &h, &p) != OCW_OK) return 0xFFFFFFFFu;
    return ocw_r_u32(&p);
}

/* A TLS connection `id`: the client on one end of a socket pair offering
 * `alpn`, the other end handed to the pool; the two handshake in turn until
 * the client is through and the pool has said OPENED. The pool's end in
 * *fd_out, and whether OPENED said HTTP in *http_out. */
static int open_conn(ocd_ioloop *io, uint64_t id, tclient *c, const char **alpn, int *fd_out, int *http_out) {
    memset(c, 0, sizeof *c);
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return -1;
    if (nonblock(fds[0]) != 0 || nonblock(fds[1]) != 0) return -1;
    c->fd = fds[0];
    if (ocn_tls_client_init_ex(&c->cli, NULL, alpn) != 0) return -1;
    if (ocn_tls_conn_init(&c->conn, &c->cli.conf, c->fd) != 0) return -1;
    if (ocw_framebuf_init(&c->fb) != 0) return -1;
    if (ocd_ioloop_adopt(io, fds[1], id, "127.0.0.1", 0) != 0) return -1;
    for (;;) {
        ocn_tls_status st = ocn_tls_handshake(&c->conn);
        if (settle(io) != 0) return -1;
        if (st == OCN_TLS_OK) break;
        if (st != OCN_TLS_WANT_READ && st != OCN_TLS_WANT_WRITE) return -1;
        if (unread_bytes(c->fd) <= 0) return -1;     /* the pool answered nothing: stuck */
    }
    ocd_io_event *e = take_kind(io, OCD_IO_OPENED);
    if (!e || e->conn_id != id) { ocd_io_event_free(e); return -1; }
    *fd_out = fds[1];
    if (http_out) *http_out = e->http;
    ocd_io_event_free(e);
    return 0;
}

static const char *oc1_alpn[] = { OCW_ALPN_PROTO, NULL };
static const char *http_alpn[] = { OCW_ALPN_HTTP11, NULL };

/* The sites the HTTP checks are served: on TLS a loop route and a static one,
 * with a small body limit so 413 is cheap to reach; in plaintext a health route
 * and a fallback for everything else. */
static const ocd_http_route T_ROUTES[] = {
    { "POST", "/webhook/", 1, OCD_HTTP_LOOP, 64, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/static",   0, OCD_HTTP_STATIC, 0, "text/plain", "hello", 5, NULL, NULL, 0, NULL, NULL },
};
static const ocd_http_site T_SITE = { T_ROUTES, 2, NULL };
static const ocd_http_route P_ROUTES[] = {
    { NULL, "/healthz", 0, OCD_HTTP_STATIC, 16, "text/plain", "OK", 2, NULL, NULL, 0, NULL, NULL },
};
static const ocd_http_route P_FALLBACK = { NULL, "/", 1, OCD_HTTP_STATIC, 16, "text/html", "<p>here</p>", 11, NULL, NULL, 0, NULL, NULL };
static const ocd_http_site P_SITE = { P_ROUTES, 1, &P_FALLBACK };

static size_t plain_read_all(int fd, char *buf, size_t cap) {
    size_t got = 0;
    while (got + 1 < cap) {
        ssize_t r = recv(fd, buf + got, cap - 1 - got, 0);
        if (r <= 0) break;
        got += (size_t)r;
    }
    buf[got] = 0;
    return got;
}

static int count_of(const char *hay, const char *needle) {
    int n = 0;
    for (const char *p = strstr(hay, needle); p; p = strstr(p + 1, needle)) n++;
    return n;
}

/* Send `req` on a fresh HTTP connection `id` and return what comes back, having
 * seen the connection answered by the pool: finished (CLOSED) with no request
 * reported, then closed here as the loop would. */
static int http_exchange(ocd_ioloop *io, uint64_t id, const char *req, size_t rl, char *resp, size_t cap) {
    tclient w; int wfd = -1, whttp = -1;
    if (open_conn(io, id, &w, http_alpn, &wfd, &whttp) != 0 || whttp != 1) return -1;
    int ok = twrite(io, &w, (const uint8_t *)req, rl) == 0 && settle(io) == 0;
    int reported = 0, closed = 0;
    for (ocd_io_event *e; (e = ocd_ioloop_next(io)) != NULL; ocd_io_event_free(e)) {
        if (e->kind == OCD_IO_HTTP_REQ) reported = 1;
        if (e->kind == OCD_IO_CLOSED && e->conn_id == id) closed = 1;
    }
    ocd_ioloop_close(io, id, wfd);
    tread_all(io, &w, resp, cap);
    tclient_close(&w);
    return ok && closed && !reported ? 0 : -1;
}

/* A plaintext connection, its server end adopted as the health port's. */
static int plain_open(ocd_ioloop *io, uint64_t id, int *cfd, int *sfd) {
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return -1;
    *cfd = fds[0]; *sfd = fds[1];
    if (nonblock(*sfd) != 0 || ocd_ioloop_adopt_plain(io, *sfd, id, "127.0.0.1") != 0) return -1;
    ocd_io_event *e = take_kind(io, OCD_IO_OPENED);
    int ok = e && e->conn_id == id && e->http == 1;
    ocd_io_event_free(e);
    return ok ? 0 : -1;
}

/* Whether connection `id` has finished (CLOSED); if so, it is closed as the
 * loop would close it. */
static int finished(ocd_ioloop *io, uint64_t id, int sfd) {
    ocd_io_event *e = take_kind(io, OCD_IO_CLOSED);
    int ok = e && e->conn_id == id;
    ocd_io_event_free(e);
    if (ok) ocd_ioloop_close(io, id, sfd);
    return ok;
}

static char g_dir[256], g_cert[300], g_key[300];

static void test_ioloop_all(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    ocn_tls_server srv;
    CHECK(ocn_tls_server_init(&srv, g_cert, g_key) == 0);
    ocd_ioloop *io = ocd_ioloop_start(0, &srv, NULL, &T_SITE, &P_SITE);
    CHECK(io != NULL);
    if (!io) { ocn_tls_server_free(&srv); ocs_clock_release(); return; }

    /* oc/1, then an HTTP client: OPENED says which. */
    tclient c, h; int fd = -1, hfd = -1, http = -1;
    CHECK(open_conn(io, 11, &c, oc1_alpn, &fd, &http) == 0 && http == 0);
    CHECK(open_conn(io, 12, &h, http_alpn, &hfd, &http) == 0 && http == 1);

    /* Five frames from the client, of several sizes, written in pieces cut at
     * awkward places -- inside a length, inside a header, inside a payload,
     * across a frame's end: each arrives whole, in order, and only once the
     * last of its bytes has. */
    {
        enum { N = 5 };
        static const size_t PAD[N] = { 0, 1, 37, 300, 5000 };
        uint8_t burst[8192]; size_t bl = 0, ends[N];
        for (uint32_t i = 0; i < N; i++) { bl += mk_frame(burst + bl, sizeof burst - bl, i, PAD[i]); ends[i] = bl; }
        const size_t cuts[] = { 1, 6, 9, ends[0] + 2, ends[1], ends[2] + 3, ends[3] + 4100, bl };
        size_t off = 0, prev_frames = 0;
        int bad = 0, whole = 1;
        for (size_t k = 0; k < sizeof cuts / sizeof cuts[0]; k++) {
            CHECK(twrite(io, &c, burst + off, cuts[k] - off) == 0);
            off = cuts[k];
            /* The frames whose last byte is in: exactly those have arrived. */
            size_t due = 0;
            while (due < N && ends[due] <= off) due++;
            for (ocd_io_event *e; (e = take_kind(io, OCD_IO_FRAME)) != NULL; ocd_io_event_free(e)) {
                if (e->conn_id != 11 || frame_u32(e) != prev_frames || e->len != 12 + PAD[prev_frames]) bad = 1;
                prev_frames++;
            }
            whole &= prev_frames == due;
        }
        CHECK(prev_frames == N && !bad && whole);
    }

    /* A handful of sends from the loop: they leave in order. */
    {
        for (uint32_t i = 0; i < 5; i++) {
            uint8_t f[64]; size_t fl = mk_frame(f, sizeof f, i, 8);
            CHECK(ocd_ioloop_send(io, 11, fd, f, fl, 0) == 0);
        }
        int bad = 0;
        for (uint32_t i = 0; i < 5; i++) if (tread_u32(io, &c) != (long)i) { bad = 1; break; }
        CHECK(!bad);
    }

    /* Paused, nothing is delivered; resumed, it all is, in order. */
    {
        ocd_ioloop_pause(io, 11, fd, 1);
        /* Commands are taken in order: once a send queued after the pause has
         * reached the client, the pause has taken hold. */
        uint8_t f[64]; size_t fl = mk_frame(f, sizeof f, 499, 0);
        CHECK(ocd_ioloop_send(io, 11, fd, f, fl, 0) == 0);
        CHECK(tread_u32(io, &c) == 499);
        for (uint32_t i = 0; i < 5; i++) { fl = mk_frame(f, sizeof f, 500 + i, 0); CHECK(twrite(io, &c, f, fl) == 0); }
        /* The pool has come to rest with the frames on its socket, unread:
         * there was something to deliver, and it delivered none of it. */
        ocd_io_event *e = take_kind(io, OCD_IO_FRAME);
        CHECK(e == NULL);
        ocd_io_event_free(e);
        CHECK(unread_bytes(fd) > 0);
        ocd_ioloop_pause(io, 11, fd, 0);
        int bad = 0;
        for (uint32_t i = 0; i < 5; i++) {
            e = take_kind(io, OCD_IO_FRAME);
            if (!e || frame_u32(e) != 500 + i) bad = 1;
            ocd_io_event_free(e);
            if (bad) break;
        }
        CHECK(!bad);
    }

    /* Held output: two frames, more than a small socket buffer holds, sent to
     * a client that is not reading. Held, nothing is reported written; once
     * the client reads them, a WRITTEN report accounts for every byte. */
    {
        tclient o; int ofd = -1;
        CHECK(open_conn(io, 13, &o, oc1_alpn, &ofd, NULL) == 0);
        int small = 1;
        CHECK(setsockopt(ofd, SOL_SOCKET, SO_SNDBUF, &small, sizeof small) == 0);
        uint64_t total = 0;
        static uint8_t f[64 * 1024];
        for (uint32_t i = 0; i < 2; i++) {
            size_t fl = mk_frame(f, sizeof f, 1000 + i, 40000);
            CHECK(ocd_ioloop_send(io, 13, ofd, f, fl, 0) == 0);
            total += fl;
        }
        CHECK(count_kind(io, OCD_IO_WRITTEN, 13) == 0);           /* held: not written */
        CHECK(unread_bytes(o.fd) > 0 && (uint64_t)unread_bytes(o.fd) < total);   /* some sent, not all */
        int bad = 0;
        for (uint32_t i = 0; i < 2; i++) if (tread_u32(io, &o) != (long)(1000 + i)) { bad = 1; break; }
        CHECK(!bad);
        ocd_io_event *e = take_kind(io, OCD_IO_WRITTEN);
        CHECK(e && e->conn_id == 13 && e->written == total);
        ocd_io_event_free(e);
        tclient_close(&o);
        CHECK(finished(io, 13, ofd));
    }

    /* A command for a connection that is not there is ignored. */
    {
        uint8_t f[64]; size_t fl = mk_frame(f, sizeof f, 1, 0);
        CHECK(ocd_ioloop_send(io, 999, fd, f, fl, 0) == 0);   /* wrong id, live descriptor */
        ocd_ioloop_pause(io, 999, fd, 1);
        /* Then one for the connection that is there. Commands are taken in
         * order, so had the stale send gone out it would be read first, and had
         * the stale pause taken hold this would not arrive at all. */
        fl = mk_frame(f, sizeof f, 7, 0);
        CHECK(ocd_ioloop_send(io, 11, fd, f, fl, 0) == 0);
        CHECK(tread_u32(io, &c) == 7);
    }

    /* close_after: the reply, then the connection is finished and reported. */
    {
        const char *reply = "HTTP/1.1 204 No Content\r\n\r\n";
        CHECK(ocd_ioloop_send(io, 12, hfd, (const uint8_t *)reply, strlen(reply), 1) == 0);
        /* The reply, read to its length: the socket stays open until the loop
         * closes it below. */
        char got[128]; size_t gl = 0, want = strlen(reply);
        while (gl < want) {
            size_t n = 0;
            if (tread(io, &h, got + gl, want - gl, &n) != OCN_TLS_OK || !n) break;
            gl += n;
        }
        got[gl] = 0;
        CHECK(strcmp(got, reply) == 0);
        ocd_io_event *e = take_kind(io, OCD_IO_CLOSED);
        CHECK(e && e->conn_id == 12);
        ocd_io_event_free(e);
        ocd_ioloop_close(io, 12, hfd);
        tclient_close(&h);
    }

    /* The peer closes: reported once; the socket is the loop's to close. */
    {
        tclient_close(&c);
        ocd_io_event *e = take_kind(io, OCD_IO_CLOSED);
        CHECK(e && e->conn_id == 11);
        ocd_io_event_free(e);
        CHECK(fcntl(fd, F_GETFD) != -1);                     /* still open */
        ocd_ioloop_close(io, 11, fd);
        CHECK(count_kind(io, OCD_IO_CLOSED, 11) == 0);      /* once */
        /* The loop's close is done: the descriptor is the kernel's again, so
         * its number cannot be reused under the pool. */
        CHECK(fcntl(fd, F_GETFD) == -1);
    }

    /* HTTP, parsed by the pool (ARCH-32): a POST for the loop's route, sent a
     * few bytes at a time, is reported once, whole, as its parts; the request
     * after it is not read. */
    {
        tclient w; int wfd = -1, whttp = -1;
        CHECK(open_conn(io, 21, &w, http_alpn, &wfd, &whttp) == 0 && whttp == 1);
        const char *req = "POST /webhook/abc HTTP/1.1\r\nHost: x\r\n"
                          "Content-Type: application/json\r\nContent-Length: 13\r\n\r\n{\"text\":\"hi\"}";
        size_t rl = strlen(req);
        int taken = 1, early = 0;
        for (size_t off = 0; off < rl; off += 7) {
            size_t n = rl - off < 7 ? rl - off : 7;
            CHECK(twrite(io, &w, (const uint8_t *)req + off, n) == 0);
            /* Each piece arrives alone, as a slow sender's do: a turn of the
             * pool takes it off its socket before the next is sent, and
             * reports nothing until the last. */
            CHECK(settle(io) == 0);
            taken &= unread_bytes(wfd) == 0;
            if (off + n < rl) {
                ocd_io_event *e = ocd_ioloop_next(io);
                early |= e != NULL;
                ocd_io_event_free(e);
            }
        }
        CHECK(taken && !early);
        ocd_io_event *e = take_kind(io, OCD_IO_HTTP_REQ);
        CHECK(e && e->conn_id == 21 && e->is_json);
        if (e) {
            CHECK(e->method_len == 4 && memcmp(e->data, "POST", 4) == 0);
            CHECK(e->path_len == 12 && memcmp(e->data + 4, "/webhook/abc", 12) == 0);
            CHECK(e->body_len == 13 && memcmp(e->data + 16, "{\"text\":\"hi\"}", 13) == 0);
        }
        ocd_io_event_free(e);
        /* The same request again, while the first is the loop's: the pool takes
         * it off the socket, and it is not a second request. */
        CHECK(twrite(io, &w, (const uint8_t *)req, rl) == 0);
        e = take_kind(io, OCD_IO_HTTP_REQ);
        CHECK(e == NULL);                                    /* one request, one report */
        CHECK(unread_bytes(wfd) == 0);                       /* ...and it was read */
        ocd_io_event_free(e);
        ocd_ioloop_close(io, 21, wfd);
        tclient_close(&w);
    }
    /* A static route is answered by the pool, and the loop hears only that the
     * connection finished. So is every refusal, each with its status: a path
     * nothing names, a known path under the wrong method, a declared body over
     * the route's limit (before the body is sent), a malformed request line, a
     * head that never ends, a chunked body. */
    {
        static char resp[8192];
        const char *r200 = "GET /static?x=1 HTTP/1.1\r\nHost: x\r\n\r\n";
        CHECK(http_exchange(io, 30, r200, strlen(r200), resp, sizeof resp) == 0);
        CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "\r\n\r\nhello") &&
              strstr(resp, "Connection: close\r\n") && strstr(resp, "Content-Length: 5\r\n"));   /* contract: HTTP/1.1 headers */

        const char *r404 = "GET /nope HTTP/1.1\r\n\r\n";
        CHECK(http_exchange(io, 31, r404, strlen(r404), resp, sizeof resp) == 0);
        CHECK(strncmp(resp, "HTTP/1.1 404 ", 13) == 0);

        const char *r405 = "GET /webhook/abc HTTP/1.1\r\n\r\n";
        CHECK(http_exchange(io, 32, r405, strlen(r405), resp, sizeof resp) == 0);
        CHECK(strncmp(resp, "HTTP/1.1 405 ", 13) == 0);

        const char *r413 = "POST /webhook/abc HTTP/1.1\r\nContent-Length: 65\r\n\r\n";
        CHECK(http_exchange(io, 33, r413, strlen(r413), resp, sizeof resp) == 0);
        CHECK(strncmp(resp, "HTTP/1.1 413 ", 13) == 0);

        const char *r400 = "GARBAGE\r\n\r\n";
        CHECK(http_exchange(io, 34, r400, strlen(r400), resp, sizeof resp) == 0);
        CHECK(strncmp(resp, "HTTP/1.1 400 ", 13) == 0);

        static char big[OCD_HTTP_MAX_HEAD + 64];
        int hl = snprintf(big, sizeof big, "GET /static HTTP/1.1\r\nX-Pad: ");
        memset(big + hl, 'x', sizeof big - (size_t)hl);
        CHECK(http_exchange(io, 35, big, sizeof big, resp, sizeof resp) == 0);
        CHECK(strncmp(resp, "HTTP/1.1 400 ", 13) == 0);

        const char *rte = "POST /webhook/abc HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nhi\r\n0\r\n\r\n";
        CHECK(http_exchange(io, 36, rte, strlen(rte), resp, sizeof resp) == 0);
        CHECK(strncmp(resp, "HTTP/1.1 400 ", 13) == 0);

        /* One request per connection: the second, sent with the first, gets
         * nothing. */
        const char *two = "GET /static HTTP/1.1\r\n\r\nGET /static HTTP/1.1\r\n\r\n";
        CHECK(http_exchange(io, 37, two, strlen(two), resp, sizeof resp) == 0);
        CHECK(count_of(resp, "HTTP/1.1 ") == 1);
    }
    /* A request that does not arrive whole by its deadline on the held clock is
     * answered 408, and one that never starts is too: neither holds its
     * connection. The pool looks for them a sweep's period (250 ms) apart, so
     * one is answered by the first sweep at or after its deadline: not a
     * millisecond before the deadline, and by a sweep's period after it. */
    {
        static char resp[4096];
        ocd_ioloop_set_http_timeout_ms(300);              /* the timeout set, not the default */
        tclient w; int wfd = -1, whttp = -1;
        CHECK(open_conn(io, 40, &w, http_alpn, &wfd, &whttp) == 0);
        CHECK(twrite(io, &w, (const uint8_t *)"GET /sta", 8) == 0);
        ocs_clock_advance(299);
        CHECK(count_kind(io, OCD_IO_CLOSED, 40) == 0);
        ocs_clock_advance(250);
        CHECK(finished(io, 40, wfd));
        tread_all(io, &w, resp, sizeof resp);
        CHECK(strncmp(resp, "HTTP/1.1 408 ", 13) == 0);
        tclient_close(&w);

        int cfd = -1, sfd = -1;
        CHECK(plain_open(io, 41, &cfd, &sfd) == 0);       /* sends nothing */
        ocs_clock_advance(299);
        CHECK(count_kind(io, OCD_IO_CLOSED, 41) == 0);
        ocs_clock_advance(250);
        CHECK(finished(io, 41, sfd));
        CHECK(settle(io) == 0);
        plain_read_all(cfd, resp, sizeof resp);
        CHECK(strncmp(resp, "HTTP/1.1 408 ", 13) == 0);
        close(cfd);

        /* Unset, the timeout is the default. */
        ocd_ioloop_set_http_timeout_ms(0);
        CHECK(plain_open(io, 42, &cfd, &sfd) == 0);
        ocs_clock_advance(OCD_HTTP_REQUEST_TIMEOUT_MS - 1);
        CHECK(count_kind(io, OCD_IO_CLOSED, 42) == 0);
        ocs_clock_advance(250);
        CHECK(finished(io, 42, sfd));
        CHECK(settle(io) == 0);
        plain_read_all(cfd, resp, sizeof resp);
        CHECK(strncmp(resp, "HTTP/1.1 408 ", 13) == 0);
        close(cfd);
    }
    /* Plaintext, as the health port is: OPENED at once as HTTP, served its own
     * site -- its route, and its fallback for any other path -- and the TLS
     * site's routes are not its. */
    {
        static char resp[4096];
        int cfd = -1, sfd = -1;
        CHECK(plain_open(io, 50, &cfd, &sfd) == 0);
        const char *hz = "GET /healthz HTTP/1.1\r\nHost: x\r\n\r\n";
        CHECK(send(cfd, hz, strlen(hz), 0) == (ssize_t)strlen(hz));
        CHECK(finished(io, 50, sfd));
        CHECK(settle(io) == 0);
        plain_read_all(cfd, resp, sizeof resp);
        CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "\r\n\r\nOK"));
        close(cfd);

        CHECK(plain_open(io, 51, &cfd, &sfd) == 0);
        const char *st = "GET /static HTTP/1.1\r\n\r\n";
        CHECK(send(cfd, st, strlen(st), 0) == (ssize_t)strlen(st));
        CHECK(finished(io, 51, sfd));
        CHECK(settle(io) == 0);
        plain_read_all(cfd, resp, sizeof resp);
        CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "<p>here</p>"));
        close(cfd);
    }

    ocd_ioloop_stop(io);
    ocn_tls_server_free(&srv);
    ocs_clock_release();
}

/* The read budget (ARCH-22): with more than a budget's worth of frames waiting
 * on one connection's socket, one turn of the pool reads a budget's worth (and
 * the chunk it was reading), and the rest waits for the turns after it, which
 * read it all. Written while the pool is not stepped, as a fast sender's bytes
 * pile up between turns. */
static void test_ioloop_read_budget(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    ocn_tls_server srv;
    CHECK(ocn_tls_server_init(&srv, g_cert, g_key) == 0);
    ocd_ioloop *io = ocd_ioloop_start(0, &srv, NULL, &T_SITE, &P_SITE);
    CHECK(io != NULL);
    if (!io) { ocn_tls_server_free(&srv); ocs_clock_release(); return; }
    tclient c; int fd = -1;
    CHECK(open_conn(io, 61, &c, oc1_alpn, &fd, NULL) == 0);
    int big = 1 << 22;   /* as much as the socket will hold: more than a budget */
    (void)setsockopt(c.fd, SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
    static uint8_t burst[2u << 20];
    uint8_t one[1100];
    size_t ol = mk_frame(one, sizeof one, 7, 1000), n = sizeof burst / ol, total = n * ol, sent = 0;
    for (size_t i = 0; i < n; i++) memcpy(burst + i * ol, one, ol);
    for (;;) {   /* written until the socket holds no more */
        size_t k = 0;
        if (sent == total || ocn_tls_write(&c.conn, burst + sent, total - sent, &k) != OCN_TLS_OK) break;
        sent += k;
    }
    CHECK(unread_bytes(fd) > (int)(256u * 1024u + OCW_READ_CHUNK));   /* more than a turn may take */
    ocd_netloop_stats_reset();
    CHECK(ocd_ioloop_step(io) > 0);
    ocd_netloop_stats st;
    ocd_netloop_stats_get(&st);
    CHECK(st.turn_read_max > 0 && st.turn_read_max <= 256u * 1024u + OCW_READ_CHUNK);   /* OC_READ_BUDGET + a chunk */
    CHECK(unread_bytes(fd) > 0);                                  /* the rest, for the next turn */
    /* The rest, written and read: every frame, and no turn over the budget. */
    CHECK(twrite(io, &c, burst + sent, total - sent) == 0 && settle(io) == 0);
    size_t frames = 0;
    for (ocd_io_event *e; (e = ocd_ioloop_next(io)) != NULL; ocd_io_event_free(e))
        if (e->kind == OCD_IO_FRAME && e->conn_id == 61) frames++;
    CHECK(frames == n);
    ocd_netloop_stats_get(&st);
    CHECK(st.bytes_read >= total);
    CHECK(st.turn_read_max <= 256u * 1024u + OCW_READ_CHUNK);
    ocd_ioloop_close(io, 61, fd);
    tclient_close(&c);
    ocd_ioloop_stop(io);
    ocn_tls_server_free(&srv);
    ocs_clock_release();
}

/* A streamed route (OCD_HTTP_STREAM, the HTTP API's uploads): the request is
 * reported as soon as its head is whole, with its body's declared length and
 * none of the body; the body follows in BODY events, in order, exactly to its
 * declared end and no further; while the loop pauses the connection nothing
 * is read and no deadline runs; a sender gone quiet past the timeout while it
 * is read is finished. */
static const ocd_http_route S_ROUTES[] = {
    { "POST", "/up/", 1, OCD_HTTP_STREAM, 1u << 20, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
};
static const ocd_http_site S_SITE = { S_ROUTES, 1, NULL };

/* The BODY bytes waiting for `id`, appended to `got` (cap `cap`); how many events. */
static int take_body(ocd_ioloop *io, uint64_t id, uint8_t *got, size_t *glen, size_t cap) {
    int n = 0;
    if (settle(io) != 0) return -1;
    for (ocd_io_event *e; (e = ocd_ioloop_next(io)) != NULL; ocd_io_event_free(e)) {
        if (e->kind != OCD_IO_BODY || e->conn_id != id) continue;
        if (*glen + e->len <= cap) memcpy(got + *glen, e->data, e->len);
        *glen += e->len;
        n++;
    }
    return n;
}

static void test_ioloop_stream(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    ocn_tls_server srv;
    CHECK(ocn_tls_server_init(&srv, g_cert, g_key) == 0);
    ocd_ioloop *io = ocd_ioloop_start(0, &srv, NULL, &T_SITE, &S_SITE);
    CHECK(io != NULL);
    if (!io) { ocn_tls_server_free(&srv); ocs_clock_release(); return; }
    ocd_ioloop_set_http_timeout_ms(300);
    static uint8_t body[10000], got[10100];
    for (size_t i = 0; i < sizeof body; i++) body[i] = (uint8_t)(i * 7 + 3);
    int cfd = -1, sfd = -1;
    CHECK(plain_open(io, 71, &cfd, &sfd) == 0);
    char head[160];
    int hl = snprintf(head, sizeof head, "POST /up/t1 HTTP/1.1\r\nHost: h\r\nContent-Length: %zu\r\n\r\n", sizeof body);
    static uint8_t first[300];
    memcpy(first, head, (size_t)hl);
    memcpy(first + hl, body, 100);
    CHECK(send(cfd, first, (size_t)hl + 100, 0) == hl + 100);
    ocd_io_event *e = take_kind(io, OCD_IO_HTTP_REQ);
    CHECK(e && e->conn_id == 71 && e->stream_len == sizeof body && e->body_len == 0);
    CHECK(e && e->path_len == 6 && memcmp(e->data + e->method_len, "/up/t1", 6) == 0);
    ocd_io_event_free(e);
    /* What came with the head follows it. */
    size_t glen = 0;
    CHECK(take_body(io, 71, got, &glen, sizeof got) == 1 && glen == 100);

    /* Paused: nothing is read, and the quiet does not end it. */
    ocd_ioloop_pause(io, 71, sfd, 1);
    CHECK(settle(io) == 0);
    CHECK(send(cfd, body + 100, 5000, 0) == 5000);
    CHECK(take_body(io, 71, got, &glen, sizeof got) == 0);
    ocs_clock_advance(1000);
    CHECK(count_kind(io, OCD_IO_CLOSED, 71) == 0);
    /* Resumed: what waited is read, in order. */
    ocd_ioloop_pause(io, 71, sfd, 0);
    CHECK(take_body(io, 71, got, &glen, sizeof got) > 0 && glen == 5100);
    /* The rest and more: the body to its end, and nothing past it. */
    static uint8_t tail[5000];
    memcpy(tail, body + 5100, 4900);
    memset(tail + 4900, 'x', 100);
    CHECK(send(cfd, tail, sizeof tail, 0) == (ssize_t)sizeof tail);
    CHECK(take_body(io, 71, got, &glen, sizeof got) > 0 && glen == sizeof body);
    CHECK(memcmp(got, body, sizeof body) == 0);
    ocd_ioloop_close(io, 71, sfd);
    close(cfd);

    /* A sender gone quiet mid-body, while it is read: finished. */
    CHECK(plain_open(io, 72, &cfd, &sfd) == 0);
    CHECK(send(cfd, head, (size_t)hl, 0) == hl && send(cfd, body, 10, 0) == 10);
    CHECK(count_kind(io, OCD_IO_HTTP_REQ, 72) == 1);
    ocs_clock_advance(299);
    CHECK(count_kind(io, OCD_IO_CLOSED, 72) == 0);
    ocs_clock_advance(250);
    CHECK(finished(io, 72, sfd));
    close(cfd);

    ocd_ioloop_set_http_timeout_ms(0);
    ocd_ioloop_stop(io);
    ocn_tls_server_free(&srv);
    ocs_clock_release();
}

/* What a plaintext peer has been sent so far, without waiting: its length. */
static size_t plain_take(int fd, uint8_t *buf, size_t cap) {
    size_t got = 0;
    while (got < cap) {
        ssize_t r = recv(fd, buf + got, cap - got, MSG_DONTWAIT);
        if (r <= 0) break;
        got += (size_t)r;
    }
    return got;
}

/* The browser client's way onto the wire: a WebSocket route on the plaintext
 * site. */
static const ocd_http_route W_ROUTES[] = {
    { "GET", "/ws", 0, OCD_HTTP_WS, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
};
static const ocd_http_site W_SITE = { W_ROUTES, 1, NULL };

/* The WebSocket transport (ioloop.c, the browser client's): the upgrade on /ws
 * is answered 101 with the key's accept value and the offered subprotocol
 * echoed, and the loop hears OPENED again, as a protocol peer; a masked binary
 * frame carrying HELLO reaches the loop as that frame; what the loop sends --
 * WELCOME and AUTH_CHALLENGE -- comes back unmasked in binary frames, each in a
 * frame of its own; a ping is answered with a pong; a frame that is not masked
 * ends the connection, and the loop hears that it finished. */
static void test_ioloop_websocket(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    ocn_tls_server srv;
    CHECK(ocn_tls_server_init(&srv, g_cert, g_key) == 0);
    ocd_ioloop *io = ocd_ioloop_start(0, &srv, NULL, &T_SITE, &W_SITE);
    CHECK(io != NULL);
    if (!io) { ocn_tls_server_free(&srv); ocs_clock_release(); return; }
    int ws = -1, sfd = -1;
    CHECK(plain_open(io, 71, &ws, &sfd) == 0);
    const char *up = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n"
                     "Sec-WebSocket-Protocol: binary, base64\r\n\r\n";
    CHECK(send(ws, up, strlen(up), 0) == (ssize_t)strlen(up));
    ocd_io_event *e = take_kind(io, OCD_IO_OPENED);
    CHECK(e && e->conn_id == 71 && e->http == 0);   /* a protocol peer now */
    ocd_io_event_free(e);
    static uint8_t rb[65536];
    size_t got = plain_take(ws, rb, sizeof rb - 1);
    rb[got] = 0;
    const char *head_end = strstr((char *)rb, "\r\n\r\n");
    CHECK(head_end != NULL && (size_t)(head_end + 4 - (char *)rb) == got);   /* the head, and nothing after */
    CHECK(strncmp((char *)rb, "HTTP/1.1 101 ", 13) == 0);
    CHECK(strstr((char *)rb, "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n") != NULL);   /* contract: HTTP */
    CHECK(strstr((char *)rb, "Sec-WebSocket-Protocol: binary\r\n") != NULL);   /* contract: HTTP */
    /* HELLO, masked, as a client must send it: the loop is handed the frame. */
    uint8_t hb[128]; ocw_wbuf hw; ocw_wbuf_init(&hw, hb, sizeof hb);
    ocw_hello h = { OCW_PROTOCOL_VERSION, OCW_PROTOCOL_VERSION, ocw_slice_str("itest-ws") };
    CHECK(ocw_encode_hello(&hw, &h) == OCW_OK);
    uint8_t fr[160]; size_t fl = 0;
    fr[fl++] = 0x82; fr[fl++] = (uint8_t)(0x80 | hw.len);
    uint8_t mask[4] = { 0x12, 0x34, 0x56, 0x78 };
    memcpy(fr + fl, mask, 4); fl += 4;
    for (size_t i = 0; i < hw.len; i++) fr[fl++] = hb[i] ^ mask[i & 3];
    CHECK(send(ws, fr, fl, 0) == (ssize_t)fl);
    e = take_kind(io, OCD_IO_FRAME);
    CHECK(e && e->conn_id == 71 && e->len == hw.len && memcmp(e->data, hb, hw.len) == 0);
    ocd_io_event_free(e);
    /* The loop's answer, WELCOME then AUTH_CHALLENGE, sent as two writes. */
    uint8_t wb[256], cb[512];
    ocw_wbuf w1, w2;
    ocw_wbuf_init(&w1, wb, sizeof wb);
    ocw_wbuf_init(&w2, cb, sizeof cb);
    ocw_welcome wel = { OCW_PROTOCOL_VERSION, 1 };
    ocw_auth_challenge ach;
    memset(&ach, 0, sizeof ach);
    CHECK(ocw_encode_welcome(&w1, &wel) == OCW_OK && ocw_encode_auth_challenge(&w2, OCW_PROTOCOL_VERSION, &ach) == OCW_OK);
    CHECK(ocd_ioloop_send(io, 71, sfd, wb, w1.len, 0) == 0 && ocd_ioloop_send(io, 71, sfd, cb, w2.len, 0) == 0);
    CHECK(settle(io) == 0);
    got = plain_take(ws, rb, sizeof rb);
    /* Each in a binary frame of its own, unmasked; the protocol frames read
     * out of the payloads as one stream, as a client's frame buffer reads them. */
    static uint8_t stream[65536];
    size_t slen = 0, at = 0;
    int wsframes = 0, masked = 0, binary = 1;
    while (got - at >= 2) {
        uint8_t b0 = rb[at], b1 = rb[at + 1];
        size_t hl = 2, plen = b1 & 0x7f;
        if (b1 & 0x80) masked = 1;
        if (plen == 126) { if (got - at < 4) break; plen = ((size_t)rb[at + 2] << 8) | rb[at + 3]; hl = 4; }
        if (got - at < hl + plen) break;
        if ((b0 & 0x0f) != 0x2) binary = 0;
        if (slen + plen <= sizeof stream) { memcpy(stream + slen, rb + at + hl, plen); slen += plen; }
        at += hl + plen;
        wsframes++;
    }
    CHECK(!masked);                                   /* server frames are unmasked */
    CHECK(binary && wsframes == 2 && at == got);
    uint16_t types[2] = { 0, 0 };
    int seen = 0;
    for (size_t sat = 0; slen - sat >= OCW_HEADER_SIZE; ) {
        size_t flen = ((size_t)stream[sat] << 24) | ((size_t)stream[sat + 1] << 16) |
                      ((size_t)stream[sat + 2] << 8) | stream[sat + 3];
        if (slen - sat < 4 + flen) break;          /* length counts version, type and payload */
        if (seen < 2) types[seen] = (uint16_t)((stream[sat + 6] << 8) | stream[sat + 7]);
        seen++;
        sat += 4 + flen;
    }
    CHECK(seen == 2);
    CHECK(types[0] == OCW_MSG_WELCOME);
    CHECK(types[1] == OCW_MSG_AUTH_CHALLENGE);
    /* A ping with a payload comes back as a pong with the same payload. */
    uint8_t ping[16] = { 0x89, 0x84, 1, 2, 3, 4 };
    const uint8_t pp[4] = { 'p', 'i', 'n', 'g' };
    for (int i = 0; i < 4; i++) ping[6 + i] = pp[i] ^ ping[2 + (i & 3)];
    CHECK(send(ws, ping, 10, 0) == 10);
    CHECK(settle(io) == 0);
    uint8_t pong[8];
    size_t pg = plain_take(ws, pong, sizeof pong);
    CHECK(pg == 6 && pong[0] == 0x8A && pong[1] == 4 && memcmp(pong + 2, "ping", 4) == 0);
    /* An unmasked frame is not a browser's: the connection ends, and once the
     * loop closes it the peer reads its end. */
    uint8_t bad[4] = { 0x82, 0x02, 0, 0 };
    CHECK(send(ws, bad, 4, 0) == 4);
    CHECK(finished(io, 71, sfd));                     /* the close, reported to the loop */
    CHECK(settle(io) == 0);
    plain_take(ws, rb, sizeof rb);                    /* anything still queued is read past */
    CHECK(recv(ws, rb, sizeof rb, MSG_DONTWAIT) == 0);
    close(ws);
    ocd_ioloop_stop(io);
    ocn_tls_server_free(&srv);
    ocs_clock_release();
}

/* The web widget's WebSocket (WEB-WIDGET.md): refused 403 from a site not
 * allowed; from one allowed, OPENED as the widget's, carrying the site; a text
 * message reaches the loop whole; what the loop sends goes out as a text
 * frame; a binary frame ends it. */
static const ocd_http_route WT_ROUTES[] = {
    { "GET", "/widget/v1/ws", 0, OCD_HTTP_WS_TEXT, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
};
static const ocd_http_site WT_SITE = { WT_ROUTES, 1, NULL };

static void test_ioloop_widget_ws(void) {
    setenv("OPENCHIME_WIDGET_ORIGINS", "https://shop.test", 1);
    char cfgerr[128];
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    ocn_tls_server srv;
    CHECK(ocn_tls_server_init(&srv, g_cert, g_key) == 0);
    ocd_ioloop *io = ocd_ioloop_start(0, &srv, NULL, &T_SITE, &WT_SITE);
    CHECK(io != NULL);
    if (io) {
        static const char UP[] = "GET /widget/v1/ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                 "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\nOrigin: %s\r\n\r\n";
        char up[400];
        static uint8_t rb[4096];
        int ws = -1, sfd = -1;
        CHECK(plain_open(io, 81, &ws, &sfd) == 0);
        int n = snprintf(up, sizeof up, UP, "https://evil.test");
        CHECK(send(ws, up, (size_t)n, 0) == n && settle(io) == 0);
        size_t got = plain_take(ws, rb, sizeof rb - 1);
        rb[got] = 0;
        CHECK(strncmp((char *)rb, "HTTP/1.1 403 ", 13) == 0);
        close(ws);
        CHECK(plain_open(io, 82, &ws, &sfd) == 0);
        n = snprintf(up, sizeof up, UP, "https://shop.test");
        CHECK(send(ws, up, (size_t)n, 0) == n);
        ocd_io_event *e = take_kind(io, OCD_IO_OPENED);
        CHECK(e && e->conn_id == 82 && e->http == 2 && e->len == 17 && memcmp(e->data, "https://shop.test", 17) == 0);
        ocd_io_event_free(e);
        got = plain_take(ws, rb, sizeof rb - 1);
        rb[got] = 0;
        CHECK(strncmp((char *)rb, "HTTP/1.1 101 ", 13) == 0);
        /* A masked text message reaches the loop whole. */
        static const char MSG[] = "{\"type\":\"typing\"}";
        uint8_t fr[64]; size_t fl = 0;
        fr[fl++] = 0x81; fr[fl++] = (uint8_t)(0x80 | (sizeof MSG - 1));
        uint8_t mask[4] = { 9, 8, 7, 6 };
        memcpy(fr + fl, mask, 4); fl += 4;
        for (size_t i = 0; i < sizeof MSG - 1; i++) fr[fl++] = (uint8_t)MSG[i] ^ mask[i & 3];
        CHECK(send(ws, fr, fl, 0) == (ssize_t)fl);
        e = take_kind(io, OCD_IO_FRAME);
        CHECK(e && e->conn_id == 82 && e->len == sizeof MSG - 1 && memcmp(e->data, MSG, sizeof MSG - 1) == 0);
        ocd_io_event_free(e);
        /* The loop's answer goes out as one unmasked text frame. */
        static const char OUT[] = "{\"type\":\"ready\",\"visitor\":7}\n";
        CHECK(ocd_ioloop_send(io, 82, sfd, (const uint8_t *)OUT, sizeof OUT - 1, 0) == 0 && settle(io) == 0);
        got = plain_take(ws, rb, sizeof rb);
        CHECK(got == 2 + sizeof OUT - 1 && rb[0] == 0x81 && rb[1] == sizeof OUT - 1 && memcmp(rb + 2, OUT, sizeof OUT - 1) == 0);
        /* A binary frame is not the widget's: the connection ends. */
        uint8_t bin[8] = { 0x82, 0x82, 1, 2, 3, 4, 0, 0 };
        CHECK(send(ws, bin, 8, 0) == 8);
        CHECK(finished(io, 82, sfd));
        close(ws);
        ocd_ioloop_stop(io);
    }
    ocn_tls_server_free(&srv);
    ocs_clock_release();
    unsetenv("OPENCHIME_WIDGET_ORIGINS");
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
}

/* An app's Socket Mode connection (appsocket.h): from anywhere, no Origin
 * needed; OPENED as an app's, carrying the path with its ticket; a text
 * message reaches the loop whole, one over the cap ends it; the loop's
 * answers go out as text frames. */
static const ocd_http_route AS_ROUTES[] = {
    { "GET", OCD_APPSOCK_PATH, 0, OCD_HTTP_WS_APP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
};
static const ocd_http_site AS_SITE = { AS_ROUTES, 1, NULL };

static void test_ioloop_app_ws(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    ocn_tls_server srv;
    CHECK(ocn_tls_server_init(&srv, g_cert, g_key) == 0);
    ocd_ioloop *io = ocd_ioloop_start(0, &srv, NULL, &T_SITE, &AS_SITE);
    CHECK(io != NULL);
    if (io) {
        static const char UP[] = "GET /apps/socket?ticket=abc HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                 "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
        static uint8_t rb[4096];
        int ws = -1, sfd = -1;
        CHECK(plain_open(io, 83, &ws, &sfd) == 0);
        CHECK(send(ws, UP, sizeof UP - 1, 0) == (ssize_t)(sizeof UP - 1));
        ocd_io_event *e = take_kind(io, OCD_IO_OPENED);
        CHECK(e && e->conn_id == 83 && e->http == 3 && e->len == 23 && memcmp(e->data, "/apps/socket?ticket=abc", 23) == 0);
        ocd_io_event_free(e);
        size_t got = plain_take(ws, rb, sizeof rb - 1);
        rb[got] = 0;
        CHECK(strncmp((char *)rb, "HTTP/1.1 101 ", 13) == 0);
        /* An acknowledgement, masked, reaches the loop whole. */
        static const char MSG[] = "{\"envelope_id\":\"e1\"}";
        uint8_t fr[64]; size_t fl = 0;
        fr[fl++] = 0x81; fr[fl++] = (uint8_t)(0x80 | (sizeof MSG - 1));
        uint8_t mask[4] = { 9, 8, 7, 6 };
        memcpy(fr + fl, mask, 4); fl += 4;
        for (size_t i = 0; i < sizeof MSG - 1; i++) fr[fl++] = (uint8_t)MSG[i] ^ mask[i & 3];
        CHECK(send(ws, fr, fl, 0) == (ssize_t)fl);
        e = take_kind(io, OCD_IO_FRAME);
        CHECK(e && e->conn_id == 83 && e->len == sizeof MSG - 1 && memcmp(e->data, MSG, sizeof MSG - 1) == 0);
        ocd_io_event_free(e);
        /* hello goes out as one text frame. */
        static const char OUT[] = "{\"type\":\"hello\"}\n";
        CHECK(ocd_ioloop_send(io, 83, sfd, (const uint8_t *)OUT, sizeof OUT - 1, 0) == 0 && settle(io) == 0);
        got = plain_take(ws, rb, sizeof rb);
        CHECK(got == 2 + sizeof OUT - 1 && rb[0] == 0x81 && rb[1] == sizeof OUT - 1 && memcmp(rb + 2, OUT, sizeof OUT - 1) == 0);
        /* A message over the cap ends it. */
        uint8_t big[14] = { 0x81, 0xFF, 0, 0, 0, 0, 0, 0x01, 0x00, 0x01, 1, 2, 3, 4 };   /* 65537 bytes, masked */
        CHECK(send(ws, big, sizeof big, 0) == (ssize_t)sizeof big);
        static uint8_t pad[OCD_APPSOCK_MSG_MAX + 1];
        CHECK(send(ws, pad, sizeof pad, 0) > 0);
        CHECK(finished(io, 83, sfd));
        close(ws);
        ocd_ioloop_stop(io);
    }
    ocn_tls_server_free(&srv);
    ocs_clock_release();
}

int run_ioloop_tests(void) {
    printf("test_ioloop: the I/O threads' work, stepped -- the negotiated protocol, frames in order both ways, "
           "pause, written reports, close_after, a peer's close, stale commands, HTTP and its deadlines, "
           "the read budget, WebSocket\n");
    if (oc_test_mkdtemp("ioloop", g_dir, sizeof g_dir) != 0 ||
        testpki_save(g_dir, "cert.pem", testpki_self_cert(), g_cert, sizeof g_cert) != 0 ||
        testpki_save(g_dir, "key.pem", testpki_self_key(), g_key, sizeof g_key) != 0) {
        printf("  FAIL ioloop: the committed certificate could not be written\n");
        return ++failures;
    }
    test_ioloop_all();
    test_ioloop_read_budget();
    test_ioloop_stream();
    test_ioloop_websocket();
    test_ioloop_widget_ws();
    test_ioloop_app_ws();
    oc_test_rmtree(g_dir);
    return failures;
}
