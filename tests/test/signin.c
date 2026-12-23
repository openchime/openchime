/* The client's half of a browser sign-in (libs/ocapp/src/oca/signin.native.c): verifier and
 * challenge, the loopback listener's request handler fed requests directly
 * (oca_loopback_handle) and its waits stood in for (oca_loopback_set_waiter)
 * on the held clock, query reading, and the tunnel to a daemon stepped on this
 * thread. */

#include "check.h"
#include "oca/signin.h"
#include "ocd/jwt.h"     /* the daemon's own check of the pair */
#include "ocn/tls.h"               /* a stub daemon for the tunnel */
#include "ocs/clock.h"
#include "ocw/protocol.h"
#include "testenv.h"
#include "testpki.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* One HTTP request to 127.0.0.1:<port>; the status line comes back in `status`. */
static void http_get(int port, const char *request, char *status, size_t cap) {
    status[0] = '\0';
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)port);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0) {
        ssize_t w = write(fd, request, strlen(request)); (void)w;
        char buf[512];
        ssize_t n = read(fd, buf, sizeof buf - 1);
        if (n > 0) {
            buf[n] = '\0';
            char *eol = strstr(buf, "\r\n");
            if (eol) *eol = '\0';
            /* The status line only, cut to fit: the caller compares its start. */
            size_t len = strlen(buf);
            if (len >= cap) len = cap - 1;
            memcpy(status, buf, len);
            status[len] = '\0';
        }
    }
    close(fd);
}

/* Everything `fd` gives until its peer closes, into `out`. */
static void read_to_close(int fd, char *out, size_t cap) {
    size_t got = 0;
    for (ssize_t r; got < cap - 1 && (r = read(fd, out + got, cap - 1 - got)) > 0; ) got += (size_t)r;
    out[got] = '\0';
}

/* A browser's request, handed to the listener's handler on one end of a socket
 * pair with the request already written. The handler's result; the browser's
 * end, from which the answer is read, in *bfd. */
static int handle(oca_loopback *lb, const char *request, char *query, size_t qcap, int *bfd) {
    int sp[2];
    *bfd = -1;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) != 0) return -2;
    if (write(sp[0], request, strlen(request)) != (ssize_t)strlen(request)) { close(sp[0]); close(sp[1]); return -2; }
    *bfd = sp[0];
    return oca_loopback_handle(lb, sp[1], query, qcap);
}

/* As handle, for a request whose whole answer is wanted, into `out`. */
static int handle_read(oca_loopback *lb, const char *request, char *out, size_t cap) {
    int bfd;
    int rc = handle(lb, request, NULL, 0, &bfd);
    out[0] = '\0';
    if (bfd >= 0) { read_to_close(bfd, out, cap); close(bfd); }
    return rc;
}

/* Whether `fd` is a listening socket: the listener's wait, rather than a read
 * of a browser connection's request. */
static int is_listener(int fd) {
    int on = 0;
    socklen_t len = sizeof on;
    return getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &on, &len) == 0 && on;
}

/* --- the stub daemon the tunnel dials -------------------------------------------- */

/* On TLS over the committed self-signed certificate, stepped from the waiter:
 * it takes one connection at a time, reads its request whole, and answers it
 * 303 to one of its own paths, with the request's head echoed back as the
 * body -- what the tunnel sent -- once `slow_ms` have passed on the held clock
 * since the request was whole (a busy daemon deriving a hash). */
static struct {
    ocn_tls_server srv;
    int            lfd, port;
    int            fd;            /* the connection being served, or -1 */
    int            phase;         /* 0 handshake, 1 reading, 2 answering */
    ocn_tls_conn   conn;
    char           req[8192];
    size_t         got;
    uint64_t       whole_at;
    uint64_t       slow_ms;
} g_d;

static void stub_drop(void) {
    if (g_d.fd < 0) return;
    ocn_tls_conn_free(&g_d.conn);
    close(g_d.fd);
    g_d.fd = -1;
}

