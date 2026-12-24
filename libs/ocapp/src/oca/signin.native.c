/* Browser sign-in, client side — see signin.h. */

#include "ocn/sock.h"       /* first: winsock2 must win the include race */
#include "oca/resolve.h"
#include "oca/dialmap.h"
#include "oca/signin.h"

#include "oca/model.h"      /* oca_model_now_ms: the one clock */
#include "ocw/protocol.h"   /* OCW_ALPN_HTTP11 */
#include "ocn/tls.h"        /* the tunnel's connection to the daemon */
#include "ocs/random.h"     /* the verifier's and the state's random bytes */

#include <mbedtls/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- randomness, verifier, challenge ------------------------------------- */


static const char B64URL[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

static size_t b64url(const uint8_t *in, size_t n, char *out) {
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        size_t rem = n - i;
        uint32_t v = (uint32_t)in[i] << 16;
        if (rem > 1) v |= (uint32_t)in[i + 1] << 8;
        if (rem > 2) v |= (uint32_t)in[i + 2];
        out[o++] = B64URL[(v >> 18) & 63];
        out[o++] = B64URL[(v >> 12) & 63];
        if (rem > 1) out[o++] = B64URL[(v >> 6) & 63];
        if (rem > 2) out[o++] = B64URL[v & 63];
    }
    out[o] = '\0';
    return o;
}

void oca_signin_stash(const char *source, const char *verifier) { (void)source; (void)verifier; }
int  oca_signin_unstash(char *source, size_t scap, char *verifier, size_t vcap) {
    (void)source; (void)scap; (void)verifier; (void)vcap;
    return 0;
}

void oca_signin_wipe(void *p, size_t n) {
    volatile unsigned char *v = (volatile unsigned char *)p;
    while (n--) *v++ = 0;
}

int oca_signin_verifier(char verifier[OCA_SIGNIN_VERIFIER_LEN + 1],
                       char challenge[OCA_SIGNIN_CHALLENGE_LEN + 1]) {
    uint8_t raw[32], hash[32];
    if (ocs_random_bytes(raw, sizeof raw) != 0) return -1;
    b64url(raw, sizeof raw, verifier);
    oca_signin_wipe(raw, sizeof raw);
    /* The challenge is over the verifier AS SENT — its base64url text. */
    if (mbedtls_sha256((const unsigned char *)verifier, OCA_SIGNIN_VERIFIER_LEN, hash, 0) != 0)
        return -1;
    b64url(hash, sizeof hash, challenge);
    return 0;
}

/* --- the loopback listener ------------------------------------------------ */

struct oca_loopback {
    int  fd;
    int  fd6;          /* a provider's listener: [::1] at the same port, or -1 */
    unsigned port;
    int  v6;
    char secret[32];
    char path[64];     /* "/cb/<secret>" */
    char tpath[64];    /* "/p/<secret>": the tunnel's pages, when there is one */
    int  tunnel;
    oca_tunnel_target t;
    int  held;         /* the callback's browser connection, unanswered, or -1 */
    int  held_mem;     /* the callback was handed in as bytes (oca_loopback_take), unanswered */
    char page[4096];   /* what a request handed in as bytes was answered with */
    size_t page_len;
};

/* A test's knob: skip IPv4 loopback, as a host without it would. */
static int g_loopback_v6_only;
void oca_loopback_force_v6(int on) { g_loopback_v6_only = on; }

/* A listening socket on this machine's loopback in `family`, never the wildcard
 * address, at `want` (0: any) and the port it was given. -1 if the family has no
 * loopback or the port is taken. */
static int listen_loopback_at(int family, unsigned want, unsigned *port) {
    int fd = (int)socket(family, SOCK_STREAM, 0);
    if (fd < 0) return -1;
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    {   /* A port of the run's own, again after a sign-in that just ended on it. */
        int one = 1;
        if (want) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    }
#endif
    struct sockaddr_storage a;
    memset(&a, 0, sizeof a);
    socklen_t alen;
    if (family == AF_INET6) {
        struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)&a;
        a6->sin6_family = AF_INET6; a6->sin6_addr = in6addr_loopback;
        a6->sin6_port = htons((uint16_t)want);
        alen = (socklen_t)sizeof *a6;
    } else {
        struct sockaddr_in *a4 = (struct sockaddr_in *)&a;
        a4->sin_family = AF_INET; a4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a4->sin_port = htons((uint16_t)want);
        alen = (socklen_t)sizeof *a4;
    }
    if (bind(fd, (struct sockaddr *)&a, alen) != 0 || listen(fd, 4) != 0 ||
        getsockname(fd, (struct sockaddr *)&a, &alen) != 0) {
        ocn_closesock(fd);
        return -1;
    }
    *port = family == AF_INET6 ? ntohs(((struct sockaddr_in6 *)&a)->sin6_port)
                               : ntohs(((struct sockaddr_in *)&a)->sin_port);
    return fd;
}
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
static unsigned g_port_harness;
void oca_loopback_port_harness(unsigned port) { g_port_harness = port; }
#else
enum { g_port_harness = 0 };
#endif
static int listen_loopback(int family, unsigned *port) {
    return listen_loopback_at(family, g_port_harness, port);
}

