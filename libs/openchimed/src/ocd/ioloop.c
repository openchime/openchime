/* The daemon's I/O threads. See ioloop.h. */

#include "ocs/clock.h"
#include "ocd/ioloop.h"
#include "ocd/activity.h"
#include "ocw/framebuf.h"
#include "ocd/http.h"
#include "ocd/config.h"
#include "ocd/widget.h"
#include "ocd/appsocket.h"

#include "ocw/protocol.h"

#include <mbedtls/base64.h>
#include <mbedtls/sha1.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* One connection is read for at most this much per turn of its thread, and is
 * served again on the next, so one client streaming as fast as it can shares
 * the thread with the others (ARCH-22). */
#define IO_READ_BUDGET (256u * 1024u)
#define IO_MAX_FD      4096   /* as the event loop's table (netloop.c) */

/* `skip` bytes at the front are the transport's own (a WebSocket frame header,
 * the upgrade answer): written to the socket but not counted as the loop's
 * output, whose `written` the loop compares with what it sent. */
typedef struct io_chunk { struct io_chunk *next; size_t len, off, skip; uint8_t data[]; } io_chunk;

/* The largest WebSocket frame taken from a browser: a protocol frame and its
 * header, with room for an attachment chunk; anything larger is a peer that is
 * not ours. */
#define IO_WS_MAX_FRAME (OCW_MAX_FRAME_SIZE + 64u)

enum { S_PROXY, S_HOLD, S_HANDSHAKE, S_OPEN, S_DONE };

typedef struct {
    int         fd;
    uint64_t    conn_id;
    int         state;
    int         http;
    char        source[46];
    ocn_tls_conn tls;
    ocw_framebuf fb;
    io_chunk   *oh, *ot;         /* output, oldest first */
    size_t      queued;          /* bytes in the chunks, unwritten */
    uint64_t    written;         /* bytes written since the connection opened */
    int         above_soft;      /* queued was above OCD_IO_SOFT at the last report */
    int         paused, close_after;
    uint32_t    events;
    size_t      rb_left;
    uint64_t    rb_turn;
    int         resume;          /* on the resume list */
    int         plain;           /* no TLS: the health port's (ARCH-25) */
    char       *hin;             /* HTTP: the request so far */
    size_t      hlen, hcap;
    const ocd_http_route *route;  /* HTTP: its route, once the head is read */
    size_t      need;            /* HTTP: head + body, once the head is read */
    uint64_t    deadline;        /* HTTP: when an unfinished request is answered 408 */
    int         http_done;       /* HTTP: answered, or reported to the loop */
    uint64_t    stream_left;     /* HTTP, OCD_HTTP_STREAM: body bytes still to come */
    /* WebSocket (RFC 6455): after an upgrade on an OCD_HTTP_WS route the
     * connection carries the binary protocol inside binary frames -- the
     * browser client's only way onto the wire. `win` gathers frames as they
     * come; their payloads go into `fb` exactly as TLS plaintext does, and
     * every send is wrapped in a frame of its own. */
    int         ws;
    uint8_t    *win;
    size_t      wlen, wcap;
    ocd_io_event *closed_ev;      /* CLOSED, made at adoption so reporting it cannot fail */
} io_conn;

enum { C_ADOPT, C_ADOPT_PLAIN, C_SEND, C_PAUSE, C_PROCEED, C_CLOSE };
typedef struct io_cmd {
    int      kind;
    uint64_t conn_id;
    int      fd;
    int      flag;               /* ADOPT: via_proxy; SEND: close_after; PAUSE: paused */
    char     source[46];
    size_t   len;
    struct io_cmd *next;
    uint8_t  data[];
} io_cmd;

typedef struct {
    struct ocd_ioloop *io;
    pthread_t   th;
    int         started;
    int         ep, wake;
    pthread_mutex_t mu;
    io_cmd     *ch, *ct;
    io_conn   **conns;           /* by descriptor */
    uint8_t    *orphan;          /* by descriptor: adopted without memory for it; closed on CLOSE */
    uint64_t   *resume;          /* conn ids whose budget ran out */
    size_t      nresume;
    uint64_t    turn;
    uint64_t    next_sweep;      /* when unfinished HTTP requests are next checked */
    int         stop;
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    uint64_t    settle_want, settle_have;   /* the barrier asked for, and the last one reached */
#endif
} io_thread;

struct ocd_ioloop {
    int         n;
    int         threaded;    /* 0: no threads; ocd_ioloop_step does the one thread's work a turn at a time */
    io_thread  *t;
    ocn_tls_server *tls;
    const ocd_trusted_proxies *trusted;
    const ocd_http_site *tls_site, *plain_site;
    pthread_mutex_t emu;
    ocd_io_event *eh, *et;
    int         efd;
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    uint64_t    settle_n;
#endif
};

static uint64_t g_http_timeout_ms;   /* 0: OCD_HTTP_REQUEST_TIMEOUT_MS */

void ocd_ioloop_set_http_timeout_ms(uint64_t ms) {
    __atomic_store_n(&g_http_timeout_ms, ms, __ATOMIC_RELAXED);
}

static uint64_t http_timeout_ms(void) {
    uint64_t ms = __atomic_load_n(&g_http_timeout_ms, __ATOMIC_RELAXED);
    return ms ? ms : OCD_HTTP_REQUEST_TIMEOUT_MS;
}

static uint64_t mono_ms(void) { return ocs_clock_mono_ms(); }

/* --- events to the loop ----------------------------------------------------- */

static ocd_io_event *ev_new(ocd_io_kind kind, const io_conn *c, const uint8_t *data, size_t len) {
    ocd_io_event *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->kind = kind;
    e->conn_id = c->conn_id;
    e->fd = c->fd;
    if (len) {
        e->data = malloc(len);
        if (!e->data) { free(e); return NULL; }
        memcpy(e->data, data, len);
        e->len = len;
    }
    return e;
}

static void ev_post(ocd_ioloop *io, ocd_io_event *e) {
    if (!e) return;
    pthread_mutex_lock(&io->emu);
    if (io->et) io->et->next = e; else io->eh = e;
    io->et = e;
    pthread_mutex_unlock(&io->emu);
    uint64_t one = 1;
    ssize_t w = write(io->efd, &one, sizeof one); (void)w;
}