/* One step of the stub. 1 if it did something. */
static int stub_step(void) {
    if (g_d.fd < 0) {
        int fd = accept(g_d.lfd, NULL, NULL);
        if (fd < 0) return 0;
        int fl = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        if (ocn_tls_conn_init(&g_d.conn, &g_d.srv.conf, fd) != 0) { close(fd); return 1; }
        g_d.fd = fd; g_d.phase = 0; g_d.got = 0; g_d.req[0] = '\0';
        return 1;
    }
    if (g_d.phase == 0) {
        ocn_tls_status st = ocn_tls_handshake(&g_d.conn);
        if (st == OCN_TLS_OK) { g_d.phase = 1; return 1; }
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) {
            char b;
            return recv(g_d.fd, &b, 1, MSG_PEEK) > 0 ? 1 : 0;   /* more to take in: it moved */
        }
        stub_drop();
        return 1;
    }
    if (g_d.phase == 1) {
        size_t n = 0;
        ocn_tls_status st = ocn_tls_read(&g_d.conn, g_d.req + g_d.got, sizeof g_d.req - 1 - g_d.got, &n);
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) return 0;
        if (st != OCN_TLS_OK || !n) { stub_drop(); return 1; }   /* the tunnel hung up */
        g_d.got += n; g_d.req[g_d.got] = '\0';
        char *hend = strstr(g_d.req, "\r\n\r\n");
        if (hend) {
            const char *cl = strstr(g_d.req, "Content-Length: ");
            size_t want = (size_t)(hend + 4 - g_d.req) + (cl && cl < hend ? (size_t)atoi(cl + 16) : 0);
            if (g_d.got >= want) { g_d.phase = 2; g_d.whole_at = ocs_clock_mono_ms(); }
        }
        return 1;
    }
    /* Answering: once the daemon's time is up, the answer and the close. Until
     * then, a hang-up from the tunnel is seen. */
    if (ocs_clock_mono_ms() < g_d.whole_at + g_d.slow_ms) {
        char b;
        ssize_t r = recv(g_d.fd, &b, 1, MSG_PEEK);
        if (r == 0) { stub_drop(); return 1; }
        return 0;
    }
    char resp[9000];
    int n = snprintf(resp, sizeof resp, "HTTP/1.1 303 See Other\r\nLocation: /signup?x=1\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", strlen(g_d.req), g_d.req);
    size_t off = 0, w = 0;
    while (off < (size_t)n && ocn_tls_write(&g_d.conn, resp + off, (size_t)n - off, &w) == OCN_TLS_OK) off += w;
    stub_drop();
    return 1;
}

/* Time passing, for the tunnel: the stub does what it can; when it can do
 * nothing more, a tenth of a second goes by on the held clock. */
static void tunnel_waiter(void *ctx, int fd, int ms) {
    (void)ctx; (void)fd;
    int moved = 0;
    while (stub_step()) moved = 1;
    if (!moved) ocs_clock_advance((uint64_t)(ms < 100 ? ms : 100));
}

/* A tunnelled request, handed to the listener as a browser's; the stub left at
 * rest after it. */
static void tunnel_req(oca_loopback *lb, const char *request, char *out, size_t cap) {
    CHECK(handle_read(lb, request, out, cap) == 0);
    while (stub_step()) { }
}

/* The tunnel: it carries the sign-in pages, and nothing else, to the one
 * certificate it was given, as the daemon's origin -- rewriting Host, Origin
 * (for its own page's post only) and a Location on the daemon's pages. */