oca_loopback *oca_loopback_open(char *redirect_uri, size_t cap) {
    ocn_sock_startup();
    uint8_t raw[18];
    if (ocs_random_bytes(raw, sizeof raw) != 0) return NULL;

    oca_loopback *lb = calloc(1, sizeof *lb);
    if (!lb) return NULL;
    lb->fd6 = -1;
    lb->held = -1;
    b64url(raw, sizeof raw, lb->secret);
    /* IPv4 loopback, which every host has; IPv6 loopback on one that does not.
     * The daemon accepts either as a redirect (AUTH.md §8.1). */
    lb->fd = g_loopback_v6_only ? -1 : listen_loopback(AF_INET, &lb->port);
    if (lb->fd < 0) { lb->fd = listen_loopback(AF_INET6, &lb->port); lb->v6 = 1; }
    if (lb->fd < 0) { free(lb); return NULL; }
    ocn_sock_setnonblock(lb->fd);
    snprintf(lb->path, sizeof lb->path, "/cb/%s", lb->secret);
    snprintf(lb->tpath, sizeof lb->tpath, "/p/%s", lb->secret);
    if (redirect_uri) {
        int n = snprintf(redirect_uri, cap, lb->v6 ? "http://[::1]:%u%s" : "http://127.0.0.1:%u%s",
                         lb->port, lb->path);
        if (n < 0 || (size_t)n >= cap) { oca_loopback_close(lb); return NULL; }
    }
    return lb;
}

oca_loopback *oca_loopback_open_provider(char *redirect_uri, size_t cap) {
    oca_loopback *lb = oca_loopback_open(NULL, 0);
    if (!lb) return NULL;
    /* [::1] beside 127.0.0.1 at one port; a port IPv6 has taken is given back
     * and another tried, and a host with no IPv6 loopback keeps IPv4 alone. */
    for (int tries = 0; !lb->v6 && lb->fd6 < 0 && tries < 8; tries++) {
        unsigned p6 = 0;
        lb->fd6 = listen_loopback_at(AF_INET6, lb->port, &p6);
        if (lb->fd6 >= 0) { ocn_sock_setnonblock(lb->fd6); break; }
        unsigned p4 = 0;
        int fd = listen_loopback(AF_INET, &p4);
        if (fd < 0) break;
        ocn_closesock(lb->fd);
        ocn_sock_setnonblock(fd);
        lb->fd = fd; lb->port = p4;
    }
    snprintf(lb->path, sizeof lb->path, "/");
    if (redirect_uri) {
        int n = snprintf(redirect_uri, cap, lb->v6 ? "http://[::1]:%u" : "http://127.0.0.1:%u", lb->port);
        if (n < 0 || (size_t)n >= cap) { oca_loopback_close(lb); return NULL; }
    }
    return lb;
}

void oca_loopback_close(oca_loopback *lb) {
    if (!lb) return;
    oca_loopback_answer(lb, OCA_LOOPBACK_UNKNOWN, NULL);   /* a tab still waiting is told something true */
    if (lb->fd >= 0) ocn_closesock(lb->fd);
    if (lb->fd6 >= 0) ocn_closesock(lb->fd6);
    oca_signin_wipe(lb, sizeof *lb);
    free(lb);
}

void oca_loopback_set_tunnel(oca_loopback *lb, const oca_tunnel_target *t) {
    if (!lb || !t) return;
    lb->t = *t;
    lb->tunnel = 1;
}

int oca_loopback_tunnel_base(const oca_loopback *lb, char *out, size_t cap) {
    if (!lb) return -1;
    int n = snprintf(out, cap, lb->v6 ? "http://[::1]:%u%s" : "http://127.0.0.1:%u%s", lb->port, lb->tpath);
    return n < 0 || (size_t)n >= cap ? -1 : 0;
}