int ocd_ioloop_eventfd(const ocd_ioloop *io) { return io->efd; }

ocd_io_event *ocd_ioloop_next(ocd_ioloop *io) {
    pthread_mutex_lock(&io->emu);
    ocd_io_event *e = io->eh;
    if (e) { io->eh = e->next; if (!io->eh) io->et = NULL; e->next = NULL; }
    pthread_mutex_unlock(&io->emu);
    return e;
}

void ocd_io_event_free(ocd_io_event *e) {
    if (!e) return;
    free(e->data);
    free(e);
}

/* --- commands from the loop ------------------------------------------------- */

static io_thread *thread_of(ocd_ioloop *io, uint64_t conn_id) {
    return &io->t[conn_id % (uint64_t)io->n];
}

static int cmd_post(ocd_ioloop *io, io_cmd *c) {
    io_thread *t = thread_of(io, c->conn_id);
    pthread_mutex_lock(&t->mu);
    if (t->ct) t->ct->next = c; else t->ch = c;
    t->ct = c;
    pthread_mutex_unlock(&t->mu);
    uint64_t one = 1;
    ssize_t w = write(t->wake, &one, sizeof one); (void)w;
    return 0;
}

static io_cmd *cmd_new(int kind, uint64_t conn_id, int fd, size_t len) {
    io_cmd *c = calloc(1, sizeof *c + len);
    if (!c) return NULL;
    c->kind = kind; c->conn_id = conn_id; c->fd = fd; c->len = len;
    return c;
}

int ocd_ioloop_adopt(ocd_ioloop *io, int fd, uint64_t conn_id, const char *source, int via_proxy) {
    io_cmd *c = cmd_new(C_ADOPT, conn_id, fd, 0);
    if (!c) return -1;
    c->flag = via_proxy;
    snprintf(c->source, sizeof c->source, "%s", source ? source : "");
    return cmd_post(io, c);
}

int ocd_ioloop_adopt_plain(ocd_ioloop *io, int fd, uint64_t conn_id, const char *source) {
    io_cmd *c = cmd_new(C_ADOPT_PLAIN, conn_id, fd, 0);
    if (!c) return -1;
    snprintf(c->source, sizeof c->source, "%s", source ? source : "");
    return cmd_post(io, c);
}

int ocd_ioloop_send(ocd_ioloop *io, uint64_t conn_id, int fd, const uint8_t *buf, size_t len,
                   int close_after) {
    io_cmd *c = cmd_new(C_SEND, conn_id, fd, len);
    if (!c) return -1;
    if (len) memcpy(c->data, buf, len);
    c->flag = close_after;
    return cmd_post(io, c);
}

void ocd_ioloop_pause(ocd_ioloop *io, uint64_t conn_id, int fd, int paused) {
    io_cmd *c = cmd_new(C_PAUSE, conn_id, fd, 0);
    if (!c) return;
    c->flag = paused;
    cmd_post(io, c);
}

void ocd_ioloop_proceed(ocd_ioloop *io, uint64_t conn_id, int fd) {
    io_cmd *c = cmd_new(C_PROCEED, conn_id, fd, 0);
    if (c) cmd_post(io, c);
}

void ocd_ioloop_close(ocd_ioloop *io, uint64_t conn_id, int fd) {
    io_cmd *c = cmd_new(C_CLOSE, conn_id, fd, 0);
    if (!c) return;   /* cannot happen short of exhaustion; stop() closes what is left */
    cmd_post(io, c);
}

/* --- one connection --------------------------------------------------------- */

/* ---- what the threads read (ioloop.h) ---------------------------------------- */

static uint64_t g_read_bytes, g_read_turn_max;