static void test_tunnel(void) {
    char dir[256], cert[300], key[300];
    CHECK(oc_test_mkdtemp("signin", dir, sizeof dir) == 0);
    CHECK(testpki_save(dir, "cert.pem", testpki_self_cert(), cert, sizeof cert) == 0);
    CHECK(testpki_save(dir, "key.pem", testpki_self_key(), key, sizeof key) == 0);
    memset(&g_d, 0, sizeof g_d);
    g_d.fd = -1;
    CHECK(ocn_tls_server_init(&g_d.srv, cert, key) == 0);
    oca_tunnel_target t;
    memset(&t, 0, sizeof t);
    CHECK(ocn_tls_server_fingerprint(&g_d.srv, t.fp) == 0);
    g_d.lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof a;
    CHECK(bind(g_d.lfd, (struct sockaddr *)&a, sizeof a) == 0 && listen(g_d.lfd, 8) == 0 &&
          getsockname(g_d.lfd, (struct sockaddr *)&a, &al) == 0);
    int fl = fcntl(g_d.lfd, F_GETFL, 0);
    fcntl(g_d.lfd, F_SETFL, fl | O_NONBLOCK);
    g_d.port = ntohs(a.sin_port);
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    oca_loopback_set_waiter(tunnel_waiter, NULL);

    snprintf(t.host, sizeof t.host, "127.0.0.1");
    t.port = g_d.port;
    snprintf(t.authority, sizeof t.authority, "d.test:%d", g_d.port);

    for (int round = 0; round < 2; round++) {
        /* Round 1: a target whose certificate is not the accepted one. */
        oca_tunnel_target tt = t;
        if (round == 1) tt.fp[0] ^= 0xff;
        oca_loopback *lb = oca_loopback_open(NULL, 0);
        CHECK(lb != NULL);
        if (!lb) break;
        oca_loopback_set_tunnel(lb, &tt);
        char base[128];
        CHECK(oca_loopback_tunnel_base(lb, base, sizeof base) == 0 && strncmp(base, "http://127.0.0.1:", 17) == 0);
        int lport = atoi(base + 17);
        const char *tp = strchr(base + 17, '/');
        char req[1024], out[16384];
        if (round == 0) {
            snprintf(req, sizeof req, "GET %s/signin?q=1 HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n\r\n", tp, lport);
            tunnel_req(lb, req, out, sizeof out);
            CHECK(strstr(out, "HTTP/1.1 303") == out);
            char want[160];
            snprintf(want, sizeof want, "\r\nLocation: %s/signup?x=1\r\n", tp);
            CHECK(strstr(out, want) != NULL);                             /* back into the tunnel */
            CHECK(strstr(out, "GET /signin?q=1 HTTP/1.1\r\n") != NULL);     /* the path, stripped */
            snprintf(want, sizeof want, "Host: d.test:%d\r\n", g_d.port);
            CHECK(strstr(out, want) != NULL);                              /* the daemon's origin */
            /* Its own page's post goes as the daemon's origin... */
            snprintf(req, sizeof req, "POST %s/signin HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nOrigin: http://127.0.0.1:%d\r\n"
                     "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: 3\r\n\r\na=b", tp, lport, lport);
            tunnel_req(lb, req, out, sizeof out);
            snprintf(want, sizeof want, "Origin: https://d.test:%d\r\n", g_d.port);
            CHECK(strstr(out, want) != NULL && strstr(out, "\r\n\r\na=b") != NULL);
            /* The second step's post (AUTH.md §8.6) is carried the same way. */
            snprintf(req, sizeof req, "POST %s/signin/verify HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nOrigin: http://127.0.0.1:%d\r\n"
                     "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: 3\r\n\r\nc=d", tp, lport, lport);
            tunnel_req(lb, req, out, sizeof out);
            CHECK(strstr(out, "POST /signin/verify HTTP/1.1\r\n") != NULL && strstr(out, "\r\n\r\nc=d") != NULL);
            /* ...another site's keeps its own, for the daemon to refuse. */
            snprintf(req, sizeof req, "POST %s/signin HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nOrigin: https://evil.example\r\n"
                     "Content-Length: 0\r\n\r\n", tp, lport);
            tunnel_req(lb, req, out, sizeof out);
            CHECK(strstr(out, "Origin: https://evil.example\r\n") != NULL && !strstr(out, "Origin: https://d.test"));
            /* Not a sign-in page, not this listener's name, not its secret: not carried. */
            snprintf(req, sizeof req, "GET %s/webhook/00 HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n\r\n", tp, lport);
            tunnel_req(lb, req, out, sizeof out);
            CHECK(strstr(out, "HTTP/1.1 404") == out);
            snprintf(req, sizeof req, "GET %s/signin HTTP/1.1\r\nHost: evil.example:%d\r\n\r\n", tp, lport);
            tunnel_req(lb, req, out, sizeof out);
            CHECK(strstr(out, "HTTP/1.1 404") == out);
            snprintf(req, sizeof req, "GET /p/not-the-secret/signin HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n\r\n", lport);
            tunnel_req(lb, req, out, sizeof out);
            CHECK(strstr(out, "HTTP/1.1 404") == out);
            /* A slow answer is waited for: reaching the daemon has a budget of its
             * own, and the daemon deriving a password's hash past it is not a
             * daemon that cannot be reached. Here the budget to reach it is
             * 200 ms and the answer takes 600, on the held clock. */
            g_d.slow_ms = 600;
            oca_loopback_tunnel_times(200, 0);
            snprintf(req, sizeof req, "POST %s/account/password HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n"
                     "Origin: http://127.0.0.1:%d\r\nContent-Length: 3\r\n\r\np=q", tp, lport, lport);
            uint64_t t0 = ocs_clock_mono_ms();
            tunnel_req(lb, req, out, sizeof out);
            CHECK(strstr(out, "HTTP/1.1 303") == out && strstr(out, "POST /account/password HTTP/1.1\r\n"));
            CHECK(ocs_clock_mono_ms() - t0 >= 600);                       /* it was waited for */
            /* ...for as long as the answer's own budget, and no longer. */
            oca_loopback_tunnel_times(200, 300);
            t0 = ocs_clock_mono_ms();
            tunnel_req(lb, req, out, sizeof out);
            CHECK(strstr(out, "HTTP/1.1 502") == out);
            CHECK(ocs_clock_mono_ms() - t0 < 600);                        /* given up before the answer */
            oca_loopback_tunnel_times(0, 0);
            g_d.slow_ms = 0;
        } else {
            snprintf(req, sizeof req, "GET %s/signin HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n\r\n", tp, lport);
            tunnel_req(lb, req, out, sizeof out);
            CHECK(strstr(out, "HTTP/1.1 502") == out);                     /* not the accepted certificate */
        }
        oca_loopback_close(lb);
    }
    oca_loopback_set_waiter(NULL, NULL);
    ocs_clock_release();
    stub_drop();
    close(g_d.lfd);
    ocn_tls_server_free(&g_d.srv);
    oc_test_rmtree(dir);
}