/* A tab closed while it waited for its answer is a peer gone mid-write: that
 * must not raise SIGPIPE and end the client (Winsock never raises it). */
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* A test's stand-in for every wait below (oca_loopback_set_waiter). */
static void (*g_waiter)(void *ctx, int fd, int ms);
static void *g_waiter_ctx;
void oca_loopback_set_waiter(void (*fn)(void *ctx, int fd, int ms), void *ctx) {
    g_waiter = fn;
    g_waiter_ctx = ctx;
}

/* Wait up to `ms` for `fd` to be readable (or writable): ocn_poll, or with a
 * test's waiter set, the waiter in the wait's place and then a look that does
 * not wait. As ocn_poll answers. */
static int wait_fd(int fd, int want_write, int ms) {
    if (!g_waiter) return ocn_poll(fd, want_write, ms);
    g_waiter(g_waiter_ctx, fd, ms);
    return ocn_poll(fd, want_write, 0);
}

static int send_all(int fd, const char *s, size_t n) {
    size_t off = 0;
    while (off < n) {
        int w = (int)send(fd, s + off, (int)(n - off), MSG_NOSIGNAL);
        if (w > 0) { off += (size_t)w; continue; }
        if (w < 0 && ocn_sock_wouldblock() && wait_fd(fd, 1, 1000) > 0) continue;
        return -1;
    }
    return 0;
}

/* The callback's page: written once the daemon has answered the sign-in, so
 * it says what happened rather than what was hoped. */
static const char PAGE_HEAD[] =
    "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\n"
    "Referrer-Policy: no-referrer\r\nConnection: close\r\n\r\n"
    "<!doctype html><meta charset=utf-8><title>OpenChime</title>"
    "<body style=\"font:16px system-ui,sans-serif;margin:4em auto;max-width:28em\">";
static const char PAGE_404[] =
    "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
static const char PAGE_502[] =
    "HTTP/1.1 502 Bad Gateway\r\nContent-Type: text/plain\r\nContent-Length: 38\r\nConnection: close\r\n\r\n"
    "OpenChime could not reach the server.\n";

/* --- one request from the browser ----------------------------------------- */

#define REQ_MAX (24u * 1024u)   /* head and body: the pages' forms are small */

typedef struct {
    char   buf[REQ_MAX + 1];
    size_t len, head_len, body_len;
    char   method[8], target[2048];
    const char *host;   size_t host_len;
    const char *origin; size_t origin_len;
    const char *ctype;  size_t ctype_len;
} breq;

static int ci_prefix(const char *a, const char *b) {
    for (; *b; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (x != y) return 0;
    }
    return 1;
}

/* The head of a request whose first `r->len` bytes are in `r->buf`: 1 once it
 * is all there and read (the request line, the headers that matter, and how
 * long the body is), 0 while more is needed, -1 for one that is malformed or
 * too large. */
static int parse_head(breq *r) {
    if (r->head_len) return 1;
    char *end = strstr(r->buf, "\r\n\r\n");
    if (!end) return 0;
    r->head_len = (size_t)(end - r->buf) + 4;
    /* The request line. */
    char *sp1 = memchr(r->buf, ' ', r->head_len), *sp2 = sp1 ? memchr(sp1 + 1, ' ', r->head_len) : NULL;
    if (!sp1 || !sp2 || (size_t)(sp1 - r->buf) >= sizeof r->method ||
        (size_t)(sp2 - sp1 - 1) >= sizeof r->target) return -1;
    memcpy(r->method, r->buf, (size_t)(sp1 - r->buf)); r->method[sp1 - r->buf] = '\0';
    memcpy(r->target, sp1 + 1, (size_t)(sp2 - sp1 - 1)); r->target[sp2 - sp1 - 1] = '\0';
    /* The headers that matter; a chunked body is refused. */
    size_t clen = 0;
    for (char *l = strstr(r->buf, "\r\n") + 2; l < r->buf + r->head_len - 2; ) {
        char *e = strstr(l, "\r\n");
        char *colon = memchr(l, ':', (size_t)(e - l));
        if (colon) {
            const char *v = colon + 1;
            while (*v == ' ') v++;
            size_t vl = (size_t)(e - v);
            if (ci_prefix(l, "host:"))                { if (r->host) return -1; r->host = v; r->host_len = vl; }
            else if (ci_prefix(l, "origin:"))         { r->origin = v; r->origin_len = vl; }
            else if (ci_prefix(l, "content-type:"))   { r->ctype = v; r->ctype_len = vl; }
            else if (ci_prefix(l, "content-length:")) clen = (size_t)strtoul(v, NULL, 10);
            else if (ci_prefix(l, "transfer-encoding:")) return -1;
        }
        l = e + 2;
    }
    if (clen > REQ_MAX - r->head_len) return -1;
    r->body_len = clen;
    return 1;
}