/* `bytes` of plaintext read from one connection in one turn of its thread. */
static void note_read(uint64_t bytes) {
    __atomic_add_fetch(&g_read_bytes, bytes, __ATOMIC_RELAXED);
    uint64_t mx = __atomic_load_n(&g_read_turn_max, __ATOMIC_RELAXED);
    while (bytes > mx &&
           !__atomic_compare_exchange_n(&g_read_turn_max, &mx, bytes, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

void ocd_ioloop_read_stats(uint64_t *bytes, uint64_t *turn_max) {
    *bytes = __atomic_load_n(&g_read_bytes, __ATOMIC_RELAXED);
    *turn_max = __atomic_load_n(&g_read_turn_max, __ATOMIC_RELAXED);
}

void ocd_ioloop_read_stats_reset(void) {
    __atomic_store_n(&g_read_bytes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_read_turn_max, 0, __ATOMIC_RELAXED);
}

static void set_events(io_thread *t, io_conn *c) {
    uint32_t ev = 0;
    if (c->state != S_DONE && c->state != S_HOLD) {
        if (!c->paused || c->state != S_OPEN) ev |= EPOLLIN;
        if (c->queued) ev |= EPOLLOUT;
    }
    if (ev == c->events) return;
    struct epoll_event e; memset(&e, 0, sizeof e);
    e.events = ev; e.data.fd = c->fd;
    epoll_ctl(t->ep, c->events ? (ev ? EPOLL_CTL_MOD : EPOLL_CTL_DEL) : EPOLL_CTL_ADD, c->fd, &e);
    c->events = ev;
}

/* The connection is over from this side: stop watching it, say so once. The
 * socket stays open until the loop's CLOSE (ioloop.h). */
static void finish(io_thread *t, io_conn *c) {
    if (c->state == S_DONE) return;
    c->state = S_DONE;
    set_events(t, c);
    ev_post(t->io, c->closed_ev);
    c->closed_ev = NULL;
}

/* Report `e`, or finish the connection when it could not be made: an event
 * lost would be a frame missing from the middle of the stream. */
static int post_or_finish(io_thread *t, io_conn *c, ocd_io_event *e) {
    if (!e) { finish(t, c); return -1; }
    ev_post(t->io, e);
    return 0;
}

/* The connection's bytes, through TLS or, on the health port, straight off the
 * socket -- in TLS's terms either way, so the callers need not care which. */
static ocn_tls_status conn_read(io_conn *c, uint8_t *buf, size_t cap, size_t *n) {
    if (!c->plain) return ocn_tls_read(&c->tls, buf, cap, n);
    *n = 0;
    ssize_t r = recv(c->fd, buf, cap, 0);
    if (r > 0) { *n = (size_t)r; return OCN_TLS_OK; }
    if (r == 0) return OCN_TLS_CLOSED;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return OCN_TLS_WANT_READ;
    return OCN_TLS_ERROR;
}

static ocn_tls_status conn_write(io_conn *c, const uint8_t *buf, size_t len, size_t *n) {
    if (!c->plain) return ocn_tls_write(&c->tls, buf, len, n);
    *n = 0;
    ssize_t r = send(c->fd, buf, len, MSG_NOSIGNAL);
    if (r >= 0) { *n = (size_t)r; return OCN_TLS_OK; }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return OCN_TLS_WANT_WRITE;
    return OCN_TLS_ERROR;
}

static void flush(io_thread *t, io_conn *c);   /* below */

/* Queue `len` bytes to write, `skip` of them the transport's own (io_chunk). */
static int queue_raw(io_conn *c, const uint8_t *a, size_t alen, const uint8_t *b, size_t blen,
                     size_t skip) {
    io_chunk *k = malloc(sizeof *k + alen + blen);
    if (!k) return -1;
    k->next = NULL; k->len = alen + blen; k->off = 0; k->skip = skip;
    if (alen) memcpy(k->data, a, alen);
    if (blen) memcpy(k->data + alen, b, blen);
    if (c->ot) c->ot->next = k; else c->oh = k;
    c->ot = k;
    c->queued += k->len;
    if (c->queued > OCD_IO_SOFT) c->above_soft = 1;
    return 0;
}

/* A server-to-client WebSocket frame header (unmasked, FIN set) for a payload
 * of `len`; returns its length (2, 4 or 10). */
static size_t ws_header(uint8_t out[10], int opcode, size_t len) {
    out[0] = (uint8_t)(0x80 | (opcode & 0x0f));
    if (len < 126) { out[1] = (uint8_t)len; return 2; }
    if (len < 65536) { out[1] = 126; out[2] = (uint8_t)(len >> 8); out[3] = (uint8_t)len; return 4; }
    out[1] = 127;
    for (int i = 0; i < 8; i++) out[2 + i] = (uint8_t)((uint64_t)len >> (56 - 8 * i));
    return 10;
}

/* Queue one WebSocket frame carrying `data`. */
static int ws_queue(io_conn *c, int opcode, const uint8_t *data, size_t len) {
    uint8_t h[10];
    size_t hl = ws_header(h, opcode, len);
    return queue_raw(c, h, hl, data, len, hl);
}

/* Answer an HTTP connection here and finish it once the answer is written: a
 * route that touches no state, or a refusal. Nothing more is read from it. */
static void http_answer_ex(io_thread *t, io_conn *c, int status, const char *ctype,
                           const char *body, size_t blen, const char *extra) {
    c->http_done = 1;
    c->deadline = 0;
    free(c->hin); c->hin = NULL; c->hlen = c->hcap = 0;
    char head[OCD_HTTP_HEAD_MAX];
    size_t hl = ocd_http_head_ex(head, sizeof head, status, ctype, blen, extra);
    if (!hl || queue_raw(c, (const uint8_t *)head, hl, (const uint8_t *)body, blen, 0) != 0) {
        finish(t, c); return;
    }
    c->close_after = 1;
    flush(t, c);
}
/* A static route's answer: 304 to a request that already holds it, the gzip
 * copy to one that takes it, else the body (ocd_http_static_choose). */
static void static_answer(io_thread *t, io_conn *c, const ocd_http_route *rt, const ocd_http_req *req) {
    ocd_http_static_pick p;
    ocd_http_static_choose(rt, req, &p);
    c->http_done = 1;
    c->deadline = 0;
    char head[OCD_HTTP_HEAD_MAX];
    size_t hl = ocd_http_static_head(head, sizeof head, rt, &p);
    /* Before the request's buffer goes: `req` points into it. */
    free(c->hin); c->hin = NULL; c->hlen = c->hcap = 0;
    if (!hl || queue_raw(c, (const uint8_t *)head, hl, (const uint8_t *)p.body, p.len, 0) != 0) {
        finish(t, c); return;
    }
    c->close_after = 1;
    flush(t, c);
}
static void http_answer(io_thread *t, io_conn *c, int status, const char *ctype,
                        const char *body, size_t blen) {
    http_answer_ex(t, c, status, ctype, body, blen, NULL);
}


static void http_refuse(io_thread *t, io_conn *c, int status);   /* below */

/* The WebSocket opening handshake (RFC 6455 §4.2.2) on an OCD_HTTP_WS route: the
 * key answered with its accept value, the first subprotocol offered echoed
 * (a browser drops a connection whose offer went unanswered), and from the
 * next byte the connection is the binary protocol in frames. The loop hears
 * OPENED again, this time as a protocol peer, as it would for an oc/1 ALPN. */
static void ws_open(io_thread *t, io_conn *c, const ocd_http_req *req, int text) {
    /* `text`: 0 the protocol's, 1 the widget's, 2 an app's (Socket Mode). */
    int app = text == 2;
    if (app) text = 0;
    if (!req->upgrade_ws || !req->ws_key || req->ws_key_len == 0 || req->ws_key_len > 64 ||
        req->method_len != 3 || memcmp(req->method, "GET", 3) != 0) {
        http_refuse(t, c, 400); return;
    }
    /* The widget's: only from a site allowed to embed it. */
    if (text && (!req->origin || req->origin_len >= 256 ||
                 !ocd_widget_origin_allowed(ocd_config_get()->widget.origins, req->origin, req->origin_len))) {
        http_refuse(t, c, 403); return;
    }
    static const char GUID[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    unsigned char cat[64 + sizeof GUID], sha[20], acc[32];
    memcpy(cat, req->ws_key, req->ws_key_len);
    memcpy(cat + req->ws_key_len, GUID, sizeof GUID - 1);
    size_t olen = 0;
    if (mbedtls_sha1(cat, req->ws_key_len + sizeof GUID - 1, sha) != 0 ||
        mbedtls_base64_encode(acc, sizeof acc, &olen, sha, sizeof sha) != 0) {
        http_refuse(t, c, 500); return;
    }
    char head[OCD_HTTP_HEAD_MAX];
    int n = snprintf(head, sizeof head,
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: %.*s\r\n"
        "%s%.*s%s"
        "\r\n",
        (int)olen, acc,
        req->ws_proto ? "Sec-WebSocket-Protocol: " : "", (int)req->ws_proto_len,
        req->ws_proto ? req->ws_proto : "", req->ws_proto ? "\r\n" : "");
    if (n < 0 || (size_t)n >= sizeof head ||
        queue_raw(c, (const uint8_t *)head, (size_t)n, NULL, 0, (size_t)n) != 0) {
        finish(t, c); return;
    }
    /* The Host the page came from rides along: the loop checks a browser
     * sign-in's redirect against it (webapp.h). Taken before the request's
     * buffer, which it points into, is let go. */
    ocd_io_event *e = text ? ev_new(OCD_IO_OPENED, c, (const uint8_t *)req->origin, req->origin_len)
                    : app  ? ev_new(OCD_IO_OPENED, c, (const uint8_t *)req->path, req->path_len < 512 ? req->path_len : 0)
                           : ev_new(OCD_IO_OPENED, c, (const uint8_t *)req->host, req->host_len < 255 ? req->host_len : 0);
    /* `http` 2: the widget's, whose data is the site it came from; 3: an
     * app's, whose data is the path with its ticket. */
    if (e) { e->http = text ? 2 : app ? 3 : 0; memcpy(e->source, c->source, sizeof e->source); }
    c->http_done = 1;
    c->deadline = 0;
    free(c->hin); c->hin = NULL; c->hlen = c->hcap = 0;
    c->http = 0;
    c->ws = text ? 2 : app ? 3 : 1;
    if (post_or_finish(t, c, e) != 0) return;
    flush(t, c);
}

/* A WebSocket connection's bytes (RFC 6455 §5): frames gathered, a binary or
 * continuation frame's payload unmasked into the frame buffer as TLS plaintext
 * would be, a ping answered, a close or anything else the end. A client's
 * frames are masked, by the standard; one that is not is not a browser. */
static void ws_bytes(io_thread *t, io_conn *c, const uint8_t *chunk, size_t n) {
    if (c->wlen + n > c->wcap) {
        size_t nc = c->wcap ? c->wcap : 4096;
        while (nc < c->wlen + n) nc *= 2;
        if (nc > IO_WS_MAX_FRAME * 2) { finish(t, c); return; }
        uint8_t *g = realloc(c->win, nc);
        if (!g) { finish(t, c); return; }
        c->win = g; c->wcap = nc;
    }
    memcpy(c->win + c->wlen, chunk, n);
    c->wlen += n;
    for (;;) {
        ocd_ws_frame wf;
        int pr = ocd_ws_parse(c->win, c->wlen, IO_WS_MAX_FRAME, &wf);
        if (pr == OCD_WS_MORE) return;
        if (pr != OCD_WS_FRAME) { finish(t, c); return; }
        /* The protocol's frames delimit themselves: fragments are one stream,
         * so FIN is not read. */
        int op = wf.opcode;
        size_t len = wf.len, whole = wf.whole;
        const uint8_t *mask = c->win + wf.mask_off;
        uint8_t *payload = c->win + wf.payload_off;
        for (size_t i = 0; i < len; i++) payload[i] ^= mask[i & 3];
        if (c->ws >= 2 && (op == 0x0 || op == 0x1 || op == 0x2)) {
            /* The widget's and an app's: each message one whole text frame,
             * within its cap. */
            if (op != 0x1 || !wf.fin || len > (c->ws == 2 ? OCD_WIDGET_BODY_MAX : OCD_APPSOCK_MSG_MAX)) { finish(t, c); return; }
            if (post_or_finish(t, c, ev_new(OCD_IO_FRAME, c, payload, (size_t)len)) != 0) return;
        } else if (op == 0x2 || op == 0x0) {
            if (len && ocw_framebuf_push(&c->fb, payload, (size_t)len) != 0) { finish(t, c); return; }
            const uint8_t *frame; size_t flen; int r;
            while ((r = ocw_framebuf_next(&c->fb, &frame, &flen)) == 1)
                if (post_or_finish(t, c, ev_new(OCD_IO_FRAME, c, frame, flen)) != 0) return;
            if (r < 0) { finish(t, c); return; }
        } else if (op == 0x9) {
            if (ws_queue(c, 0xA, payload, (size_t)len) != 0) { finish(t, c); return; }
        } else if (op == 0xA) {
            /* a pong: nothing to do */
        } else {
            /* close (0x8), text (0x1) or an opcode we do not speak */
            finish(t, c); return;
        }
        memmove(c->win, c->win + whole, c->wlen - whole);
        c->wlen -= whole;
    }
}

static void http_refuse(io_thread *t, io_conn *c, int status) {
    size_t blen = 0;
    const char *b = ocd_http_error_body(status, &blen);
    http_answer(t, c, status, "text/plain", b, blen);
}

/* An HTTP connection's plaintext (ARCH-32): gathered until the head is whole,
 * then routed against its listener's site -- refused at once when no route
 * takes it or its declared body is over the route's limit, so nothing more is
 * buffered for it -- then gathered to the end of its body. A static route is
 * answered here; a loop route is reported as the parts the loop dispatches on.
 * What the peer sends after its request is not read. */
static ocd_io_event *req_event(io_conn *c, const ocd_http_req *req);

/* A streamed body's bytes, as they come, up to its declared end: each read is
 * one BODY event, and the sender has the request timeout again after each. */
static void stream_bytes(io_thread *t, io_conn *c, const uint8_t *chunk, size_t n) {
    if (n > c->stream_left) n = (size_t)c->stream_left;
    if (!n) return;
    c->stream_left -= n;
    c->deadline = c->stream_left ? mono_ms() + http_timeout_ms() : 0;
    post_or_finish(t, c, ev_new(OCD_IO_BODY, c, chunk, n));
}

static void http_bytes(io_thread *t, io_conn *c, const uint8_t *chunk, size_t n) {
    if (c->stream_left) { stream_bytes(t, c, chunk, n); return; }
    if (c->http_done) return;
    if (c->route && n > c->need - c->hlen) n = c->need - c->hlen;
    if (c->hlen + n > c->hcap) {
        size_t nc = c->hcap ? c->hcap : 4096;
        while (nc < c->hlen + n) nc *= 2;
        char *g = realloc(c->hin, nc);
        if (!g) { finish(t, c); return; }
        c->hin = g; c->hcap = nc;
    }
    memcpy(c->hin + c->hlen, chunk, n);
    c->hlen += n;

    ocd_http_req req;
    if (!c->route) {
        int pr = ocd_http_parse_head(c->hin, c->hlen, &req);
        if (pr == 0) return;                          /* not all here yet */
        if (pr < 0) { http_refuse(t, c, 400); return; }
        int status = 404;
        const ocd_http_route *rt = ocd_http_route_find(c->plain ? t->io->plain_site : t->io->tls_site,
                                                     &req, &status);
        if (!rt) { http_refuse(t, c, status); return; }
        if (req.content_length > rt->max_body) { http_refuse(t, c, 413); return; }
        c->route = rt;
        c->need = req.head_len + req.content_length;
        if (!c->plain) ocd_activity_request();     /* the health port's probes are no use of the workspace */
        if (rt->kind == OCD_HTTP_STREAM) {
            /* Reported now, without its body; what of the body came with the
             * head follows it, and the rest as it is read. */
            req.body = NULL; req.body_len = 0;
            ocd_io_event *e = req_event(c, &req);
            if (e) e->stream_len = req.content_length;
            c->http_done = 1;
            c->stream_left = req.content_length;
            c->deadline = c->stream_left ? mono_ms() + http_timeout_ms() : 0;
            size_t had = c->hlen - req.head_len;
            uint8_t *rest = NULL;
            if (had && !(rest = malloc(had))) { ocd_io_event_free(e); e = NULL; }
            else if (had) memcpy(rest, c->hin + req.head_len, had);
            free(c->hin); c->hin = NULL; c->hlen = c->hcap = 0;
            if (post_or_finish(t, c, e) != 0) { free(rest); return; }
            if (had) stream_bytes(t, c, rest, had);
            free(rest);
            return;
        }
    }
    if (c->hlen < c->need) return;                    /* the body is still coming */

    const ocd_http_route *rt = c->route;
    if (ocd_http_parse(c->hin, c->hlen, rt->max_body, &req) != 1) { http_refuse(t, c, 400); return; }
    if (rt->kind == OCD_HTTP_WS) { ws_open(t, c, &req, 0); return; }
    if (rt->kind == OCD_HTTP_WS_TEXT) { ws_open(t, c, &req, 1); return; }
    if (rt->kind == OCD_HTTP_WS_APP) { ws_open(t, c, &req, 2); return; }
    if (rt->kind == OCD_HTTP_STATIC) { static_answer(t, c, rt, &req); return; }
    if (rt->kind == OCD_HTTP_REDIRECT) {
        char loc[OCD_HTTP_HEAD_MAX / 2];
        snprintf(loc, sizeof loc, "Location: %s\r\nCache-Control: no-store\r\n", rt->body);
        http_answer_ex(t, c, 302, "text/plain", "", 0, loc);
        return;
    }

    c->http_done = 1;
    c->deadline = 0;
    ocd_io_event *e = req_event(c, &req);
    free(c->hin); c->hin = NULL; c->hlen = c->hcap = 0;
    post_or_finish(t, c, e);
}

/* The HTTP_REQ event for a parsed request: its parts, in the order ioloop.h
 * gives, copied out of the connection's buffer. NULL when out of memory. */
static ocd_io_event *req_event(io_conn *c, const ocd_http_req *rq) {
    const ocd_http_req req = *rq;
    size_t len = req.method_len + req.path_len + req.body_len + req.host_len + req.origin_len +
                 req.authorization_len + req.mcp_version_len + req.mcp_method_len + req.mcp_name_len + req.hook_time_len + req.hook_sig_len + req.idem_key_len;
    ocd_io_event *e = calloc(1, sizeof *e);
    if (e && len && !(e->data = malloc(len))) { free(e); e = NULL; }
    if (e) {
        e->kind = OCD_IO_HTTP_REQ; e->conn_id = c->conn_id; e->fd = c->fd;
        uint8_t *o = e->data;
        memcpy(o, req.method, req.method_len); o += req.method_len;
        memcpy(o, req.path, req.path_len);     o += req.path_len;
        if (req.body_len)   { memcpy(o, req.body, req.body_len);     o += req.body_len; }
        if (req.host_len)   { memcpy(o, req.host, req.host_len);     o += req.host_len; }
        if (req.origin_len) { memcpy(o, req.origin, req.origin_len); o += req.origin_len; }
        if (req.authorization_len) { memcpy(o, req.authorization, req.authorization_len); o += req.authorization_len; }
        if (req.mcp_version_len) { memcpy(o, req.mcp_version, req.mcp_version_len); o += req.mcp_version_len; }
        if (req.mcp_method_len)  { memcpy(o, req.mcp_method, req.mcp_method_len);   o += req.mcp_method_len; }
        if (req.mcp_name_len)    { memcpy(o, req.mcp_name, req.mcp_name_len);       o += req.mcp_name_len; }
        if (req.hook_time_len)   { memcpy(o, req.hook_time, req.hook_time_len);     o += req.hook_time_len; }
        if (req.hook_sig_len)    { memcpy(o, req.hook_sig, req.hook_sig_len);       o += req.hook_sig_len; }
        if (req.idem_key_len)    { memcpy(o, req.idem_key, req.idem_key_len);       o += req.idem_key_len; }
        e->len = len;
        e->method_len = req.method_len; e->path_len = req.path_len; e->body_len = req.body_len;
        e->host_len = req.host_len; e->origin_len = req.origin_len;
        e->auth_len = req.authorization_len; e->mcpv_len = req.mcp_version_len;
        e->mcpm_len = req.mcp_method_len; e->mcpn_len = req.mcp_name_len;
        e->htime_len = req.hook_time_len; e->hsig_len = req.hook_sig_len; e->idem_len = req.idem_key_len;
        e->is_json = req.is_json; e->is_form = req.is_form;
    }
    return e;
}

static void report_written(io_thread *t, io_conn *c) {
    ocd_io_event *e = ev_new(OCD_IO_WRITTEN, c, NULL, 0);
    if (e) e->written = c->written;
    ev_post(t->io, e);
}

/* Write what is queued, as far as the socket takes it. */
static void flush(io_thread *t, io_conn *c) {
    if (c->state != S_OPEN) return;
    size_t before = c->queued;
    while (c->oh) {
        io_chunk *k = c->oh;
        size_t n = 0;
        ocn_tls_status st = conn_write(c, k->data + k->off, k->len - k->off, &n);
        if (st == OCN_TLS_WANT_WRITE || st == OCN_TLS_WANT_READ) break;
        if (st != OCN_TLS_OK) { finish(t, c); return; }
        /* Counted as written: the loop's bytes, not the transport's own. */
        size_t off0 = k->off;
        k->off += n; c->queued -= n;
        size_t p0 = off0 > k->skip ? off0 - k->skip : 0, p1 = k->off > k->skip ? k->off - k->skip : 0;
        c->written += p1 - p0;
        if (k->off == k->len) { c->oh = k->next; if (!c->oh) c->ot = NULL; free(k); }
    }
    if (c->queued != before) {
        int crossed = c->above_soft && c->queued <= OCD_IO_SOFT;
        if (crossed || !c->queued) report_written(t, c);
        c->above_soft = c->queued > OCD_IO_SOFT;
    }
    if (!c->queued && c->close_after) finish(t, c);
}

/* Read what is there, within the turn's budget: frames to the loop, or an HTTP
 * connection's plaintext as it comes. */
static void read_some(io_thread *t, io_conn *c) {
    if (c->rb_turn != t->turn) { c->rb_turn = t->turn; c->rb_left = IO_READ_BUDGET; }
    uint64_t got_turn = 0;
    while (c->state == S_OPEN && !c->paused) {
        if (!c->rb_left) {
            if (!c->resume && t->nresume < IO_MAX_FD) { c->resume = 1; t->resume[t->nresume++] = c->conn_id; }
            break;
        }
        uint8_t chunk[OCW_READ_CHUNK];
        size_t n = 0;
        ocn_tls_status st = conn_read(c, chunk, sizeof chunk, &n);
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) break;
        if (st != OCN_TLS_OK || !n) { finish(t, c); break; }
        got_turn += n;
        c->rb_left = n < c->rb_left ? c->rb_left - n : 0;
        if (c->ws) { ws_bytes(t, c, chunk, n); continue; }
        if (c->http) { http_bytes(t, c, chunk, n); continue; }
        if (ocw_framebuf_push(&c->fb, chunk, n) != 0) { finish(t, c); break; }
        const uint8_t *frame; size_t flen; int r;
        while ((r = ocw_framebuf_next(&c->fb, &frame, &flen)) == 1)
            if (post_or_finish(t, c, ev_new(OCD_IO_FRAME, c, frame, flen)) != 0) break;
        if (r < 0) { finish(t, c); break; }
    }
    if (got_turn) note_read(got_turn);
}

static void service(io_thread *t, io_conn *c, uint32_t events) {
    if (c->state == S_DONE) return;
    if (c->state == S_PROXY) {
        /* Peek, so nothing is taken from the socket until the whole header is
         * there; then take exactly the header, and TLS starts on the byte after
         * it. A trusted peer that sends anything else is misconfigured, and
         * guessing would mean either trusting a header that is not one or
         * feeding one to TLS. */
        uint8_t hdr[OCD_PROXY_V2_MAX];
        ssize_t got = recv(c->fd, hdr, sizeof hdr, MSG_PEEK);
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
        if (got <= 0) { finish(t, c); return; }
        char real[46];
        long hl = ocd_proxy_v2_parse(hdr, (size_t)got, real);
        if (hl == 0) return;                          /* not all here yet */
        if (hl < 0 || recv(c->fd, hdr, (size_t)hl, 0) != hl) { finish(t, c); return; }
        if (real[0]) snprintf(c->source, sizeof c->source, "%s", real);
        /* The loop counts connections by the client the header names, and may
         * refuse this one: wait for its word before spending a handshake. */
        c->state = S_HOLD;
        ocd_io_event *e = ev_new(OCD_IO_SOURCE, c, NULL, 0);
        if (e) memcpy(e->source, c->source, sizeof e->source);
        ev_post(t->io, e);
        set_events(t, c);
        return;
    }
    if (c->state == S_HOLD) return;
    if (c->state == S_HANDSHAKE) {
        ocn_tls_status st = ocn_tls_handshake(&c->tls);
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) {
            uint32_t want = st == OCN_TLS_WANT_READ ? EPOLLIN : EPOLLOUT;
            if (want != c->events) {
                struct epoll_event e; memset(&e, 0, sizeof e);
                e.events = want; e.data.fd = c->fd;
                epoll_ctl(t->ep, EPOLL_CTL_MOD, c->fd, &e);
                c->events = want;
            }
            return;
        }
        if (st != OCN_TLS_OK) { finish(t, c); return; }
        const char *alpn = ocn_tls_alpn_selected(&c->tls);
        /* An ACME validation (RFC 8737) is the handshake and nothing after it:
         * the CA has seen the challenge certificate, and the connection ends
         * here, never reaching the loop as a client of either kind. */
        if (alpn && strcmp(alpn, OCN_TLS_ALPN_ACME) == 0) { finish(t, c); return; }
        c->state = S_OPEN;
        /* ALPN demux (ARCH-54): a peer that did not negotiate oc/1 is an HTTP
         * client -- a webhook sender (ARCH-32). */
        c->http = !alpn || strcmp(alpn, OCW_ALPN_PROTO) != 0;
        if (c->http) c->deadline = mono_ms() + http_timeout_ms();
        ocd_io_event *e = ev_new(OCD_IO_OPENED, c, NULL, 0);
        if (e) { e->http = c->http; memcpy(e->source, c->source, sizeof e->source); }
        ev_post(t->io, e);
        events |= EPOLLIN;   /* mbedTLS may already hold application data */
    }
    if (c->state == S_OPEN && (events & (EPOLLIN | EPOLLHUP | EPOLLERR))) read_some(t, c);
    if (c->state == S_OPEN) flush(t, c);
    set_events(t, c);
}

static void conn_free(io_thread *t, io_conn *c) {
    if (c->events) epoll_ctl(t->ep, EPOLL_CTL_DEL, c->fd, NULL);
    for (io_chunk *k = c->oh, *n; k; k = n) { n = k->next; free(k); }
    if (!c->plain) ocn_tls_conn_free(&c->tls);
    ocw_framebuf_free(&c->fb);
    free(c->hin);
    free(c->win);
    ocd_io_event_free(c->closed_ev);
    close(c->fd);
    t->conns[c->fd] = NULL;
    free(c);
}

static void apply(io_thread *t, io_cmd *m) {
    if (m->fd < 0 || m->fd >= IO_MAX_FD) return;
    io_conn *c = t->conns[m->fd];
    if (m->kind == C_ADOPT || m->kind == C_ADOPT_PLAIN) {
        if (c) return;   /* cannot happen: a descriptor is adopted once until closed */
        c = calloc(1, sizeof *c);
        if (c) { c->fd = m->fd; c->conn_id = m->conn_id; }
        if (!c || !(c->closed_ev = ev_new(OCD_IO_CLOSED, c, NULL, 0))) {
            /* Without memory for the connection the loop is still told it is
             * over, and closes the socket as it closes every other. */
            free(c);
            t->orphan[m->fd] = 1;
            ocd_io_event *e = calloc(1, sizeof *e);
            if (e) { e->kind = OCD_IO_CLOSED; e->conn_id = m->conn_id; e->fd = m->fd; }
            ev_post(t->io, e);
            return;
        }
        snprintf(c->source, sizeof c->source, "%s", m->source);
        c->plain = m->kind == C_ADOPT_PLAIN;
        c->state = c->plain ? S_OPEN : m->flag ? S_PROXY : S_HANDSHAKE;
        t->conns[m->fd] = c;
        int one = 1;
        setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        if (ocw_framebuf_init(&c->fb) != 0 ||
            (!c->plain && ocn_tls_conn_init(&c->tls, &t->io->tls->conf, c->fd) != 0)) {
            finish(t, c);
            return;
        }
        if (c->plain) {
            /* Nothing to negotiate: open, and HTTP, from the first byte. */
            c->http = 1;
            c->deadline = mono_ms() + http_timeout_ms();
            ocd_io_event *e = ev_new(OCD_IO_OPENED, c, NULL, 0);
            if (e) { e->http = 1; memcpy(e->source, c->source, sizeof e->source); }
            ev_post(t->io, e);
        }
        set_events(t, c);
        return;
    }
    if (!c && m->kind == C_CLOSE && t->orphan[m->fd]) { t->orphan[m->fd] = 0; close(m->fd); return; }
    if (!c || c->conn_id != m->conn_id) return;   /* already closed: a stale command */
    if (m->kind == C_SEND) {
        if (c->state == S_DONE) return;
        if (m->len) {
            /* On a WebSocket, each send is one binary frame (ws_queue). */
            int rc = c->ws ? ws_queue(c, c->ws >= 2 ? 0x1 : 0x2, m->data, m->len)
                           : queue_raw(c, m->data, m->len, NULL, 0, 0);
            if (rc != 0) { finish(t, c); return; }
        }
        if (m->flag) c->close_after = 1;
        flush(t, c);
        set_events(t, c);
    } else if (m->kind == C_PAUSE) {
        int was = c->paused;
        c->paused = m->flag;
        /* A streamed body's sender is timed from when it may send again. */
        if (was && !c->paused && c->stream_left) c->deadline = mono_ms() + http_timeout_ms();
        if (was && !c->paused && c->state == S_OPEN && !c->resume && t->nresume < IO_MAX_FD) {
            /* Decrypted bytes may be waiting inside TLS, where epoll cannot see them. */
            c->resume = 1;
            t->resume[t->nresume++] = c->conn_id;
        }
        set_events(t, c);
    } else if (m->kind == C_PROCEED) {
        if (c->state != S_HOLD) return;
        c->state = S_HANDSHAKE;
        set_events(t, c);
        service(t, c, EPOLLIN);
    } else if (m->kind == C_CLOSE) {
        flush(t, c);
        conn_free(t, c);
    }
}

static void drain_commands(io_thread *t) {
    uint64_t cnt;
    while (read(t->wake, &cnt, sizeof cnt) > 0) {}
    pthread_mutex_lock(&t->mu);
    io_cmd *m = t->ch;
    t->ch = t->ct = NULL;
    pthread_mutex_unlock(&t->mu);
    while (m) {
        io_cmd *n = m->next;
        apply(t, m);
        free(m);
        m = n;
    }
}

static io_conn *find_conn(io_thread *t, uint64_t conn_id) {
    /* The resume list is short and rare; a walk is fine. */
    for (int fd = 0; fd < IO_MAX_FD; fd++)
        if (t->conns[fd] && t->conns[fd]->conn_id == conn_id) return t->conns[fd];
    return NULL;
}

/* An HTTP request not whole by its deadline is answered 408: a peer that
 * connects and sends nothing, or dribbles, must not hold a connection. */
static void sweep_http(io_thread *t) {
    uint64_t now = mono_ms();
    if (now < t->next_sweep) return;
    t->next_sweep = now + 250;
    for (int fd = 0; fd < IO_MAX_FD; fd++) {
        io_conn *c = t->conns[fd];
        if (!c || !c->http || c->state != S_OPEN || !c->deadline || now < c->deadline) continue;
        /* A streamed body gone quiet while it is read: the loop has the
         * request, and hears of its end as CLOSED. */
        if (c->stream_left) { if (!c->paused) { finish(t, c); set_events(t, c); } continue; }
        if (c->http_done) continue;
        http_refuse(t, c, 408);
        set_events(t, c);
    }
}

/* One turn of a thread: what epoll reports within `wait_ms` (0: what is ready
 * now), commands included, then the connections whose read budget ran out last
 * turn, then the HTTP deadlines. How many connections and commands were
 * served. */
static int io_turn(io_thread *t, int wait_ms) {
    struct epoll_event evs[64];
    int n = epoll_wait(t->ep, evs, 64, t->nresume ? 0 : wait_ms);
    t->turn++;
    size_t nr = t->nresume;
    uint64_t *ids = NULL;
    if (nr && (ids = malloc(nr * sizeof *ids)) != NULL) {
        memcpy(ids, t->resume, nr * sizeof *ids);
        t->nresume = 0;
    } else {
        nr = 0;
    }
    int served = 0;
    for (int i = 0; i < n; i++) {
        int fd = evs[i].data.fd;
        if (fd == t->wake) { drain_commands(t); served++; continue; }
        if (fd < 0 || fd >= IO_MAX_FD || !t->conns[fd]) continue;
        service(t, t->conns[fd], evs[i].events);
        served++;
    }
    for (size_t k = 0; k < nr; k++) {
        io_conn *c = find_conn(t, ids[k]);
        if (!c) continue;
        c->resume = 0;
        service(t, c, EPOLLIN);
        served++;
    }
    free(ids);
    sweep_http(t);
    return served;
}

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* Turns until one finds nothing, the HTTP deadlines looked at in each. */
static void settle(io_thread *t, uint64_t want) {
    do t->next_sweep = 0; while (io_turn(t, 0) != 0 || t->nresume);
    __atomic_store_n(&t->settle_have, want, __ATOMIC_RELEASE);
    uint64_t one = 1;
    ssize_t w = write(t->io->efd, &one, sizeof one); (void)w;
}

uint64_t ocd_ioloop_settle_harness(ocd_ioloop *io) {
    if (!io || !io->threaded) return 0;
    uint64_t n = ++io->settle_n, one = 1;
    for (int i = 0; i < io->n; i++) {
        __atomic_store_n(&io->t[i].settle_want, n, __ATOMIC_RELEASE);
        ssize_t w = write(io->t[i].wake, &one, sizeof one); (void)w;
    }
    return n;
}

int ocd_ioloop_settled_harness(ocd_ioloop *io, uint64_t n) {
    if (!io || !io->threaded) return 1;
    for (int i = 0; i < io->n; i++)
        if (__atomic_load_n(&io->t[i].settle_have, __ATOMIC_ACQUIRE) < n) return 0;
    pthread_mutex_lock(&io->emu);
    int none = io->eh == NULL;
    pthread_mutex_unlock(&io->emu);
    return none;
}
#endif

static void *io_main(void *p) {
    io_thread *t = p;
    while (!__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)) {
        io_turn(t, 500);
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
        uint64_t want = __atomic_load_n(&t->settle_want, __ATOMIC_ACQUIRE);
        if (want != t->settle_have) settle(t, want);
#endif
    }
    return NULL;
}

int ocd_ioloop_step(ocd_ioloop *io) {
    if (!io || io->threaded) return 0;
    return io_turn(&io->t[0], 0);
}

ocd_ioloop *ocd_ioloop_start(int nthreads, ocn_tls_server *tls, const ocd_trusted_proxies *trusted,
                           const ocd_http_site *tls_site, const ocd_http_site *plain_site) {
    int threaded = nthreads > 0;
    if (nthreads < 1) nthreads = 1;
    ocd_ioloop *io = calloc(1, sizeof *io);
    if (!io) return NULL;
    io->n = nthreads;
    io->threaded = threaded;
    io->tls = tls;
    io->trusted = trusted;
    io->tls_site = tls_site;
    io->plain_site = plain_site;
    pthread_mutex_init(&io->emu, NULL);
    io->efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    io->t = calloc((size_t)nthreads, sizeof *io->t);
    if (io->efd < 0 || !io->t) { ocd_ioloop_stop(io); return NULL; }
    for (int i = 0; i < nthreads; i++) { io->t[i].ep = -1; io->t[i].wake = -1; }
    for (int i = 0; i < nthreads; i++) {
        io_thread *t = &io->t[i];
        t->io = io;
        pthread_mutex_init(&t->mu, NULL);
        t->ep = epoll_create1(EPOLL_CLOEXEC);
        t->wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        t->conns = calloc(IO_MAX_FD, sizeof *t->conns);
        t->resume = calloc(IO_MAX_FD, sizeof *t->resume);
        t->orphan = calloc(IO_MAX_FD, 1);
        if (t->ep < 0 || t->wake < 0 || !t->conns || !t->resume || !t->orphan) { ocd_ioloop_stop(io); return NULL; }
        struct epoll_event e; memset(&e, 0, sizeof e);
        e.events = EPOLLIN; e.data.fd = t->wake;
        epoll_ctl(t->ep, EPOLL_CTL_ADD, t->wake, &e);
        if (!threaded) continue;
        if (pthread_create(&t->th, NULL, io_main, t) != 0) { ocd_ioloop_stop(io); return NULL; }
        t->started = 1;
    }
    return io;
}

void ocd_ioloop_stop(ocd_ioloop *io) {
    if (!io) return;
    for (int i = 0; io->t && i < io->n; i++) {
        io_thread *t = &io->t[i];
        if (t->started) {
            __atomic_store_n(&t->stop, 1, __ATOMIC_RELEASE);
            uint64_t one = 1;
            ssize_t w = write(t->wake, &one, sizeof one); (void)w;
            pthread_join(t->th, NULL);
        }
        for (io_cmd *m = t->ch, *n; m; m = n) {
            n = m->next;
            if ((m->kind == C_ADOPT || m->kind == C_ADOPT_PLAIN) && (!t->conns || !t->conns[m->fd]))
                close(m->fd);
            free(m);
        }
        for (int fd = 0; t->conns && fd < IO_MAX_FD; fd++)
            if (t->conns[fd]) conn_free(t, t->conns[fd]);
        free(t->conns);
        free(t->resume);
        free(t->orphan);
        if (t->ep >= 0) close(t->ep);
        if (t->wake >= 0) close(t->wake);
        if (t->io) pthread_mutex_destroy(&t->mu);
    }
    for (ocd_io_event *e = io->eh, *n; e; e = n) { n = e->next; ocd_io_event_free(e); }
    if (io->efd >= 0) close(io->efd);
    pthread_mutex_destroy(&io->emu);
    free(io->t);
    free(io);
}