/* Verifier and challenge: the right shapes, never the same twice, and a pair
 * the daemon's own check accepts — and refuses with one character changed. */
static void test_verifier(void) {
    char v1[OCA_SIGNIN_VERIFIER_LEN + 1], c1[OCA_SIGNIN_CHALLENGE_LEN + 1];
    char v2[OCA_SIGNIN_VERIFIER_LEN + 1], c2[OCA_SIGNIN_CHALLENGE_LEN + 1];
    CHECK(oca_signin_verifier(v1, c1) == 0 && oca_signin_verifier(v2, c2) == 0);
    CHECK(strlen(v1) == 43 && strlen(c1) == 43);
    CHECK(strcmp(v1, v2) != 0 && strcmp(c1, c2) != 0);
    CHECK(ocd_jwt_nonce_matches(c1, (const uint8_t *)v1, strlen(v1)) == 1);
    CHECK(ocd_jwt_nonce_matches(c1, (const uint8_t *)v2, strlen(v2)) == 0);
    oca_signin_wipe(v1, sizeof v1);
    CHECK(v1[0] == '\0' && v1[42] == '\0');
}

/* The listener: loopback, a secret path, and exactly one answer accepted. A
 * port scanner, then a wrong secret, then the real redirect, each handed to
 * its handler as the browser's connection. */