/* Read one request -- its head, and a body up to Content-Length -- within a
 * few seconds. 0, or -1 for one that is malformed, too large or too slow. */
static int read_request(int fd, breq *r) {
    uint64_t until = oca_model_now_ms() + 5000;
    r->len = r->head_len = r->body_len = 0;
    for (;;) {
        if (r->head_len && r->len >= r->head_len + r->body_len) break;
        uint64_t now = oca_model_now_ms();
        if (now >= until || r->len >= REQ_MAX) return -1;
        if (wait_fd(fd, 0, (int)(until - now)) <= 0) return -1;
        int n = (int)recv(fd, r->buf + r->len, (int)(REQ_MAX - r->len), 0);
        if (n < 0 && ocn_sock_wouldblock()) continue;
        if (n <= 0) return -1;
        r->len += (size_t)n;
        r->buf[r->len] = '\0';
        if (parse_head(r) < 0) return -1;
    }
    return 0;
}

/* --- the tunnel (AUTH.md §8.10) --------------------------------------------- */

/* The pages the tunnel carries, and nothing else: it is not a proxy. */
static int tunnel_page(const char *p) {
    static const char *const PAGES[] = { "/signin", "/signin/verify", "/signup", "/account/password",
                                         "/account/security", "/account/reset", "/codes.js",
                                         /* the password pages' Show password (AUTH.md §2) */
                                         "/showpw.js" };
    for (size_t i = 0; i < sizeof PAGES / sizeof PAGES[0]; i++) {
        size_t n = strlen(PAGES[i]);
        if (strncmp(p, PAGES[i], n) == 0 && (p[n] == '\0' || p[n] == '?')) return 1;
    }
    return 0;
}

/* How long the tunnel gives a request. Two budgets, not one: reaching the
 * daemon and handing it the request is quick or broken, so it gets a few
 * seconds; the ANSWER is the daemon's work, and a page that sets a password
 * derives a hash or two before it says anything -- seconds on a busy server.
 * One fifteen-second budget for the lot cut that off and showed "could not
 * reach the server" for a change the daemon went on to make. The answer is
 * waited for as long as the browser is still there to take it, up to two
 * minutes. A test sets shorter ones (0 keeps a default). */
#define TUNNEL_SEND_MS    15000
#define TUNNEL_ANSWER_MS 120000
static int g_tunnel_send_ms, g_tunnel_answer_ms;
void oca_loopback_tunnel_times(int send_ms, int answer_ms) {
    g_tunnel_send_ms = send_ms;
    g_tunnel_answer_ms = answer_ms;
}

/* The browser has hung up: what the tunnel is waiting for has nobody to go to. */
static int browser_gone(int bfd) {
    if (ocn_poll(bfd, 0, 0) <= 0) return 0;
    char b;
    int n = (int)recv(bfd, &b, 1, MSG_PEEK);
    return n == 0 || (n < 0 && !ocn_sock_wouldblock());
}

static int tls_io_wait(int fd, ocn_tls_status st, uint64_t until) {
    uint64_t now = oca_model_now_ms();
    if (now >= until) return -1;
    return wait_fd(fd, st == OCN_TLS_WANT_WRITE, (int)(until - now)) > 0 ? 0 : -1;
}

/* Carry one request to the daemon and its answer back, over TLS to the very
 * certificate the client's own connection accepted. The page sees the daemon's
 * origin -- its Host, and, for a post from the tunnel's own page, its Origin;
 * a post from anywhere else keeps its own Origin, which the daemon refuses. */
static void tunnel_forward(oca_loopback *lb, int bfd, breq *r, const char *page) {
    const oca_tunnel_target *t = &lb->t;
    char self[64];
    snprintf(self, sizeof self, lb->v6 ? "http://[::1]:%u" : "http://127.0.0.1:%u", lb->port);
    const char *dial_host = t->host;
    int dial_port = t->port;
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    char ip[64];
    ocn_connect_ops ops;
    int harness_addrs = oca_dialmap_addrs_harness(t->host, &ops);
    if (!harness_addrs && oca_dialmap_dial_harness(t->host, &dial_port, ip, sizeof ip)) dial_host = ip;
    int fd = harness_addrs ? ocn_connect_any_ops(t->host, dial_port, 3000, &ops) : ocn_connect_any(dial_host, dial_port, 3000);
#else
    int fd = ocn_connect_any(dial_host, dial_port, 3000);
#endif
    if (fd < 0) { send_all(bfd, PAGE_502, sizeof PAGE_502 - 1); return; }
    ocn_sock_setnonblock(fd);
    ocn_tls_client cli;
    ocn_tls_conn conn;
    static const char *alpn[] = { OCW_ALPN_HTTP11, NULL };
    int ok = 0;
    char *resp = NULL;
    size_t rl = 0;
    uint64_t until = oca_model_now_ms() + (uint64_t)(g_tunnel_send_ms > 0 ? g_tunnel_send_ms : TUNNEL_SEND_MS);
    if (ocn_tls_client_init_verify(&cli, alpn) != 0) { ocn_closesock(fd); send_all(bfd, PAGE_502, sizeof PAGE_502 - 1); return; }
    if (ocn_tls_conn_init(&conn, &cli.conf, fd) != 0) goto out_cli;
    ocn_tls_conn_defer_verify(&conn);
    ocn_tls_conn_set_hostname(&conn, t->name[0] ? t->name : t->host);
    for (;;) {
        ocn_tls_status st = ocn_tls_handshake(&conn);
        if (st == OCN_TLS_OK) break;
        if ((st != OCN_TLS_WANT_READ && st != OCN_TLS_WANT_WRITE) || tls_io_wait(fd, st, until) != 0) goto out;
    }
    {
        unsigned char fp[32];
        if (ocn_tls_peer_fingerprint(&conn, fp) != 0 || memcmp(fp, t->fp, sizeof fp) != 0) goto out;
    }
    {
        char head[4096];
        int own = r->origin && r->origin_len == strlen(self) && memcmp(r->origin, self, r->origin_len) == 0;
        int n = snprintf(head, sizeof head, "%s %s HTTP/1.1\r\nHost: %s\r\n", r->method, page, t->authority);
        if (n > 0 && r->origin && (size_t)n < sizeof head) {
            if (own) n += snprintf(head + n, sizeof head - (size_t)n, "Origin: https://%s\r\n", t->authority);
            else     n += snprintf(head + n, sizeof head - (size_t)n, "Origin: %.*s\r\n", (int)r->origin_len, r->origin);
        }
        if (n > 0 && r->ctype && (size_t)n < sizeof head)
            n += snprintf(head + n, sizeof head - (size_t)n, "Content-Type: %.*s\r\n", (int)r->ctype_len, r->ctype);
        if (n > 0 && (size_t)n < sizeof head)
            n += snprintf(head + n, sizeof head - (size_t)n, "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                          r->body_len);
        if (n <= 0 || (size_t)n >= sizeof head) goto out;
        const char *parts[2] = { head, r->buf + r->head_len };
        size_t lens[2] = { (size_t)n, r->body_len };
        for (int k = 0; k < 2; k++) {
            size_t off = 0;
            while (off < lens[k]) {
                size_t w = 0;
                ocn_tls_status st = ocn_tls_write(&conn, parts[k] + off, lens[k] - off, &w);
                off += w;
                if (st == OCN_TLS_OK) continue;
                if ((st != OCN_TLS_WANT_READ && st != OCN_TLS_WANT_WRITE) || tls_io_wait(fd, st, until) != 0) goto out;
            }
        }
        oca_signin_wipe(head, sizeof head);
    }
    /* The answer, to the daemon's close -- on the answer's own budget, and in
     * short waits, so a browser that has given up is not waited for. */
    size_t cap = 64 * 1024;
    if (!(resp = malloc(cap + 1))) goto out;
    uint64_t answer_until = oca_model_now_ms() +
                            (uint64_t)(g_tunnel_answer_ms > 0 ? g_tunnel_answer_ms : TUNNEL_ANSWER_MS);
    for (;;) {
        if (rl >= cap) goto out;
        size_t got = 0;
        ocn_tls_status st = ocn_tls_read(&conn, resp + rl, cap - rl, &got);
        rl += got;
        if (st == OCN_TLS_OK && got) continue;
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) {
            uint64_t now = oca_model_now_ms();
            if (now >= answer_until || browser_gone(bfd)) goto out;
            uint64_t slice = now + 500 < answer_until ? now + 500 : answer_until;
            if (tls_io_wait(fd, st, slice) != 0 && oca_model_now_ms() >= answer_until) goto out;
            continue;
        }
        break;
    }
    resp[rl] = '\0';
    ok = rl > 12 && strncmp(resp, "HTTP/1.1 ", 9) == 0;
    if (ok) {
        /* A Location on the daemon's own pages is written back into the tunnel. */
        char *hend = strstr(resp, "\r\n\r\n");
        char *loc = hend ? strstr(resp, "\r\nLocation: /") : NULL;
        if (loc && loc < hend) {
            char *at = loc + strlen("\r\nLocation: ");
            send_all(bfd, resp, (size_t)(at - resp));
            send_all(bfd, lb->tpath, strlen(lb->tpath));
            send_all(bfd, at, rl - (size_t)(at - resp));
        } else {
            send_all(bfd, resp, rl);
        }
    }
out:
    ocn_tls_conn_free(&conn);
out_cli:
    ocn_tls_client_free(&cli);
    ocn_closesock(fd);
    if (resp) { oca_signin_wipe(resp, rl); free(resp); }
    if (!ok) send_all(bfd, PAGE_502, sizeof PAGE_502 - 1);
}