static void test_loopback_listener(void) {
    char uri[128];
    oca_loopback *lb = oca_loopback_open(uri, sizeof uri);
    CHECK(lb != NULL);
    if (!lb) return;
    CHECK(strncmp(uri, "http://127.0.0.1:", 17) == 0);
    int port = atoi(uri + 17);
    const char *path = strchr(uri + 17, '/');
    CHECK(port > 0 && path && strncmp(path, "/cb/", 4) == 0 && strlen(path) >= 4 + 20);

    char query[256], first[256], second[256], third[512], req[512];
    CHECK(handle_read(lb, "POST /cb/whatever HTTP/1.1\r\nHost: x\r\n\r\n", first, sizeof first) == 0);
    CHECK(handle_read(lb, "GET /cb/not-the-secret?token=evil HTTP/1.1\r\nHost: x\r\n\r\n", second, sizeof second) == 0);
    snprintf(req, sizeof req, "GET %s?token=aaa.bbb.ccc&x=a%%20b+c HTTP/1.1\r\nHost: x\r\n\r\n", path ? path : "/");
    int bfd = -1;
    CHECK(handle(lb, req, query, sizeof query, &bfd) == 1);
    /* The tab waits for the outcome; it is told once there is one. */
    oca_loopback_answer(lb, OCA_LOOPBACK_SIGNED_IN, NULL);
    oca_loopback_answer(lb, OCA_LOOPBACK_REFUSED, "again");   /* answered already: nothing */
    third[0] = '\0';
    if (bfd >= 0) { read_to_close(bfd, third, sizeof third); close(bfd); }
    CHECK(strcmp(query, "token=aaa.bbb.ccc&x=a%20b+c") == 0);
    CHECK(strstr(first, "404") != NULL);    /* not a GET */
    CHECK(strstr(second, "404") != NULL);   /* not the secret */
    CHECK(strstr(third, "200") != NULL);

    char val[64];
    CHECK(oct_query_get(query, "token", val, sizeof val) == 1 && strcmp(val, "aaa.bbb.ccc") == 0);
    CHECK(oct_query_get(query, "x", val, sizeof val) == 1 && strcmp(val, "a b c") == 0);
    CHECK(oct_query_get(query, "missing", val, sizeof val) == 0);
    CHECK(oct_query_get(query, "tok", val, sizeof val) == 0);          /* a prefix is not the key */
    CHECK(oct_query_get(query, "token", val, 4) == -1);                /* never truncated */
    CHECK(oct_query_get("a=%zz", "a", val, sizeof val) == -1);
    CHECK(oct_query_get("a=%00", "a", val, sizeof val) == -1);
    CHECK(oct_query_get("a=%4", "a", val, sizeof val) == -1);
    oca_loopback_close(lb);

    /* Closed means closed: nothing is listening there any more. */
    char st[64];
    http_get(port, "GET / HTTP/1.1\r\n\r\n", st, sizeof st);
    CHECK(st[0] == '\0');
}

/* A direct connection's provider: a redirect with no path, the callback at
 * "/". The request is on its socket before the wait starts, so the wait finds
 * it at once. */
static void test_provider_callback(void) {
    char uri[128];
    oca_loopback *lb = oca_loopback_open_provider(uri, sizeof uri);
    CHECK(lb != NULL);
    CHECK(strncmp(uri, "http://127.0.0.1:", 17) == 0 && strchr(uri + 17, '/') == NULL);
    int port = atoi(uri + 17);
    CHECK(port > 0);
    if (lb && port > 0) {
        struct sockaddr_in a4; memset(&a4, 0, sizeof a4);
        a4.sin_family = AF_INET; a4.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a4.sin_port = htons((uint16_t)port);
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(connect(fd, (struct sockaddr *)&a4, sizeof a4) == 0);
        const char *req = "GET /?code=c4&state=s4 HTTP/1.1\r\nHost: localhost\r\n\r\n";
        ssize_t w = write(fd, req, strlen(req)); (void)w;
        char query[64];
        CHECK(oca_loopback_wait(lb, 5000, NULL, query, sizeof query) == OCA_LOOPBACK_OK);
        CHECK(strcmp(query, "code=c4&state=s4") == 0);
        close(fd);
    }
    /* Another path is not the callback: answered 404, and not taken. */
    if (lb && port > 0) {
        char st[64];
        CHECK(handle_read(lb, "GET /cb/x?code=c&state=s HTTP/1.1\r\n\r\n", st, sizeof st) == 0);
        CHECK(strstr(st, "404") != NULL);
    }
    oca_loopback_close(lb);
}

/* The waits of test_attempts: on the listener, the time it would wait passes
 * on the held clock; `cancel_after_stray` connects a stray browser to `port` on
 * the first wait, and presses cancel on the next, once the stray's answer is
 * back. A browser connection's read waits for nothing: its request is there. */
static struct {
    int        port;
    int        cancel_after_stray;
    int        waits;
    int        waited_ms;
    int        stray;              /* the stray's socket, or -1 */
    char       stray_answer[64];
    atomic_int cancel;
} g_w;