/* What a request is to this listener: the callback (1, with its query copied
 * into `query`), a page the tunnel carries (2), or anything else (0). -1 if
 * the callback's query does not fit. A tunnelled page must name this listener
 * as its Host -- a page another site points at 127.0.0.1 under its own name
 * (DNS rebinding) is not ours. */
static int classify(const oca_loopback *lb, const breq *r, char *query, size_t qcap) {
    char self[48];
    snprintf(self, sizeof self, lb->v6 ? "[::1]:%u" : "127.0.0.1:%u", lb->port);
    int host_ok = r->host && r->host_len == strlen(self) && memcmp(r->host, self, r->host_len) == 0;
    size_t pl = strlen(lb->path), tl = strlen(lb->tpath);
    if (strcmp(r->method, "GET") == 0 && strncmp(r->target, lb->path, pl) == 0 &&
        (r->target[pl] == '\0' || r->target[pl] == '?')) {
        const char *q = r->target[pl] == '?' ? r->target + pl + 1 : "";
        if (strlen(q) >= qcap) return -1;
        memcpy(query, q, strlen(q) + 1);
        return 1;
    }
    if (lb->tunnel && host_ok && (strcmp(r->method, "GET") == 0 || strcmp(r->method, "POST") == 0) &&
        strncmp(r->target, lb->tpath, tl) == 0 && tunnel_page(r->target + tl))
        return 2;
    return 0;
}

/* One browser connection: the callback (1, with its query), a tunnelled page
 * (0), or anything else, answered 404 (0). -1 if the callback's query does not
 * fit. */
static int serve_one(oca_loopback *lb, int fd, char *query, size_t qcap) {
    breq *r = calloc(1, sizeof *r);
    if (!r) return 0;
    int ours = 0;
    if (read_request(fd, r) != 0) { send_all(fd, PAGE_404, sizeof PAGE_404 - 1); goto out; }
    ours = classify(lb, r, query, qcap);
    if (ours == 2) {
        tunnel_forward(lb, fd, r, r->target + strlen(lb->tpath));
        ours = 0;
    } else if (ours != 1) {
        send_all(fd, PAGE_404, sizeof PAGE_404 - 1);   /* the callback is answered by oca_loopback_answer */
    }
out:
    oca_signin_wipe(r, sizeof *r);
    free(r);
    return ours;
}

/* One accepted browser connection `c`, served: 1 when it was the callback a
 * wait wants (its tab now held), -1 when that callback's query did not fit,
 * else 0 (answered and closed, or a callback nobody waits for, told so). */
static int take_conn(oca_loopback *lb, int c, char *query, size_t qcap, int want_callback) {
    char scratch[8];
    ocn_sock_setnonblock(c);
    int ours = want_callback ? serve_one(lb, c, query, qcap) : serve_one(lb, c, scratch, sizeof scratch);
    if (want_callback && ours == 1) {
        oca_loopback_answer(lb, OCA_LOOPBACK_UNKNOWN, NULL);   /* an earlier tab, never answered */
        lb->held = c;
        return 1;
    }
    if (ours == 1) {   /* a callback nobody is waiting for */
        lb->held = c;
        oca_loopback_answer(lb, OCA_LOOPBACK_UNKNOWN, NULL);
    } else {
        ocn_closesock(c);
    }
    return want_callback && ours < 0 ? -1 : 0;
}

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The listeners being served and when each runs out, for
 * oca_loopback_harness_expire: a serving thread looks at the clock only
 * between its polls, so after a driver moves the clock a listener past its
 * time would still take a connection until the thread looked again. */