static void attempts_waiter(void *ctx, int fd, int ms) {
    (void)ctx;
    if (!is_listener(fd)) return;
    g_w.waits++;
    if (!g_w.cancel_after_stray) { g_w.waited_ms += ms; ocs_clock_advance((uint64_t)ms); return; }
    if (g_w.stray < 0) {
        struct sockaddr_in a; memset(&a, 0, sizeof a);
        a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = htons((uint16_t)g_w.port);
        g_w.stray = socket(AF_INET, SOCK_STREAM, 0);
        const char *req = "GET / HTTP/1.1\r\n\r\n";
        if (connect(g_w.stray, (struct sockaddr *)&a, sizeof a) == 0) {
            ssize_t w = write(g_w.stray, req, strlen(req)); (void)w;
        }
        return;
    }
    /* The stray was accepted and answered before this wait: its answer is
     * whole on its socket. Then cancel. */
    read_to_close(g_w.stray, g_w.stray_answer, sizeof g_w.stray_answer);
    atomic_store(&g_w.cancel, 1);
}

/* Two attempts never share a secret or, in practice, a port. */
static void test_attempts(void) {
    char u1[128], u2[128];
    oca_loopback *a = oca_loopback_open(u1, sizeof u1), *b = oca_loopback_open(u2, sizeof u2);
    CHECK(a && b && strcmp(u1, u2) != 0);
    CHECK(strcmp(strrchr(u1, '/'), strrchr(u2, '/')) != 0);
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    memset(&g_w, 0, sizeof g_w);
    g_w.stray = -1;
    oca_loopback_set_waiter(attempts_waiter, NULL);
    /* Nobody comes: it gives up, its whole time waited and no more, in waits
     * short enough to see a cancel. */
    char q[32];
    uint64_t t0 = ocs_clock_mono_ms();
    CHECK(oca_loopback_wait(a, 300, NULL, q, sizeof q) == OCA_LOOPBACK_TIMEOUT);
    CHECK(g_w.waited_ms == 300 && ocs_clock_mono_ms() - t0 == 300 && g_w.waits == 2);
    /* The person presses cancel, while it waits. That it is waiting is seen,
     * not assumed: a stray request to its port is answered only by the wait
     * itself, so once that answer is back the wait is running, and only then
     * is cancel pressed. */
    CHECK(strncmp(u2, "http://127.0.0.1:", 17) == 0);
    g_w.port = atoi(u2 + 17);
    g_w.cancel_after_stray = 1;
    CHECK(oca_loopback_wait(b, 5000, &g_w.cancel, q, sizeof q) == OCA_LOOPBACK_CANCELLED);
    oca_loopback_set_waiter(NULL, NULL);
    ocs_clock_release();
    oca_loopback_close(a);
    oca_loopback_close(b);
    if (g_w.stray >= 0) close(g_w.stray);
    CHECK(strncmp(g_w.stray_answer, "HTTP/1.1 404", 12) == 0);   /* the wait answered it before it was cancelled */
    CHECK(q[0] == '\0');                                       /* and took no callback */
    /* A buffer too small for the redirect is refused, not truncated. */
    char tiny[8];
    CHECK(oca_loopback_open(tiny, sizeof tiny) == NULL);
}

/* The harness's port for the listener: opened there, again once it is closed,
 * and nowhere else while it is taken. */
static void test_loopback_port_harness(void) {
    char u1[128], u2[128], want[64];
    int port = oc_test_free_port();
    CHECK(port > 0);
    oca_loopback_port_harness((unsigned)port);
    snprintf(want, sizeof want, "http://127.0.0.1:%d/cb/", port);
    for (int i = 0; i < 2; i++) {
        oca_loopback *a = oca_loopback_open(u1, sizeof u1);
        CHECK(a && strncmp(u1, want, strlen(want)) == 0);
        oca_loopback *b = oca_loopback_open(u2, sizeof u2);
        CHECK(!b || strncmp(u2, "http://[::1]:", 13) == 0);   /* 127.0.0.1's is taken */
        oca_loopback_close(b);
        oca_loopback_close(a);
    }
    oca_loopback_port_harness(0);
}

int run_signin_tests(void) {
    printf("test_signin: verifier + challenge, the loopback listener's handler (one GET, wrong path and "
           "method ignored), its waits on the held clock (cancel, timeout), query reading, the tunnel\n");
    test_verifier();
    test_loopback_listener();
    test_provider_callback();
    test_attempts();
    test_loopback_port_harness();
    test_tunnel();
    return failures;
}