#include <pthread.h>
#define HARNESS_SERVING 8
static pthread_mutex_t g_serving_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { oca_loopback *lb; uint64_t until; } g_serving[HARNESS_SERVING];

static void serving_add(oca_loopback *lb, uint64_t until) {
    pthread_mutex_lock(&g_serving_mu);
    for (int i = 0; i < HARNESS_SERVING; i++)
        if (!g_serving[i].lb) { g_serving[i].lb = lb; g_serving[i].until = until; break; }
    pthread_mutex_unlock(&g_serving_mu);
}
static void serving_drop(oca_loopback *lb) {
    pthread_mutex_lock(&g_serving_mu);
    for (int i = 0; i < HARNESS_SERVING; i++) if (g_serving[i].lb == lb) g_serving[i].lb = NULL;
    pthread_mutex_unlock(&g_serving_mu);
}

int oca_loopback_harness_expire(void) {
    uint64_t now = oca_model_now_ms();
    int n = 0;
    pthread_mutex_lock(&g_serving_mu);
    for (int i = 0; i < HARNESS_SERVING; i++)
        if (g_serving[i].lb && now >= g_serving[i].until) {
            n++;
            /* No connection is taken from here on; the thread finds its time up. */
            shutdown(g_serving[i].lb->fd, SHUT_RDWR);
            if (g_serving[i].lb->fd6 >= 0) shutdown(g_serving[i].lb->fd6, SHUT_RDWR);
        }
    pthread_mutex_unlock(&g_serving_mu);
    return n;
}
#define SERVING_ADD(lb, until) serving_add(lb, until)
#define SERVING_DROP(lb) serving_drop(lb)
#else
#define SERVING_ADD(lb, until) ((void)0)
#define SERVING_DROP(lb) ((void)0)
#endif

static oca_loopback_result serve_loop(oca_loopback *lb, uint64_t until, const atomic_int *cancel,
                                     char *query, size_t qcap, int want_callback);

static oca_loopback_result serve(oca_loopback *lb, int timeout_ms, const atomic_int *cancel,
                                char *query, size_t qcap, int want_callback) {
    uint64_t until = oca_model_now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0);
    /* Only a page tunnel's serving is ended by the harness's clock: a browser
     * sign-in's listener is waited on a second at a time, and lives on. */
    if (!want_callback) SERVING_ADD(lb, until);
    oca_loopback_result r = serve_loop(lb, until, cancel, query, qcap, want_callback);
    if (!want_callback) SERVING_DROP(lb);
    return r;
}

static oca_loopback_result serve_loop(oca_loopback *lb, uint64_t until, const atomic_int *cancel,
                                     char *query, size_t qcap, int want_callback) {
    for (;;) {
        if (cancel && *cancel) return OCA_LOOPBACK_CANCELLED;
        uint64_t now = oca_model_now_ms();
        if (now >= until) return OCA_LOOPBACK_TIMEOUT;
        uint64_t left = until - now;
        int slice = left > 200 ? 200 : (int)left;   /* short, to see `cancel` */
        int lfd = lb->fd;
        int pr = lb->fd6 >= 0 ? ocn_poll(lb->fd, 0, 0) : wait_fd(lb->fd, 0, slice);
        if (pr == 0 && lb->fd6 >= 0) { lfd = lb->fd6; pr = wait_fd(lb->fd6, 0, slice); }
        if (pr < 0 && !ocn_sock_wouldblock()) return oca_model_now_ms() >= until ? OCA_LOOPBACK_TIMEOUT : OCA_LOOPBACK_ERROR;
        if (pr <= 0) continue;
        int c = (int)accept(lfd, NULL, NULL);
        if (c < 0) continue;
        int r = take_conn(lb, c, query, qcap, want_callback);
        if (r > 0) return OCA_LOOPBACK_OK;
        if (r < 0) return OCA_LOOPBACK_ERROR;
    }
}

int oca_loopback_handle(oca_loopback *lb, int fd, char *query, size_t qcap) {
    if (!lb || (query && qcap == 0)) return -1;
    if (query) query[0] = '\0';
    return take_conn(lb, fd, query, qcap, query != NULL);
}

oca_loopback_result oca_loopback_wait(oca_loopback *lb, int timeout_ms, const atomic_int *cancel,
                                    char *query, size_t qcap) {
    if (!lb || !query || qcap == 0) return OCA_LOOPBACK_ERROR;
    query[0] = '\0';
    return serve(lb, timeout_ms, cancel, query, qcap, 1);
}

oca_loopback_result oca_loopback_serve(oca_loopback *lb, int timeout_ms, const atomic_int *cancel) {
    if (!lb) return OCA_LOOPBACK_ERROR;
    return serve(lb, timeout_ms, cancel, NULL, 0, 0);
}

/* To the browser: over its connection `fd`, or, for a request handed in as
 * bytes (oca_loopback_take, fd -1), into the listener's page. */
static void answer_out(oca_loopback *lb, int fd, const char *s, size_t n) {
    if (fd >= 0) { send_all(fd, s, n); return; }
    size_t room = sizeof lb->page - 1 - lb->page_len;
    if (n > room) n = room;
    memcpy(lb->page + lb->page_len, s, n);
    lb->page_len += n;
    lb->page[lb->page_len] = '\0';
}

/* HTML-escaped `s` to the browser. */
static void send_text(oca_loopback *lb, int fd, const char *s) {
    char out[1024];
    size_t o = 0;
    for (; s && *s && o + 6 < sizeof out; s++) {
        const char *e = *s == '<' ? "&lt;" : *s == '>' ? "&gt;" : *s == '&' ? "&amp;"
                      : *s == '"' ? "&quot;" : *s == '\'' ? "&#39;" : NULL;
        if (e) { memcpy(out + o, e, strlen(e)); o += strlen(e); }
        else out[o++] = *s;
    }
    answer_out(lb, fd, out, o);
}

void oca_loopback_answer(oca_loopback *lb, oca_loopback_outcome outcome, const char *why) {
    if (!lb || (lb->held < 0 && !lb->held_mem)) return;
    int fd = lb->held;
    lb->held = -1;
    lb->held_mem = 0;
    if (fd < 0) lb->page_len = 0;
    answer_out(lb, fd, PAGE_HEAD, sizeof PAGE_HEAD - 1);
    if (outcome == OCA_LOOPBACK_SIGNED_IN) {
        static const char B[] = "<h1 style=\"font-size:1.3em\" data-oc-result=\"signed-in\">You are signed in</h1>"
                                "<p>You can close this tab and go back to OpenChime.</p>";
        answer_out(lb, fd, B, sizeof B - 1);
    } else if (outcome == OCA_LOOPBACK_REFUSED) {
        static const char H[] = "<h1 style=\"font-size:1.3em\" data-oc-result=\"refused\">You are not signed in</h1><p>";
        static const char T[] = "</p><p>You can close this tab and go back to OpenChime.</p>";
        answer_out(lb, fd, H, sizeof H - 1);
        send_text(lb, fd, why && why[0] ? why : "The workspace did not accept this sign-in.");
        answer_out(lb, fd, T, sizeof T - 1);
    } else {
        static const char B[] = "<h1 style=\"font-size:1.3em\" data-oc-result=\"pending\">Go back to OpenChime</h1>"
                                "<p>You can close this tab. OpenChime shows how the sign-in went.</p>";
        answer_out(lb, fd, B, sizeof B - 1);
    }
    if (fd >= 0) ocn_closesock(fd);
}

int oca_loopback_take(oca_loopback *lb, const char *request, size_t len, char *query, size_t qcap) {
    if (!lb || !request || !query || qcap == 0 || len > REQ_MAX) return -1;
    breq *r = calloc(1, sizeof *r);
    if (!r) return -1;
    memcpy(r->buf, request, len);
    r->len = len;
    r->buf[len] = '\0';
    query[0] = '\0';
    int ours = parse_head(r) == 1 && r->len >= r->head_len + r->body_len ? classify(lb, r, query, qcap) : 0;
    oca_signin_wipe(r, sizeof *r);
    free(r);
    if (ours == 1) {
        oca_loopback_answer(lb, OCA_LOOPBACK_UNKNOWN, NULL);   /* an earlier tab, never answered */
        lb->held_mem = 1;
        lb->page_len = 0;
        lb->page[0] = '\0';
        return 1;
    }
    /* Anything else, a tunnelled page among it -- there is no daemon here to
     * carry it to -- is not found. */
    lb->page_len = 0;
    answer_out(lb, -1, PAGE_404, sizeof PAGE_404 - 1);
    return ours < 0 ? -1 : 0;
}

size_t oca_loopback_page(const oca_loopback *lb, char *out, size_t cap) {
    if (!lb || !out || !cap) return 0;
    size_t n = lb->page_len < cap - 1 ? lb->page_len : cap - 1;
    memcpy(out, lb->page, n);
    out[n] = '\0';
    return n;
}
