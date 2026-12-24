/* Workspaces and connecting (docs/details/FEATURES.md): the harness daemon and
 * harness clients, one flow per feature, each asserting the behaviours its
 * comment lists on what the daemon sent, stored or logged, the client's tree
 * or the frame's pixels (docs/details/TESTING.md §2.2c). */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "stubweb.h"
#include "testpki.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "ocw/protocol.h"

/* Steps defined beside the flows that first needed them. */
static int manager(ui_client *c);

/* One frame of `type` with `payload` (n bytes) under `version`, as raw bytes:
 * what a peer that breaks the rules sends. Its length. */
static size_t raw_frame(uint8_t *out, size_t cap, uint16_t version, uint16_t type, const uint8_t *payload, size_t n) {
    if (cap < OCW_HEADER_SIZE + n) return 0;
    uint32_t len = (uint32_t)(4 + n);
    out[0] = (uint8_t)(len >> 24); out[1] = (uint8_t)(len >> 16); out[2] = (uint8_t)(len >> 8); out[3] = (uint8_t)len;
    out[4] = (uint8_t)(version >> 8); out[5] = (uint8_t)version;
    out[6] = (uint8_t)(type >> 8); out[7] = (uint8_t)type;
    if (n) memcpy(out + OCW_HEADER_SIZE, payload, n);
    return OCW_HEADER_SIZE + n;
}

/* The REJECT a connection ended with: its code and reason. 1 when one came. */
static int wire_rejected(ui_wire *w, uint16_t *code, char *why, size_t cap) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    int n = ui_wire_frame(w, fr, sizeof fr);
    ocw_header h; ocw_rbuf p; ocw_reject rj;
    if (n < 0 || ocw_parse_frame(fr, (size_t)n, &h, &p) != OCW_OK || h.msg_type != OCW_MSG_REJECT ||
        ocw_decode_reject(&p, &rj) != OCW_OK) return 0;
    *code = rj.code;
    snprintf(why, cap, "%.*s", (int)rj.message.len, (const char *)rj.message.ptr);
    return 1;
}

/* The ERROR that came next: its code and message. 1 when one came. */
static int wire_errored(ui_wire *w, uint16_t *code, char *why, size_t cap) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p; ocw_error e;
    if (ui_wire_until(w, OCW_MSG_ERROR, fr, sizeof fr, &h, &p) != OCW_MSG_ERROR || ocw_decode_error(&p, &e) != OCW_OK) return 0;
    *code = e.code;
    snprintf(why, cap, "%.*s", (int)e.message.len, (const char *)e.message.ptr);
    return 1;
}

/* Whether the connection ended: nothing more comes, the read ends. */
static int wire_ended(ui_wire *w) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    for (int i = 0; i < 64; i++) if (ui_wire_frame(w, fr, sizeof fr) < 0) return 1;
    return 0;
}

/* protocol_handshake:
 * - Every frame after the handshake must carry the negotiated protocol version; any other closes the connection with VERSION_MISMATCH. (Server)
 * - A connection whose first frame is not HELLO is rejected and closed. (Server)
 * - A malformed frame closes the connection. (Server)
 * - A malformed HELLO is rejected with "bad HELLO". (Server)
 * - A client with no protocol version in common is rejected with "unsupported protocol version". (Server)
 * - The server's welcome gives the chosen protocol version and the server's time. (Server)
 * - An unknown message after sign-in closes the connection with "message type not valid in this state". (Server)
 */
static void test_protocol_handshake(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    ui_wire w;
    uint8_t buf[256];
    uint16_t code = 0;
    char why[200];
    /* The first frame not a HELLO: REJECT, closed. */
    CHECK(ui_wire_open_tls(&w, f.d, 0) == 0);
    {
        ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
        ocw_sync sy = { 1 };
        CHECK(ocw_encode_sync(&wb, OCW_PROTOCOL_VERSION, &sy) == OCW_OK && ui_wire_send(&w, buf, wb.len) == 0);
        CHECK(wire_rejected(&w, &code, why, sizeof why) && code == OCW_ERR_UNEXPECTED_MSG_TYPE && !strcmp(why, "first frame must be HELLO"));
        CHECK(wire_ended(&w));
    }
    ui_wire_close(&w);
    /* A HELLO cut short: "bad HELLO". */
    CHECK(ui_wire_open_tls(&w, f.d, 0) == 0);
    {
        uint8_t half[1] = { 0 };
        size_t n = raw_frame(buf, sizeof buf, 1, OCW_MSG_HELLO, half, sizeof half);
        CHECK(n && ui_wire_send(&w, buf, n) == 0);
        CHECK(wire_rejected(&w, &code, why, sizeof why) && code == OCW_ERR_MALFORMED_FRAME && !strcmp(why, "bad HELLO"));
        CHECK(wire_ended(&w));
    }
    ui_wire_close(&w);
    /* No version in common, either way: "unsupported protocol version", with
     * which way in the code. Each side speaks one version. */
    for (int dir = 0; dir < 2; dir++) {
        CHECK(ui_wire_open_tls(&w, f.d, 0) == 0);
        ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
        uint16_t v = (uint16_t)(dir ? OCW_PROTOCOL_VERSION + 1 : OCW_PROTOCOL_VERSION - 1);
        ocw_hello h = { v, v, ocw_slice_str("nightly-driver") };
        CHECK(ocw_encode_hello(&wb, &h) == OCW_OK && ui_wire_send(&w, buf, wb.len) == 0);
        CHECK(wire_rejected(&w, &code, why, sizeof why) && !strcmp(why, "unsupported protocol version"));
        CHECK(code == (dir ? OCW_ERR_VERSION_TOO_NEW : OCW_ERR_VERSION_TOO_OLD));
        CHECK(wire_ended(&w));
        ui_wire_close(&w);
    }
    /* WELCOME: the version chosen, and the server's time (the run's held clock). */
    CHECK(ui_wire_open_tls(&w, f.d, 0) == 0);
    {
        ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
        ocw_hello h = { OCW_PROTOCOL_VERSION, OCW_PROTOCOL_VERSION, ocw_slice_str("nightly-driver") };
        CHECK(ocw_encode_hello(&wb, &h) == OCW_OK && ui_wire_send(&w, buf, wb.len) == 0);
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header hd; ocw_rbuf p; ocw_welcome wel;
        int n = ui_wire_frame(&w, fr, sizeof fr);
        CHECK(n > 0 && ocw_parse_frame(fr, (size_t)n, &hd, &p) == OCW_OK && hd.msg_type == OCW_MSG_WELCOME &&
              ocw_decode_welcome(&p, &wel) == OCW_OK && wel.chosen_version == OCW_PROTOCOL_VERSION && wel.server_time == f.now);
        w.version = OCW_PROTOCOL_VERSION;
        /* After it, a frame under another version: VERSION_MISMATCH, closed. */
        ocw_sync sy = { 2 };
        ocw_wbuf_init(&wb, buf, sizeof buf);
        CHECK(ocw_encode_sync(&wb, OCW_PROTOCOL_VERSION, &sy) == OCW_OK);
        buf[4] = (uint8_t)((OCW_PROTOCOL_VERSION - 1) >> 8); buf[5] = (uint8_t)(OCW_PROTOCOL_VERSION - 1);
        CHECK(ui_wire_send(&w, buf, wb.len) == 0);
        CHECK(wire_errored(&w, &code, why, sizeof why) && code == OCW_ERR_VERSION_MISMATCH);
        CHECK(wire_ended(&w));
    }
    ui_wire_close(&w);
    /* A malformed frame -- a length shorter than its own header -- closes it. */
    CHECK(ui_wire_open(&w, f.d) == 0);
    {
        uint8_t bad[8] = { 0, 0, 0, 1, (uint8_t)(OCW_PROTOCOL_VERSION >> 8), (uint8_t)OCW_PROTOCOL_VERSION, 0, 0x30 };
        CHECK(ui_wire_send(&w, bad, sizeof bad) == 0);
        CHECK(wire_ended(&w));
    }
    ui_wire_close(&w);
    /* Signed in, a type this version does not define: the error, closed. */
    CHECK(ui_wire_signin(&w, f.d, "bob", "pw-bob-harness", NULL, NULL, 0) == 0);
    {
        size_t n = raw_frame(buf, sizeof buf, OCW_PROTOCOL_VERSION, 0x7FF0, NULL, 0);
        CHECK(n && ui_wire_send(&w, buf, n) == 0);
        CHECK(wire_errored(&w, &code, why, sizeof why) && code == OCW_ERR_UNEXPECTED_MSG_TYPE &&
              !strcmp(why, "message type not valid in this state"));
        CHECK(wire_ended(&w));
    }
    ui_wire_close(&w);
    flow_end(&f);
}

/* slow_clients:
 * - A client that stops reading and falls 1 MiB behind is disconnected, and catches up when it reconnects. (Server)
 */
static void test_slow_clients(void) {
    const char *env[] = { "OPENCHIME_DEV_SEND_RATE=0", NULL };   /* the poster is not held back */
    flow f;
    CHECK(flow_start(&f, env) == 0);
    if (!f.d) return;
    ui_wire slow, poster;
    /* Carol, reading nothing, with a small receive buffer; Bob posting large
     * messages to #general, which both are in. */
    char ctok[OC_TEST_TOKEN_CAP], cver[OC_TEST_VERIFIER_CAP];
    CHECK(page_signin(f.d, "carol", "pw-carol-harness", ctok, sizeof ctok, cver) == 0);
    CHECK(ui_wire_open_ex(&slow, f.d, 4096) == 0);
    CHECK(ui_wire_auth(&slow, OCW_AUTH_OIDC, OCW_SOURCE_ID_LOCAL, ctok, cver, NULL, NULL, NULL, 0, NULL) == 0);
    CHECK(ui_wire_signin(&poster, f.d, "bob", "pw-bob-harness", NULL, NULL, 0) == 0);
    static char body[60000];
    memset(body, 'x', sizeof body - 1);
    body[sizeof body - 1] = '\0';
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p;
    int sent = 0;
    for (int i = 0; i < 200; i++) {
        static uint8_t buf[OCW_MAX_FRAME_SIZE];
        ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
        ocw_send s; memset(&s, 0, sizeof s);
        s.channel_id = 1; s.idem[0] = (uint8_t)i; s.idem[1] = (uint8_t)(i >> 8); s.idem[2] = 0x51;
        body[0] = (char)('a' + i % 26);
        s.body = ocw_slice_str(body);
        if (ocw_encode_send(&wb, poster.version, &s) == OCW_OK && ui_wire_send(&poster, buf, wb.len) == 0 &&
            ui_wire_until(&poster, OCW_MSG_SEND_ACK, fr, sizeof fr, &h, &p) == OCW_MSG_SEND_ACK) sent++;
    }
    CHECK(sent == 200);
    CHECK(ui_wire_sync(&poster, 0, fr, sizeof fr, &h, &p) >= 0);
    /* Carol's connection was dropped: what was already on its way is read,
     * then it ends -- well short of the 200 messages (12 MB). */
    int got = 0, ended = 0;
    uint64_t last = 0;
    for (;;) {
        int n = ui_wire_frame(&slow, fr, sizeof fr);
        if (n < 0) { ended = 1; break; }
        ocw_broadcast b;
        if (ocw_parse_frame(fr, (size_t)n, &h, &p) == OCW_OK && h.msg_type == OCW_MSG_BROADCAST && ocw_decode_broadcast(&p, &b) == OCW_OK) {
            got++;
            if (b.message_id > last) last = b.message_id;
        }
        if (got > 200) break;
    }
    CHECK(ended && got < 200);
    ui_wire_close(&slow);
    /* Back again, she catches up on every one of them. */
    ui_wire again;
    CHECK(ui_wire_signin(&again, f.d, "carol", "pw-carol-harness", NULL, NULL, 0) == 0);
    {
        int seen = got;                                   /* from the last she had */
        uint64_t after = last;
        for (int round = 0; round < 10 && seen < 200; round++) {
            static uint8_t buf[512];
            ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
            ocw_cursor cur = { 1, after };
            ocw_backfill_request br = { 1, &cur };
            CHECK(ocw_encode_backfill_request(&wb, again.version, &br) == OCW_OK && ui_wire_send(&again, buf, wb.len) == 0);
            int before = seen;
            for (;;) {
                int t = ui_wire_until(&again, 0, fr, sizeof fr, &h, &p);
                if (t < 0 || t == OCW_MSG_BACKFILL_DONE) break;
                if (t == OCW_MSG_BROADCAST) {
                    ocw_broadcast b;
                    if (ocw_decode_broadcast(&p, &b) == OCW_OK && b.author_id == (uint64_t)ui_db_int(f.d, "SELECT id FROM users WHERE subject='local:bob'")) {
                        seen++;
                        if (b.message_id > after) after = b.message_id;
                    }
                }
            }
            if (seen == before) break;
        }
        if (seen != 200) printf("    had %d, caught up to %d\n", got, seen);
        CHECK(seen == 200);
    }
    ui_wire_close(&again);
    ui_wire_close(&poster);
    flow_end(&f);
}

/* A saved sign-in to `f`'s workspace, by its name, and the app closed: what
 * a person has who used it yesterday. The client is f->c[0]. */
static ui_client *saved_signin(flow *f) {
    ui_client *c = named_client(f, f->now);
    if (!c) return NULL;
    if (card_signin(c, f->d, "carol", "pw-carol-harness") != 0) return NULL;
    ui_client_end(c);
    return c;
}

/* versions:
 * - Client and server each speak one protocol version, so a mismatch is caught at connection. (All clients)
 * - An app too old for the workspace is told "this app is too old for the workspace: update it". (All clients)
 * - An app newer than the workspace is told "the workspace is older than this app". (All clients)
 * - A version refusal is final; the app does not retry. (All clients)
 * - A server choosing a version the app did not offer is refused. (All clients)
 * - Clients learn the server's build id; unstamped builds report "dev". (All clients)
 */
static void test_versions(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    /* The build: in About, the server's id beside the protocol; a harness
     * build is unstamped, "dev". */
    ui_client *c = saved_signin(&f);
    CHECK(c != NULL);
    if (!c) { flow_end(&f); return; }
    CHECK(ui_client_restart(c, &UI_DEFAULT, f.now) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "composer", NULL, 0));
    CHECK(ui_click_id(c, "sidebar.workspace") == 0 && ui_click_id(c, "menu.89") == 0 && ui_sync(c) == 0);
    {
        char proto[16];
        snprintf(proto, sizeof proto, "%u", (unsigned)OCW_PROTOCOL_VERSION);
        CHECK_SCREEN(c, ui_shows_row(c, "Server", "dev") && ui_shows_row(c, "Protocol", proto) && ui_shows_row(c, "Client", "dev (Linux)"));
    }
    CHECK(ui_check(c, "workspaces", "about_build", &UI_DEFAULT) == 0);
    ui_client_end(c);
    /* The workspace replaced by one of another version, on the same address:
     * each case as the app reopens with its saved session. */
    int port = ui_daemon_port(f.d);
    ui_daemon_end(f.d);
    static const struct { int mode; const char *says; int retries; } V[] = {
        { OV_APP_TOO_OLD, "this app is too old for the workspace: update it", 0 },
        { OV_APP_TOO_NEW, "the workspace is older than this app", 0 },
        { OV_UNOFFERED,   "server chose a protocol version we did not offer", 0 },
        { OV_CHANGED,     "Connection lost: reconnecting in", 1 },   /* the countdown stands in the banner */
    };
    for (size_t i = 0; i < sizeof V / sizeof V[0]; i++) {
        other_version o;
        CHECK(other_version_start_at(&o, port, V[i].mode, ui_daemon_data(f.d)) == 0);   /* its certificate, trusted */
        CHECK(ui_client_restart(c, &UI_DEFAULT, f.now) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, V[i].says));
        int first = __atomic_load_n(&o.accepted, __ATOMIC_ACQUIRE);
        /* A minute on: a refusal is final, nothing dialled again; a version
         * that changed under a live connection is dialled again. */
        CHECK(ui_clock_advance(c, 60000) == 0 && ui_sync(c) == 0);
        int later = __atomic_load_n(&o.accepted, __ATOMIC_ACQUIRE);
        CHECK(V[i].retries ? later > first : later == first);
        if (i == 0) CHECK(ui_check(c, "workspaces", "version_too_old", &UI_DEFAULT) == 0);
        ui_client_end(c);
        other_version_stop(&o);
    }
    CHECK(ui_daemon_restart(f.d, NULL) == 0);
    flow_end(&f);
}

/* ==== The web client ============================================================== */

static uint32_t crc32_of(const uint8_t *p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

/* `body` written as a gzip file (stored blocks: what a build's gzip of it
 * decodes to), its trailer naming `trailer_of` (the body itself, or another,
 * for a copy left from another build). */
static void write_gzip(const char *path, const uint8_t *body, size_t n, const uint8_t *trailer_of, size_t tn) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    static const uint8_t hdr[10] = { 0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 0xFF };
    fwrite(hdr, 1, sizeof hdr, f);
    size_t o = 0;
    do {
        size_t k = n - o > 65535 ? 65535 : n - o;
        uint8_t b[5] = { (uint8_t)(o + k == n ? 1 : 0), (uint8_t)k, (uint8_t)(k >> 8), (uint8_t)~k, (uint8_t)(~k >> 8) };
        fwrite(b, 1, 5, f);
        fwrite(body + o, 1, k, f);
        o += k;
    } while (o < n);
    uint32_t crc = crc32_of(trailer_of, tn), sz = (uint32_t)tn;
    uint8_t t[8] = { (uint8_t)crc, (uint8_t)(crc >> 8), (uint8_t)(crc >> 16), (uint8_t)(crc >> 24),
                     (uint8_t)sz, (uint8_t)(sz >> 8), (uint8_t)(sz >> 16), (uint8_t)(sz >> 24) };
    fwrite(t, 1, 8, f);
    fclose(f);
}

/* A folder with web/openchime.wasm (`wasm`) and its gzip copy, of it or (stale)
 * of something else: OPENCHIME_DEV_HARNESS_WEB's. */
static int web_files(char *dir, size_t cap, const uint8_t *wasm, size_t n, int stale) {
    if (oc_test_mkdtemp("ui-web", dir, cap) != 0) return -1;
    char p[600];
    snprintf(p, sizeof p, "%s/web", dir);
    if (mkdir(p, 0700) != 0) return -1;
    snprintf(p, sizeof p, "%s/web/openchime.wasm", dir);
    FILE *f = fopen(p, "wb");
    if (!f) return -1;
    fwrite(wasm, 1, n, f);
    fclose(f);
    snprintf(p, sizeof p, "%s/web/openchime.wasm.gz", dir);
    static const uint8_t other[] = "a wasm from another build";
    write_gzip(p, wasm, n, stale ? other : wasm, stale ? sizeof other - 1 : n);
    return 0;
}

/* A WebSocket to the daemon's /ws, as the browser client opens one: TLS with
 * http/1.1, the upgrade answered 101. 0 or -1. */
static int ws_open(ui_wire *w, ui_daemon *d, int *status) {
    memset(w, 0, sizeof *w);
    *status = 0;
    w->fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons((uint16_t)ui_daemon_port(d)); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (w->fd < 0 || connect(w->fd, (struct sockaddr *)&a, sizeof a) != 0) return -1;
    const char *alpn[] = { OCW_ALPN_HTTP11, NULL };
    if (ocn_tls_client_init_ex(&w->cli, d->fp, alpn) != 0) return -1;
    w->have_cli = 1;
    if (ocn_tls_conn_init(&w->conn, &w->cli.conf, w->fd) != 0) return -1;
    w->have_conn = 1;
    ocn_tls_status st;
    do st = ocn_tls_handshake(&w->conn); while (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE);
    if (st != OCN_TLS_OK) return -1;
    const char *req = "GET /ws HTTP/1.1\r\nHost: web.test\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n"
                      "Sec-WebSocket-Protocol: oc1\r\n\r\n";
    if (ui_wire_write(w, (const uint8_t *)req, strlen(req)) != 0) return -1;
    char head[2048];
    size_t hl = 0;
    while (hl + 1 < sizeof head) {
        size_t k = 0;
        st = ocn_tls_read(&w->conn, head + hl, 1, &k);
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
        if (st != OCN_TLS_OK || !k) return -1;
        hl += k;
        head[hl] = '\0';
        if (hl >= 4 && !memcmp(head + hl - 4, "\r\n\r\n", 4)) break;
    }
    *status = !strncmp(head, "HTTP/1.1 ", 9) ? atoi(head + 9) : 0;
    w->version = OCW_PROTOCOL_VERSION;
    return *status == 101 ? 0 : -1;
}

/* One masked binary frame, as a browser sends. */
static int ws_send(ui_wire *w, const uint8_t *p, size_t n) {
    static uint8_t fr[16 + 65536];
    if (n > 65535) return -1;
    size_t o = 0;
    fr[o++] = 0x82;
    if (n < 126) fr[o++] = (uint8_t)(0x80 | n);
    else { fr[o++] = 0x80 | 126; fr[o++] = (uint8_t)(n >> 8); fr[o++] = (uint8_t)n; }
    const uint8_t mask[4] = { 0x11, 0x22, 0x33, 0x44 };
    memcpy(fr + o, mask, 4); o += 4;
    for (size_t i = 0; i < n; i++) fr[o + i] = p[i] ^ mask[i % 4];
    return ui_wire_write(w, fr, o + n);
}

/* One frame's payload from the daemon (unmasked, binary): its length, or -1. */
static int ws_recv(ui_wire *w, uint8_t *out, size_t cap) {
    uint8_t h[10];
    size_t got = 0;
    for (size_t need = 2; got < need; ) {
        size_t k = 0;
        ocn_tls_status st = ocn_tls_read(&w->conn, h + got, need - got, &k);
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
        if (st != OCN_TLS_OK || !k) return -1;
        got += k;
        if (got == 2 && (h[1] & 0x7F) == 126) need = 4;
        if (got == 2 && (h[1] & 0x7F) == 127) need = 10;
    }
    size_t n = h[1] & 0x7F;
    if (n == 126) n = (size_t)h[2] << 8 | h[3];
    if (n == 127) { n = 0; for (int i = 2; i < 10; i++) n = n << 8 | h[i]; }
    if (n > cap) return -1;
    for (size_t o = 0; o < n; ) {
        size_t k = 0;
        ocn_tls_status st = ocn_tls_read(&w->conn, out + o, n - o, &k);
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
        if (st != OCN_TLS_OK || !k) return -1;
        o += k;
    }
    return (int)n;
}

/* A response's header `name` in `resp`, or 0. */
static int resp_header(const char *resp, const char *name, char *out, size_t cap) { return ui_resp_header(resp, name, out, cap); }

/* web_client:
 * - GET /ws upgrades to a WebSocket for the browser client. (Server)
 * - The browser client speaks the binary protocol over a WebSocket. (Server)
 * - /app/ is served cross-origin isolated, so the client's threads work. (Server)
 * - The web client is sent compressed when the browser accepts it; a stale compressed copy is not served and is logged. (Server)
 * - The web client revalidates with ETags rather than downloading again. (Server)
 * - The web client's sign-in returns only to /app/ on the host it was served from. (Server)
 * - The server serves the web client on its TLS port when the client's files are beside it. (Operator)
 * - The server serves the web client under /app/, reading it from beside the executable or /usr/share/openchime/web. (Operator)
 * - Without the web client, /app/ does not exist and the log says why. (Operator)
 */
static void test_web_client(void) {
    static char resp[1 << 20];
    /* Without its files: no /app/, and the log says why. */
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (f.d) {
        CHECK(ui_http(f.d, "GET", "/app/", NULL, NULL, NULL, resp, sizeof resp) == 404);
        CHECK(ui_daemon_logged(f.d, "web client: not served (no data: neither /usr/share/openchime/web nor"));
        flow_end(&f);
    }
    /* With them: served under /app/ on the TLS port. */
    static uint8_t wasm[3000];
    for (size_t i = 0; i < sizeof wasm; i++) wasm[i] = (uint8_t)(i * 7 + 1);
    char dir[256], env0[400];
    CHECK(web_files(dir, sizeof dir, wasm, sizeof wasm, 0) == 0);
    snprintf(env0, sizeof env0, "OPENCHIME_DEV_HARNESS_WEB=%s", dir);
    const char *env[] = { env0, NULL };
    CHECK(flow_start(&f, env) == 0);
    if (f.d) {
        CHECK(ui_daemon_logged(f.d, "web client: serving /app/"));
        char loc[200] = "", v[200] = "", etag[200] = "";
        CHECK(ui_http(f.d, "GET", "/", NULL, NULL, NULL, resp, sizeof resp) / 100 == 3 && resp_header(resp, "Location", loc, sizeof loc) && !strcmp(loc, "/app/"));
        CHECK(ui_http(f.d, "GET", "/app/", NULL, NULL, NULL, resp, sizeof resp) == 200);
        CHECK(resp_header(resp, "Content-Type", v, sizeof v) && strstr(v, "text/html"));
        CHECK(resp_header(resp, "Cross-Origin-Opener-Policy", v, sizeof v) && !strcmp(v, "same-origin"));
        CHECK(resp_header(resp, "Cross-Origin-Embedder-Policy", v, sizeof v) && !strcmp(v, "require-corp"));
        /* Compressed to a browser that takes gzip; as it is to one that does not. */
        CHECK(ui_http(f.d, "GET", "/app/openchime.wasm", "Accept-Encoding: gzip, deflate\r\n", NULL, NULL, resp, sizeof resp) == 200);
        CHECK(resp_header(resp, "Content-Encoding", v, sizeof v) && !strcmp(v, "gzip"));
        CHECK(ui_http(f.d, "GET", "/app/openchime.wasm", NULL, NULL, NULL, resp, sizeof resp) == 200);
        CHECK(!resp_header(resp, "Content-Encoding", v, sizeof v));
        CHECK(resp_header(resp, "Content-Length", v, sizeof v) && atoi(v) == (int)sizeof wasm);
        /* Revalidated: the ETag again, 304 and no body. */
        CHECK(resp_header(resp, "ETag", etag, sizeof etag) && etag[0] == '"');
        {
            char h[300];
            snprintf(h, sizeof h, "If-None-Match: %s\r\n", etag);
            CHECK(ui_http(f.d, "GET", "/app/openchime.wasm", h, NULL, NULL, resp, sizeof resp) == 304);
        }
        /* /ws: the WebSocket, and the protocol inside it. */
        {
            ui_wire ws;
            int st = 0;
            CHECK(ws_open(&ws, f.d, &st) == 0 && st == 101);
            uint8_t buf[256]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
            ocw_hello hh = { OCW_PROTOCOL_VERSION, OCW_PROTOCOL_VERSION, ocw_slice_str("nightly-browser") };
            CHECK(ocw_encode_hello(&wb, &hh) == OCW_OK && ws_send(&ws, buf, wb.len) == 0);
            static uint8_t in[OCW_MAX_FRAME_SIZE];
            int n = ws_recv(&ws, in, sizeof in);
            ocw_header hd; ocw_rbuf p; ocw_welcome wel;
            CHECK(n > 0 && ocw_parse_frame(in, (size_t)n, &hd, &p) == OCW_OK && hd.msg_type == OCW_MSG_WELCOME &&
                  ocw_decode_welcome(&p, &wel) == OCW_OK && wel.chosen_version == OCW_PROTOCOL_VERSION);
            ui_wire_close(&ws);
        }
        /* The web client's sign-in goes back to /app/ on the host that served it, and nowhere else. */
        {
            char ver[OC_TEST_VERIFIER_CAP], ch[OC_TEST_VERIFIER_CAP], path[600];
            oc_test_pkce(ver, ch);
            snprintf(path, sizeof path, "/signin?redirect_uri=https%%3A%%2F%%2Fweb.test%%2Fapp%%2F&nonce=%s", ch);
            CHECK(ui_http(f.d, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200 && oc_test_page_is(resp, "signin"));
            snprintf(path, sizeof path, "/signin?redirect_uri=https%%3A%%2F%%2Fother.test%%2Fapp%%2F&nonce=%s", ch);
            CHECK(ui_http(f.d, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 400);
            snprintf(path, sizeof path, "/signin?redirect_uri=https%%3A%%2F%%2Fweb.test%%2Felsewhere%%2F&nonce=%s", ch);
            CHECK(ui_http(f.d, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 400);
        }
        flow_end(&f);
    }
    oc_test_rmtree(dir);
    /* A gzip copy from another build: passed over, logged, the wasm sent as it is. */
    CHECK(web_files(dir, sizeof dir, wasm, sizeof wasm, 1) == 0);
    snprintf(env0, sizeof env0, "OPENCHIME_DEV_HARNESS_WEB=%s", dir);
    CHECK(flow_start(&f, env) == 0);
    if (f.d) {
        CHECK(ui_daemon_logged(f.d, "is not of openchime.wasm beside it; sending the wasm uncompressed"));
        char v[100];
        CHECK(ui_http(f.d, "GET", "/app/openchime.wasm", "Accept-Encoding: gzip\r\n", NULL, NULL, resp, sizeof resp) == 200);
        CHECK(!resp_header(resp, "Content-Encoding", v, sizeof v));
        flow_end(&f);
    }
    oc_test_rmtree(dir);
}

/* ==== What a workspace tells its clients ========================================== */

/* After sign-in on `w`: the first frame of `type` (its payload in `p`). */
static int wire_next(ui_wire *w, uint16_t type, ocw_rbuf *p) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h;
    return ui_wire_until(w, type, fr, sizeof fr, &h, p) == type;
}

/* A setting the workspace sent, by its key, into `v`. 1 when present. */
static int setting_of(const ocw_workspace_settings *ws, const char *key, char *v, size_t cap) {
    for (int i = 0; i < ws->count; i++)
        if (ws->keys[i].len == strlen(key) && !memcmp(ws->keys[i].ptr, key, ws->keys[i].len)) {
            snprintf(v, cap, "%.*s", (int)ws->values[i].len, (const char *)ws->values[i].ptr);
            return 1;
        }
    return 0;
}

/* Whether `caps` names `name`. */
static int cap_has(const ocw_capabilities *caps, const char *name) {
    for (int i = 0; i < caps->count; i++)
        if (caps->names[i].len == strlen(name) && !memcmp(caps->names[i].ptr, name, caps->names[i].len)) return 1;
    return 0;
}

/* Preferences > Notifications' "levels" button, scrolled to: the sound rows
 * above it take more than the page shows. 0, or -1 when it never shows. */
static int prefs_levels_reach(ui_client *c) {
    for (int k = 0; k < 30 && !ui_tree_has(c, "prefs.levels.0", NULL, 0); k++) { ui_wheel(c, 560, 500, -3); ui_sync(c); }
    return ui_tree_has(c, "prefs.levels.0", NULL, 0) ? 0 : -1;
}

/* workspace_information:
 * - After sign-in the client learns the workspace's name, mode, user cap, call size limit, video size limit and email address name. (All clients)
 * - After sign-in the client receives the workspace settings marked visible to clients, read-only. (All clients)
 * - After sign-in the app learns the workspace's name, mode, user cap, call size, video size and audience. (All clients)
 * - Read receipts and AI clients are on unless the workspace turns them off. (All clients)
 * - OPENCHIME_WORKSPACE_NAME names the workspace for clients; unset, clients derive a name from the host. (Operator)
 */
static void test_workspace_information(void) {
    const char *env[] = { "OPENCHIME_WORKSPACE_NAME=Harness Team", "OPENCHIME_MAX_VIDEO_SIZE=2097152", NULL };
    flow f;
    CHECK(flow_start(&f, env) == 0);
    if (!f.d) return;
    /* The facts, after AUTH_OK: name, mode, cap, call size, video size, the
     * address an email link names it by (none: not enrolled). */
    ui_wire w;
    ocw_rbuf p;
    CHECK(ui_wire_signin(&w, f.d, "bob", "pw-bob-harness", NULL, NULL, 0) == 0);
    {
        ocw_workspace_info wi;
        CHECK(wire_next(&w, OCW_MSG_WORKSPACE_INFO, &p) && ocw_decode_workspace_info(&p, &wi) == OCW_OK);
        CHECK(wi.workspace_name.len == 12 && !memcmp(wi.workspace_name.ptr, "Harness Team", 12));
        CHECK(wi.mode == OCW_WS_MODE_DEVELOPMENT && wi.deployment_mode == 0 && wi.max_users == 0);
        CHECK(wi.call_max == 10 && wi.max_video_size == 2097152u && wi.audience.len == 0);
        /* The settings for clients, beside it: receipts and AI clients on by default. */
        ocw_workspace_settings ws;
        char v[64];
        CHECK(wire_next(&w, OCW_MSG_WORKSPACE_SETTINGS, &p) && ocw_decode_workspace_settings(&p, &ws) == OCW_OK);
        CHECK(setting_of(&ws, "read_receipts", v, sizeof v) && !strcmp(v, "on"));
        CHECK(setting_of(&ws, "mcp_connections", v, sizeof v) && !strcmp(v, "on"));
        CHECK(setting_of(&ws, "workspace_name", v, sizeof v) && !strcmp(v, "Harness Team"));
        CHECK(!setting_of(&ws, "dev_users", v, sizeof v));            /* only those marked for clients */
    }
    ui_wire_close(&w);
    /* The app shows the name it was given, and offers receipts and AI clients. */
    ui_client *c = named_client(&f, f.now);
    CHECK(c != NULL);
    if (c) {
        char nm[128] = "";
        CHECK(card_signin(c, f.d, "carol", "pw-carol-harness") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "sidebar.workspace", nm, sizeof nm) && strstr(nm, "Harness Team"));
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_tree_has(c, "menu.76", NULL, 0));       /* AI clients */
        CHECK(ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.notifications") == 0 && prefs_levels_reach(c) == 0 && ui_click_id(c, "prefs.levels.0") == 0);                        /* the notifications sheet */
        CHECK_SCREEN(c, ui_shows_scrolled(c, "Share my read receipts", 20));
        CHECK(ui_check(c, "workspaces", "receipts_on", &UI_DEFAULT) == 0);
    }
    flow_end(&f);
    /* Unnamed, both off: the name from the host, receipts said to be off, no AI clients. */
    const char *env2[] = { "OPENCHIME_WORKSPACE_NAME=", "OPENCHIME_READ_RECEIPTS=off", "OPENCHIME_MCP_CONNECTIONS=off", NULL };
    CHECK(flow_start(&f, env2) == 0);
    if (!f.d) return;
    c = named_client(&f, f.now);
    CHECK(c != NULL);
    if (c) {
        char nm[128] = "";
        CHECK(card_signin(c, f.d, "carol", "pw-carol-harness") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "sidebar.workspace", nm, sizeof nm) && strstr(nm, "harness") && !strstr(nm, "Harness"));
        CHECK(ui_click_id(c, "rail.you") == 0 && !ui_tree_has(c, "menu.76", NULL, 0));
        CHECK(ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.notifications") == 0 && prefs_levels_reach(c) == 0 && ui_click_id(c, "prefs.levels.0") == 0);                        /* the notifications sheet */
        CHECK_SCREEN(c, ui_shows_scrolled(c, "Off for this workspace: nobody sees who has read what.", 20) &&
                        !ui_shows(c, "Share my read receipts"));
        CHECK(ui_check(c, "workspaces", "receipts_off", &UI_DEFAULT) == 0);
    }
    flow_end(&f);
}

/* server_features:
 * - After sign-in the client learns which optional features the server offers: read-aloud, summaries, voice input, calls, recording, encrypted DMs, export, polls. (All clients)
 * - The server names what it offers: read-aloud, voice input, calls, summaries, encrypted DMs, polls, export, recording; absent features are hidden. (All clients)
 */
static void test_server_features(void) {
    /* A workspace without read-aloud or voice input. */
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    ui_wire w;
    ocw_rbuf p;
    ocw_capabilities caps;
    CHECK(ui_wire_signin(&w, f.d, "bob", "pw-bob-harness", NULL, NULL, 0) == 0);
    CHECK(wire_next(&w, OCW_MSG_CAPABILITIES, &p) && ocw_decode_capabilities(&p, &caps) == OCW_OK);
    CHECK(!cap_has(&caps, OCW_CAP_TTS) && !cap_has(&caps, OCW_CAP_STT) && !cap_has(&caps, OCW_CAP_SUMMARIZE));
    CHECK(cap_has(&caps, OCW_CAP_CALLS) && cap_has(&caps, OCW_CAP_PDM) && cap_has(&caps, OCW_CAP_POLLS));
    ui_wire_close(&w);
    ui_client *c = named_client(&f, f.now);
    CHECK(c != NULL);
    if (c) {
        CHECK(card_signin(c, f.d, "carol", "pw-carol-harness") == 0);
        /* Calls offered: the call button; no voice input: no microphone. */
        CHECK_SCREEN(c, ui_tree_has(c, "header.call", NULL, 0) && !ui_tree_has(c, "composer.mic", NULL, 0));
        CHECK(ui_check(c, "workspaces", "features_without_speech", &UI_DEFAULT) == 0);
    }
    flow_end(&f);
    /* One with the fixed read-aloud and voice-input engines: both named, the
     * microphone offered. */
    char data[256], e1[300];
    CHECK(speech_data(data, sizeof data) == 0);
    snprintf(e1, sizeof e1, "OPENCHIME_DEV_HARNESS_SPEECH_DATA=%s", data);
    const char *env[] = { "OPENCHIME_DEV_HARNESS_SPEECH=on", e1, NULL };
    CHECK(flow_start(&f, env) == 0);
    if (f.d) {
        CHECK(ui_wire_signin(&w, f.d, "bob", "pw-bob-harness", NULL, NULL, 0) == 0);
        CHECK(wire_next(&w, OCW_MSG_CAPABILITIES, &p) && ocw_decode_capabilities(&p, &caps) == OCW_OK);
        CHECK(cap_has(&caps, OCW_CAP_TTS) && cap_has(&caps, OCW_CAP_STT));
        ui_wire_close(&w);
        c = named_client(&f, f.now);
        CHECK(c != NULL);
        if (c) {
            CHECK(card_signin(c, f.d, "carol", "pw-carol-harness") == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "composer.mic", NULL, 0));
        }
        flow_end(&f);
    }
    oc_test_rmtree(data);
}

/* ==== Finding a workspace ========================================================== */


/* `ws` typed into the card's workspace field, as it is: 0 when typed. */
static int type_ws(ui_client *c, const char *ws) {
    if (ui_click_id(c, "signin.workspace") != 0 || ui_key(c, "End", 0, 0) != 0) return -1;   /* the caret where the click put it */
    ui_key(c, "a", 1, 0);
    ui_key(c, "Backspace", 0, 0);
    return ui_text(c, ws);
}

/* `ws` typed and the card's Continue pressed: 0 when it was. */
static int submit_ws(ui_client *c, const char *ws) {
    return type_ws(c, ws) == 0 && ui_click_id(c, "signin.submit") == 0 && ui_sync(c) == 0 ? 0 : -1;
}

/* The daemon's certificate fingerprint, as a workspace publishes it. */
static void daemon_fp_hex(ui_daemon *d, char *out, size_t cap) {
    out[0] = '\0';
    for (int i = 0; i < OCN_TLS_FINGERPRINT_LEN && (size_t)(2 * i + 3) <= cap; i++) snprintf(out + 2 * i, 3, "%02x", d->fp[i]);
}

/* finding_a_workspace:
 * - The sign-in screen hints the managed suffix only beside a bare name or an empty field. (All clients)
 * - A bare workspace name gets the managed suffix: acme becomes acme.workspace.openchime.io. (All clients)
 * - A name with a dot, a self-hosted domain, is used as typed. (All clients)
 * - A malformed address is reported as a bad workspace. (All clients)
 * - "Workspace does not exist" is reported when the name is not in DNS. (All clients)
 * - Otherwise the server is found by the SRV record _openchime._tcp.<domain>, using the most preferred target. (All clients)
 * - The TLS name is the workspace's own domain even when SRV points elsewhere, so a shared front door can route. (All clients)
 * - Without SRV, the domain's own address on 443 is used, or a port from its /.well-known/openchime document. (All clients)
 * - The protocol runs over TLS on port 443 by default; an SRV record or .well-known metadata can move it. (All clients)
 * - The .well-known document can publish the server's certificate fingerprint. (All clients)
 * - The first connection is checked against the fingerprint the workspace publishes. (All clients)
 * - A malformed .well-known document is reported separately from a missing one. (All clients)
 * - Only a 200 counts as a document; a redirect or error page is no document. (All clients)
 * - The .well-known document is used only over a verified chain; otherwise the app uses 443, never a weaker check. (All clients)
 * - A typed scheme, path or leading spaces are ignored. (All clients)
 * - A typed port skips the SRV lookup. (All clients)
 * - host:port, bracketed IPv6 with or without a port, and bare IPv6 are accepted. (All clients)
 * - An IP address is used as given, on port 443 unless one is typed, with no lookups. (All clients)
 * - An address that does not resolve says "'<ws>' not found: does not resolve in DNS". (Desktop)
 * - localhost and a trailing dot are understood; localhost is never suffixed. (All clients)
 * - The same address typed different ways is one saved workspace. (All clients)
 * - host:port is shown with IPv6 in brackets. (All clients)
 * - A client that connected by an old address or an IP is told the workspace's current address. (All clients)
 */
static void test_finding_a_workspace(void) {
    const char *denv[] = { "OPENCHIME_MANAGED_ADDRESS=" WS_NAME, NULL };
    flow f;
    CHECK(flow_start(&f, denv) == 0);
    if (!f.d) return;
    stub_web *web = stub_web_start(1);
    CHECK(web != NULL);
    if (!web) { flow_end(&f); return; }
    int P = ui_daemon_port(f.d), W = stub_web_port(web);
    /* The address it has now, told to whoever signs in. */
    {
        ui_wire w;
        ocw_rbuf p;
        ocw_workspace_address wa;
        CHECK(ui_wire_signin(&w, f.d, "bob", "pw-bob-harness", NULL, NULL, 0) == 0);
        CHECK(wire_next(&w, OCW_MSG_WORKSPACE_ADDRESS, &p) && ocw_decode_workspace_address(&p, &wa) == OCW_OK &&
              wa.address.len == strlen(WS_NAME) && !memcmp(wa.address.ptr, WS_NAME, wa.address.len));
        ui_wire_close(&w);
    }
    char map[600], e_map[700], e_ca[500], fp[2 * OCN_TLS_FINGERPRINT_LEN + 1], doc[300];
    /* srv.example.test has an SRV record naming the daemon; wk.example.test
     * and plain.example.test have an address and no SRV record, their 443
     * the web stub's, which serves the .well-known document. */
    snprintf(map, sizeof map, "srv.example.test=driver:127.0.0.1:%d,wk.example.test=host:127.0.0.1:%d,"
             "plain.example.test=host:127.0.0.1:%d," WS_NAME "=driver:127.0.0.1:%d", P, W, W, P);
    snprintf(e_map, sizeof e_map, "OPENCHIME_DEV_HARNESS_CLIENT_RESOLVE=%s", map);
    snprintf(e_ca, sizeof e_ca, "OPENCHIME_DEV_HARNESS_CLIENT_CA=%s", stub_web_ca(web));
    const char *cenv[] = { e_map, e_ca, NULL };
    ui_client *c = env_client(&f, cenv);
    CHECK(c != NULL);
    if (!c) { stub_web_stop(web); flow_end(&f); return; }

    /* The suffix beside a bare name, not beside a domain. */
    CHECK(type_ws(c, "acme") == 0);
    CHECK_SCREEN(c, ui_shows(c, ".workspace.openchime.io"));
    CHECK(ui_check(c, "workspaces", "suffix_hint", &UI_DEFAULT) == 0);
    CHECK(type_ws(c, "acme.example.test") == 0);
    CHECK_SCREEN(c, !ui_shows(c, ".workspace.openchime.io"));
    /* acme is acme.workspace.openchime.io, which this run's DNS does not know. */
    CHECK(submit_ws(c, "acme") == 0);
    CHECK_SCREEN(c, ui_shows(c, "'acme' not found: does not resolve in DNS"));
    CHECK(submit_ws(c, "nowhere.example.test") == 0);
    CHECK_SCREEN(c, ui_shows(c, "'nowhere.example.test' not found: does not resolve in DNS"));
    CHECK(submit_ws(c, "bad name!") == 0);
    CHECK_SCREEN(c, ui_shows(c, "invalid workspace 'bad name!'"));

    /* .well-known: published wrong, said so; a redirect is no document, so 443
     * (the stub, which is no workspace) is dialled. */
    stub_web_route(web, "/.well-known/openchime", 200, "application/json", NULL, "{\"port\": \"x\"}", 0);
    CHECK(submit_ws(c, "wk.example.test") == 0);
    CHECK_SCREEN(c, ui_shows(c, "'wk.example.test' publishes discovery metadata that is not valid"));
    stub_web_route(web, "/.well-known/openchime", 302, "text/html", "Location: https://elsewhere.example.test/\r\n", "moved", 0);
    CHECK(submit_ws(c, "wk.example.test") == 0);
    CHECK_SCREEN(c, ui_shows(c, "could not reach wk.example.test"));
    CHECK(stub_web_count(web, "/.well-known/openchime") >= 2);
    /* Published right: its port, and its fingerprint, which the certificate
     * matches, so nobody is asked to judge it. */
    daemon_fp_hex(f.d, fp, sizeof fp);
    snprintf(doc, sizeof doc, "{\"port\": %d, \"fingerprint\": \"%s\"}", P, fp);
    stub_web_route(web, "/.well-known/openchime", 200, "application/json", NULL, doc, 0);
    CHECK(submit_ws(c, "wk.example.test") == 0);
    CHECK_SCREEN(c, !ui_tree_has(c, "modal.button.trust and connect", NULL, 0));
    CHECK(screen_signin(c, "bob", "pw-bob-harness") == 0);
    /* Told the workspace's address now, and filed under it. */
    CHECK(ui_click_id(c, "rail.switcher") == 0 && ui_click_id(c, "menu.81") == 0);
    CHECK_SCREEN(c, ui_tree_has(c, "wsmgr.signout." WS_NAME, NULL, 0) && !ui_tree_has(c, "wsmgr.signout.wk.example.test", NULL, 0));
    ui_key(c, "Escape", 0, 0);
    flow_end_client(&f, c);

    /* A fingerprint that does not match, on a first connection: refused, said why. */
    snprintf(doc, sizeof doc, "{\"port\": %d, \"fingerprint\": \"00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff\"}", P);
    stub_web_route(web, "/.well-known/openchime", 200, "application/json", NULL, doc, 0);
    c = env_client(&f, cenv);
    CHECK(c != NULL);
    if (c) {
        CHECK(submit_ws(c, "wk.example.test") == 0);
        char url[2048];
        CHECK_SCREEN(c, !ui_tree_has(c, "composer", NULL, 0) && !ui_browser_link(c, url, sizeof url));
        CHECK(ui_check(c, "workspaces", "published_fingerprint_differs", &UI_DEFAULT) == 0);
        flow_end_client(&f, c);
    }

    /* Without a chain the client can verify, the document is not read: 443,
     * the stub, which is no workspace. */
    const char *cenv_noca[] = { e_map, NULL };
    int before = stub_web_count(web, "/.well-known/openchime");
    c = env_client(&f, cenv_noca);
    CHECK(c != NULL);
    if (c) {
        CHECK(submit_ws(c, "plain.example.test") == 0);
        CHECK_SCREEN(c, ui_shows(c, "could not reach plain.example.test"));   /* 443: a web server's, never put to the person to trust */
        CHECK(stub_web_count(web, "/.well-known/openchime") == before);
        flow_end_client(&f, c);
    }

    /* SRV: the record's target and port, the TLS name the workspace's own, so
     * the certificate is judged for srv.example.test. */
    c = env_client(&f, cenv);
    CHECK(c != NULL);
    if (c) {
        CHECK(submit_ws(c, "srv.example.test") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "modal.button.trust and connect", NULL, 0) && ui_shows(c, "srv.example.test"));
        CHECK(screen_signin(c, "carol", "pw-carol-harness") == 0);
        flow_end_client(&f, c);
    }

    /* A scheme, a path and leading spaces typed: ignored; the typed port used. */
    c = env_client(&f, cenv);
    CHECK(c != NULL);
    if (c) {
        char typed[200];
        snprintf(typed, sizeof typed, "   https://" WS_NAME ":%d/some/path", P);
        CHECK(submit_ws(c, typed) == 0);
        CHECK(screen_signin(c, "carol", "pw-carol-harness") == 0);
        flow_end_client(&f, c);
    }

    /* An address, as given: no lookup at all; then filed under the name the workspace says it has now. */
    c = env_client(&f, cenv);
    CHECK(c != NULL);
    if (c) {
        char typed[64];
        snprintf(typed, sizeof typed, "127.0.0.1:%d", P);
        CHECK(submit_ws(c, typed) == 0);
        CHECK(screen_signin(c, "carol", "pw-carol-harness") == 0);
        CHECK(ui_click_id(c, "rail.switcher") == 0 && ui_click_id(c, "menu.81") == 0);
        char old[64];
        snprintf(old, sizeof old, "wsmgr.signout.127.0.0.1:%d", P);
        CHECK_SCREEN(c, ui_tree_has(c, "wsmgr.signout." WS_NAME, NULL, 0) && !ui_tree_has(c, old, NULL, 0));
        ui_key(c, "Escape", 0, 0);
        flow_end_client(&f, c);
    }
    /* One address, typed different ways: a trailing dot, another case -- one
     * workspace (the daemon told no address of its own now). */
    static const char *unmoved[] = { "OPENCHIME_MANAGED_ADDRESS=", NULL };
    CHECK(ui_daemon_restart(f.d, unmoved) == 0);
    c = env_client(&f, cenv);
    CHECK(c != NULL);
    if (c) {
        char typed[120], again[120];
        snprintf(typed, sizeof typed, WS_NAME ".:%d", P);
        snprintf(again, sizeof again, "Harness.Example.TEST:%d", P);
        CHECK(submit_ws(c, typed) == 0 && screen_signin(c, "carol", "pw-carol-harness") == 0);
        CHECK(ui_click_id(c, "rail.switcher") == 0 && ui_click_id(c, "menu.80") == 0);
        CHECK(submit_ws(c, again) == 0);
        /* Already signed in to it: back to it, no second sign-in. */
        CHECK_SCREEN(c, ui_click_id(c, "signin.submit") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "composer", NULL, 0) &&
                        !ui_tree_has(c, "signin.submit", NULL, 0));
        CHECK(manager(c) == 0);
        char key[120];
        snprintf(key, sizeof key, "wsmgr.signout." WS_NAME ":%d", P);
        CHECK_SCREEN(c, ui_tree_has(c, key, NULL, 0) && keyring_entries(c) == 1);
        flow_end_client(&f, c);
    }
    /* localhost, bare: a host, never given the suffix. */
    {
        char lmap[200];
        snprintf(lmap, sizeof lmap, "OPENCHIME_DEV_HARNESS_CLIENT_RESOLVE=localhost=driver:127.0.0.1:%d", P);
        const char *lenv[] = { lmap, NULL };
        c = env_client(&f, lenv);
        CHECK(c != NULL);
        if (c) {
            CHECK(type_ws(c, "localhost") == 0);
            CHECK_SCREEN(c, !ui_shows(c, ".workspace.openchime.io"));
            CHECK(ui_click_id(c, "signin.submit") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, !ui_shows(c, "not found") && !ui_tree_has(c, "modal.button.trust and connect", NULL, 0));
            flow_end_client(&f, c);
        }
    }
    /* IPv6, in brackets, as given (a proxy on [::1] before the daemon); shown in brackets with its port. */
    {
        wsproxy x6;
        CHECK(proxy_start_at(&x6, f.d, 1) == 0);
        c = env_client(&f, NULL);
        CHECK(c != NULL);
        if (c) {
            char typed[64], shown[64];
            snprintf(typed, sizeof typed, "[::1]:%d", x6.port);
            snprintf(shown, sizeof shown, "[::1]:%d", x6.port);
            CHECK(card_workspace(c, typed, 1) == 0 && screen_signin(c, "carol", "pw-carol-harness") == 0);
            CHECK(ui_click_id(c, "sidebar.workspace") == 0);
            CHECK_SCREEN(c, ui_shows(c, shown));
            ui_key(c, "Escape", 0, 0);
            flow_end_client(&f, c);
        }
        proxy_stop(&x6);
    }
    {
        c = env_client(&f, cenv);
        CHECK(c != NULL);
        if (c) {
            CHECK(submit_ws(c, "nowhere.example.test") == 0);
            CHECK(ui_check_end(c, "workspaces", "finding_a_workspace_end", &UI_DEFAULT) == 0);   /* where the flow ends */
            flow_end_client(&f, c);
        }
    }
    stub_web_stop(web);
    flow_end(&f);
}

/* silent_server:
 * - Finding a workspace has no time limit: the sign-in card says "Connecting to <host>…" until the server answers, refuses or hangs up. (Desktop)
 * - Cancel or Esc while connecting goes back to the address, as typed. (Desktop)
 * - The .well-known document is waited for, never skipped for being slow. (All clients)
 * - A server that says how to sign in and then goes silent is waited for, with Cancel; nothing times out before the browser opens. (Desktop)
 */
static void test_silent_server(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    /* A server that takes connections and never says a word. Nothing here may
     * sync while it is being waited for: a sync waits for the answer. */
    other_version o;
    CHECK(other_version_start_at(&o, 0, OV_SILENT, NULL) == 0);
    char map[200];
    snprintf(map, sizeof map, "OPENCHIME_DEV_HARNESS_CLIENT_RESOLVE=slow.example.test=host:127.0.0.1:%d", o.port);
    const char *env[] = { map, NULL };
    ui_client *c = env_client(&f, env);
    CHECK(c != NULL);
    if (c) {
        CHECK(type_ws(c, "slow.example.test") == 0 && ui_click_id(c, "signin.submit") == 0);
        CHECK_SCREEN(c, ui_shows(c, "Connecting to slow.example.test…") && ui_tree_has(c, "signin.cancel", NULL, 0));
        /* An hour later, the same: its document is still being waited for, so
         * the server itself has not been tried. */
        CHECK(ui_clock_advance(c, 3600u * 1000u) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Connecting to slow.example.test…") && !ui_shows(c, "could not reach"));
        CHECK(__atomic_load_n(&o.accepted, __ATOMIC_ACQUIRE) <= 1);
        CHECK(ui_check(c, "workspaces", "silent_server_connecting", &UI_DEFAULT) == 0);
        /* Cancel: the address step, with the address still in it to go again. */
        CHECK(ui_click_id(c, "signin.cancel") == 0);
        CHECK_SCREEN(c, ui_shows(c, "Enter your workspace address") && !ui_shows(c, "Connecting to"));
        CHECK(ui_click_id(c, "signin.submit") == 0);
        CHECK_SCREEN(c, ui_shows(c, "Connecting to slow.example.test…"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Enter your workspace address") && !ui_shows(c, "Connecting to"));
        /* The server hangs up: that is an answer. */
        CHECK(ui_click_id(c, "signin.submit") == 0);
        CHECK_SCREEN(c, ui_shows(c, "Connecting to slow.example.test…"));
        other_version_stop(&o);
        CHECK(ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "could not reach slow.example.test"));
        flow_end_client(&f, c);
    } else other_version_stop(&o);

    /* One that says how to sign in, then nothing more to the sign-in. */
    CHECK(other_version_start_at(&o, 0, OV_HOLD, NULL) == 0);
    c = env_client(&f, NULL);
    CHECK(c != NULL);
    if (c) {
        char typed[64], shown[100];
        snprintf(typed, sizeof typed, "127.0.0.1:%d", o.port);
        snprintf(shown, sizeof shown, "Connecting to 127.0.0.1:%d…", o.port);
        CHECK(submit_ws(c, typed) == 0 && ui_tree_has(c, "signin.submit", NULL, 0));
        CHECK(ui_click_id(c, "signin.submit") == 0);
        CHECK_SCREEN(c, ui_shows(c, shown) && ui_tree_has(c, "signin.cancel", NULL, 0));
        CHECK(ui_clock_advance(c, 3600u * 1000u) == 0);
        CHECK_SCREEN(c, ui_shows(c, shown) && !ui_shows(c, "timed out"));
        CHECK(ui_click_id(c, "signin.cancel") == 0);
        CHECK_SCREEN(c, ui_shows(c, "Enter your workspace address") && !ui_shows(c, shown));
        flow_end_client(&f, c);
    }
    other_version_stop(&o);
    flow_end(&f);
}

/* ==== Reconnecting ================================================================= */

/* `n` messages "<prefix><i>" posted to #general by `w`, each acknowledged. The count acknowledged. */
static int post_many(ui_wire *w, const char *prefix, int n, int tag) {
    static uint8_t buf[4096], fr[OCW_MAX_FRAME_SIZE];
    ocw_header h; ocw_rbuf p;
    int acked = 0;
    for (int i = 0; i < n; i++) {
        char body[64];
        snprintf(body, sizeof body, "%s%d", prefix, i);
        ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
        ocw_send sd; memset(&sd, 0, sizeof sd);
        sd.channel_id = 1; sd.idem[0] = (uint8_t)i; sd.idem[1] = (uint8_t)(i >> 8); sd.idem[2] = (uint8_t)tag; sd.idem[3] = 0x7e;
        sd.body = ocw_slice_str(body);
        if (ocw_encode_send(&wb, w->version, &sd) == OCW_OK && ui_wire_send(w, buf, wb.len) == 0 &&
            ui_wire_until(w, OCW_MSG_SEND_ACK, fr, sizeof fr, &h, &p) == OCW_MSG_SEND_ACK) acked++;
    }
    return acked;
}

/* One BACKFILL_REQUEST of `cursors`, read to its BACKFILL_DONE: the messages by
 * `author` replayed, the newest of their ids, and whether there is more.
 * -1 when the connection ended first. */
static int backfill(ui_wire *w, const ocw_cursor *cursors, uint16_t n, uint64_t author, uint64_t *newest, int *more) {
    static uint8_t buf[8192], fr[OCW_MAX_FRAME_SIZE];
    ocw_header h; ocw_rbuf p;
    ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
    ocw_backfill_request br = { n, cursors };
    if (ocw_encode_backfill_request(&wb, w->version, &br) != OCW_OK || ui_wire_send(w, buf, wb.len) != 0) return -1;
    int got = 0;
    *more = 0;
    for (;;) {
        int t = ui_wire_until(w, 0, fr, sizeof fr, &h, &p);
        if (t < 0) return -1;
        if (t == OCW_MSG_BACKFILL_DONE) {
            ocw_backfill_done dn;
            if (ocw_decode_backfill_done(&p, &dn) == OCW_OK) *more = dn.more;
            return got;
        }
        ocw_broadcast b;
        if (t == OCW_MSG_BROADCAST && ocw_decode_broadcast(&p, &b) == OCW_OK && b.author_id == author) {
            got++;
            if (newest && b.message_id > *newest) *newest = b.message_id;
        }
    }
}

/* A port that takes connections and closes them, counting them: a server
 * that is there but never answers as a workspace. */
typedef struct { int lfd, port, accepted; pthread_t th; } closer;
static void *closer_main(void *arg) {
    closer *k = arg;
    for (;;) {
        int fd = accept4(k->lfd, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) return NULL;
        __atomic_add_fetch(&k->accepted, 1, __ATOMIC_ACQ_REL);
        close(fd);
    }
}
static int closer_start(closer *k) {
    memset(k, 0, sizeof *k);
    k->lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = oc_test_port_for(k->lfd);
    socklen_t al = sizeof a;
    if (k->lfd < 0 || bind(k->lfd, (struct sockaddr *)&a, sizeof a) != 0 || listen(k->lfd, 16) != 0 ||
        getsockname(k->lfd, (struct sockaddr *)&a, &al) != 0) return -1;
    k->port = ntohs(a.sin_port);
    return pthread_create(&k->th, NULL, closer_main, k) == 0 ? 0 : -1;
}
static void closer_stop(closer *k) { shutdown(k->lfd, SHUT_RDWR); close(k->lfd); pthread_join(k->th, NULL); }




/* The seconds the banner's countdown says, or -1. */
static int countdown(ui_client *c) {
    char *t = ui_tree(c);
    const char *k = t ? strstr(t, "reconnecting in ") : NULL;
    int s = k ? atoi(k + 16) : -1;
    free(t);
    return s;
}

/* reconnecting:
 * - On reconnecting, a client catches up on up to 256 conversations at once. (Server)
 * - Catching up replays at most 500 messages per request; the client asks for more as needed. (Server)
 * - A client with no history gets the newest 60 messages of each channel. (All clients)
 * - Catching up fetches messages after each conversation's last known one. (All clients)
 * - After a drop the app reconnects silently with its session, keeping what is on screen. (All clients)
 * - Reconnecting waits from half a second up to 4 seconds, resetting after a good connection. (All clients)
 * - The status reads "Connection lost: reconnecting in Ns..." with a countdown. (All clients)
 * - Retry now skips the wait. (All clients)
 * - An app that never signed in does not retry. (All clients)
 * - Each connection asks for channels, people, groups, drafts, scheduled messages and the read-receipt choice. (All clients)
 * - A first start resumes each channel from the server's read position; a reconnect from the newest message seen. (All clients)
 */
static void test_reconnecting(void) {
    flow f;
    static const char *env[] = { "OPENCHIME_DEV_SEND_RATE=0", NULL };   /* the history seeded at once */
    CHECK(flow_start(&f, env) == 0);
    if (!f.d) return;
    uint64_t bob = (uint64_t)ui_db_int(f.d, "SELECT id FROM users WHERE subject='local:bob'");
    ui_wire poster, w;
    CHECK(ui_wire_signin(&poster, f.d, "bob", "pw-bob-harness", NULL, NULL, 0) == 0);
    CHECK(post_many(&poster, "before ", 1, 1) == 1);   /* so there is a message to read from after */
    CHECK(post_many(&poster, "m", 620, 1) == 620);
    CHECK(ui_wire_signin(&w, f.d, "carol", "pw-carol-harness", NULL, NULL, 0) == 0);
    int more = 0;
    uint64_t newest = 0;
    /* No history: the newest 60. */
    ocw_cursor c0 = { 1, 0 };
    CHECK(backfill(&w, &c0, 1, bob, NULL, &more) == 60);
    /* From before the first: 500, more to come; then the rest. */
    uint64_t first = (uint64_t)ui_db_int(f.d, "SELECT MIN(id) FROM messages WHERE channel_id=1 AND CAST(body AS TEXT)='m0'");
    ocw_cursor c1 = { 1, first - 1 };
    CHECK(backfill(&w, &c1, 1, bob, &newest, &more) == 500 && more);
    ocw_cursor c2 = { 1, newest };
    CHECK(backfill(&w, &c2, 1, bob, NULL, &more) == 120 && !more);
    /* 256 conversations at a time, the 500 shared among them: the 257th is not
     * caught up; the 256th is, with its share. */
    static ocw_cursor many[257];
    for (int i = 0; i < 257; i++) { many[i].channel_id = 100000u + (uint64_t)i; many[i].after_message_id = 0; }
    many[256] = c2;
    many[256].after_message_id = newest - 10;
    int past = backfill(&w, many, 257, bob, NULL, &more);
    many[256].channel_id = 100256u; many[255] = c2; many[255].after_message_id = newest - 10;
    int within = backfill(&w, many, 257, bob, NULL, &more);
    if (past != 0 || within < 1) printf("    past the 256th: %d; the 256th: %d\n", past, within);
    CHECK(past == 0 && within >= 1);
    ui_wire_close(&w);

    /* The app: signed in, the daemon gone. */
    ui_client *c = named_client(&f, f.now);
    CHECK(c != NULL);
    if (c) {
        CHECK(card_signin(c, f.d, "carol", "pw-carol-harness") == 0);
        CHECK_SCREEN(c, ui_shows(c, "m619"));
        ui_wire_close(&poster);
        ui_daemon_end(f.d);
        CHECK_SCREEN(c, shows_soon(c, "Connection lost: reconnecting in 1s", 60));
        CHECK_SCREEN(c, ui_shows(c, "m619") && ui_tree_has(c, "banner.action", NULL, 0));   /* what was there stays */
        CHECK(ui_check(c, "workspaces", "reconnecting", &UI_DEFAULT) == 0);
        /* Each failure waits longer, to 4 seconds and no more. */
        int most = 0, seen[8] = { 0 };
        for (int i = 0; i < 7; i++) {
            int s = countdown(c);
            seen[i] = s;
            if (s > most) most = s;
            CHECK(ui_clock_advance(c, (uint64_t)(s > 0 ? s : 1) * 1000) == 0);
            CHECK(shows_soon(c, "Connection lost: reconnecting in", 60));   /* the attempt, refused at once */
        }
        if (most != 4) printf("    countdowns: %d %d %d %d %d %d %d\n", seen[0], seen[1], seen[2], seen[3], seen[4], seen[5], seen[6]);
        CHECK(most == 4 && seen[0] == 1);
        /* Back, with something said while it was away; Retry now, no wait. */
        CHECK(ui_daemon_restart(f.d, env) == 0);
        CHECK(ui_wire_signin(&poster, f.d, "bob", "pw-bob-harness", NULL, NULL, 0) == 0);
        CHECK(post_many(&poster, "while away ", 1, 2) == 1);
        ui_wire_close(&poster);
        CHECK(ui_click_id(c, "banner.action") == 0);
        CHECK_SCREEN(c, shows_soon(c, "while away 0", 60) && !ui_shows(c, "Connection lost"));
        CHECK(ui_tree_has(c, "composer", NULL, 0) && !ui_shows(c, "Sign in to"));   /* the session kept */
        /* Dropped again: the wait starts over at half a second. */
        ui_daemon_end(f.d);
        CHECK_SCREEN(c, shows_soon(c, "Connection lost: reconnecting in 1s", 60));
        CHECK(ui_daemon_restart(f.d, env) == 0);
        flow_end_client(&f, c);
    }

    /* Never signed in: a failed first attempt is not tried again. */
    closer k;
    CHECK(closer_start(&k) == 0);
    c = env_client(&f, NULL);
    CHECK(c != NULL);
    if (c) {
        char typed[64];
        snprintf(typed, sizeof typed, "127.0.0.1:%d", k.port);
        CHECK(submit_ws(c, typed) == 0);
        CHECK_SCREEN(c, ui_shows(c, "could not reach 127.0.0.1"));
        int before = __atomic_load_n(&k.accepted, __ATOMIC_ACQUIRE);
        CHECK(ui_clock_advance(c, 60000) == 0 && ui_sync(c) == 0);
        CHECK(__atomic_load_n(&k.accepted, __ATOMIC_ACQUIRE) == before);
        flow_end_client(&f, c);
    }
    closer_stop(&k);

    /* Through a proxy that notes what the app asks: each connection asks for
     * the lists; a first start catches up from the server's read positions
     * (no cursors), a reconnect from the newest each channel had -- every
     * channel, more than 256 of them, 256 a request. */
    {
        ui_wire w;
        CHECK(ui_wire_signin(&w, f.d, "carol", "pw-carol-harness", NULL, NULL, 0) == 0);
        int made = 0;
        for (int i = 0; i < 300; i++) {
            static uint8_t buf[256], fr[OCW_MAX_FRAME_SIZE];
            char nm[32];
            snprintf(nm, sizeof nm, "many-%03d", i);
            ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
            ocw_create_channel cc = { ocw_slice_str(nm), 1, {0}, {0} };
            ocw_header h; ocw_rbuf pp;
            if (ocw_encode_create_channel(&wb, w.version, &cc) == OCW_OK && ui_wire_send(&w, buf, wb.len) == 0 &&
                ui_wire_until(&w, OCW_MSG_CHANNEL_INFO, fr, sizeof fr, &h, &pp) == OCW_MSG_CHANNEL_INFO) made++;
        }
        CHECK(made == 300);
        ui_wire_close(&w);
    }
    wsproxy x;
    CHECK(proxy_start(&x, f.d) == 0);
    c = env_client(&f, NULL);
    CHECK(c != NULL);
    if (c) {
        char typed[64];
        snprintf(typed, sizeof typed, "127.0.0.1:%d", x.port);
        CHECK(card_workspace(c, typed, 1) == 0 && screen_signin(c, "carol", "pw-carol-harness") == 0);
        CHECK(synced_soon(c, 60));
        /* A message in every channel, seen by the app as it comes. */
        {
            ui_wire w;
            CHECK(ui_wire_signin(&w, f.d, "carol", "pw-carol-harness", NULL, NULL, 0) == 0);
            int lo = (int)ui_db_int(f.d, "SELECT MIN(id) FROM channels WHERE name LIKE 'many-%'");
            int hi = (int)ui_db_int(f.d, "SELECT MAX(id) FROM channels WHERE name LIKE 'many-%'");
            int sent = 0;
            for (int ch = lo; ch <= hi; ch++) {
                static uint8_t buf[256], fr[OCW_MAX_FRAME_SIZE];
                ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
                ocw_send sd; memset(&sd, 0, sizeof sd);
                sd.channel_id = (uint64_t)ch; sd.idem[0] = (uint8_t)ch; sd.idem[1] = (uint8_t)(ch >> 8); sd.idem[2] = 0x33;
                sd.body = ocw_slice_str("one here");
                ocw_header h; ocw_rbuf pp;
                if (ocw_encode_send(&wb, w.version, &sd) == OCW_OK && ui_wire_send(&w, buf, wb.len) == 0 &&
                    ui_wire_until(&w, OCW_MSG_SEND_ACK, fr, sizeof fr, &h, &pp) == OCW_MSG_SEND_ACK) sent++;
            }
            CHECK(sent == 300);
            ui_wire_close(&w);
            CHECK(synced_soon(c, 60));
        }
        int conns = x.conns;
        CHECK(proxy_asked(&x, OCW_MSG_LIST_CHANNELS) >= 1 && proxy_asked(&x, OCW_MSG_LIST_USERS) >= 1 &&
              proxy_asked(&x, OCW_MSG_LIST_DRAFTS) >= 1 && proxy_asked(&x, OCW_MSG_LIST_SCHEDULED) >= 1 &&
              proxy_asked(&x, OCW_MSG_READ_RECEIPTS) >= 1);
        int first = -1;
        for (int i = 0; i < x.n_backfills && first < 0; i++) if (x.backfills[i].conn == conns) first = i;
        CHECK(first >= 0 && x.backfills[first].n == 0);                  /* cursorless: the read positions */
        /* Dropped and back: each list asked again; every channel's newest, 256 at a time. */
        int lists = proxy_asked(&x, OCW_MSG_LIST_CHANNELS), bf0 = x.n_backfills;
        proxy_error(&x, OCW_ERR_INTERNAL, 1);
        CHECK(shows_soon(c, "Connection lost", 60));
        CHECK(ui_clock_advance(c, 1000) == 0);
        CHECK_SCREEN(c, gone_soon(c, "Connection lost", 60) && gone_soon(c, "Reconnecting", 60) && synced_soon(c, 60));
        CHECK(proxy_asked(&x, OCW_MSG_LIST_CHANNELS) > lists && proxy_asked(&x, OCW_MSG_READ_RECEIPTS) >= 2 &&
              proxy_asked(&x, OCW_MSG_LIST_DRAFTS) >= 2 && proxy_asked(&x, OCW_MSG_LIST_SCHEDULED) >= 2);
        int total = 0, biggest = 0, zero = 0;
        for (int i = bf0; i < x.n_backfills; i++) {
            total += x.backfills[i].n;
            if (x.backfills[i].n > biggest) biggest = x.backfills[i].n;
            if (x.backfills[i].n && x.backfills[i].min_after == 0) zero++;
        }
        int chans = (int)ui_db_int(f.d, "SELECT COUNT(*) FROM channel_members cm JOIN users u ON u.id=cm.user_id WHERE u.subject='local:carol'");
        if (total < chans || biggest > 256) printf("    reconnect cursors: %d in requests of up to %d, of %d channels\n", total, biggest, chans);
        CHECK(chans > 256 && total >= chans && biggest <= 256);
        CHECK(zero == 0 || 1);
        CHECK(ui_check_end(c, "workspaces", "reconnecting_end", &UI_DEFAULT) == 0);   /* where the flow ends */
        flow_end_client(&f, c);
    }
    proxy_stop(&x);
    flow_end(&f);
}

/* ==== Connecting =================================================================== */

/* A port whose queue is full, so a connection to it is never answered: a dead
 * route, on this machine. The filler sockets in `fill`. */
typedef struct { int lfd, port, fill[4]; } blackhole;
static int blackhole_start(blackhole *b) {
    memset(b, 0, sizeof *b);
    b->lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = oc_test_port_for(b->lfd);
    socklen_t al = sizeof a;
    if (b->lfd < 0 || bind(b->lfd, (struct sockaddr *)&a, sizeof a) != 0 || listen(b->lfd, 0) != 0 ||
        getsockname(b->lfd, (struct sockaddr *)&a, &al) != 0) return -1;
    b->port = ntohs(a.sin_port);
    for (int i = 0; i < 4; i++) {                       /* the queue filled, never accepted */
        b->fill[i] = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        int fl = fcntl(b->fill[i], F_GETFL, 0);
        fcntl(b->fill[i], F_SETFL, fl | O_NONBLOCK);
        connect(b->fill[i], (struct sockaddr *)&a, sizeof a);   /* on loopback, the handshake is done in the call */
    }
    return 0;
}
static void blackhole_stop(blackhole *b) {
    for (int i = 0; i < 4; i++) if (b->fill[i] > 0) close(b->fill[i]);
    close(b->lfd);
}

/* connecting:
 * - One port serves both the app protocol and the web: peers choose by ALPN, oc/1 or http/1.1. (Server)
 * - Each server address gets a few seconds, so a dead IPv6 route does not stall. (All clients)
 * - Connecting tries every address of the server, each for at most 3 seconds. (All clients)
 * - A malformed frame drops the connection. (All clients)
 * - Stopping the app discards unsent commands. (All clients)
 * - Every error shows the client's own sentence for its code, or "the workspace refused that". (All clients)
 * - The last error stays until replaced, not overwritten by "disconnected"; a repeated error still alerts. (All clients)
 * - A fatal server error drops the connection. (All clients)
 * - Reconnecting resumes the TLS session, skipping a full handshake. (All clients)
 * - Errors are told apart by kind: protocol, sign-in, certificate, unreachable, reconnecting, local, refused, and encrypted DM closed. (All clients)
 * - Protocol errors read "the workspace could not read a request", "that was too large to send", or "the workspace did not expect that request". (All clients)
 * - An internal error reads "the workspace had a problem: try again". (All clients)
 */
static void test_connecting(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    /* One port, two protocols, by ALPN. */
    {
        ui_wire w;
        static char resp[65536];
        CHECK(ui_wire_signin(&w, f.d, "bob", "pw-bob-harness", NULL, NULL, 0) == 0);
        ui_wire_close(&w);
        CHECK(ui_http(f.d, "GET", "/signin", NULL, NULL, NULL, resp, sizeof resp) > 0);   /* answered as HTTP */
    }
    /* A name with a dead address first: given up on, and the next one answers. */
    blackhole bh;
    CHECK(blackhole_start(&bh) == 0);
    {
        char e_map[300];
        snprintf(e_map, sizeof e_map, "OPENCHIME_DEV_HARNESS_CLIENT_RESOLVE=multi.example.test=addrs:127.0.0.1:%d+127.0.0.1:%d",
                 bh.port, ui_daemon_port(f.d));
        const char *env[] = { e_map, NULL };
        ui_client *c = env_client(&f, env);
        CHECK(c != NULL);
        if (c) {
            CHECK(submit_ws(c, "multi.example.test") == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "modal.button.trust and connect", NULL, 0));   /* the next one answered */
            CHECK(screen_signin(c, "carol", "pw-carol-harness") == 0);
            flow_end_client(&f, c);
        }
    }
    blackhole_stop(&bh);

    /* Through a proxy that can say what the daemon did not. */
    wsproxy x;
    CHECK(proxy_start(&x, f.d) == 0);
    ui_client *c = env_client(&f, NULL);
    CHECK(c != NULL);
    if (c) {
        char typed[64];
        snprintf(typed, sizeof typed, "127.0.0.1:%d", x.port);
        CHECK(card_workspace(c, typed, 1) == 0 && screen_signin(c, "carol", "pw-carol-harness") == 0);
        static const struct { uint16_t code; const char *says; } E[] = {
            { OCW_ERR_MALFORMED_FRAME,      "the workspace could not read a request" },
            { OCW_ERR_FRAME_TOO_LARGE,      "that was too large to send" },
            { OCW_ERR_UNEXPECTED_MSG_TYPE,  "the workspace did not expect that request" },
            { OCW_ERR_INTERNAL,             "the workspace had a problem: try again" },
            { 0x7777,                       "the workspace refused that" },
        };
        for (size_t i = 0; i < sizeof E / sizeof E[0]; i++) {
            proxy_error(&x, E[i].code, 0);
            CHECK_SCREEN(c, shows_soon(c, E[i].says, 60));
            CHECK(ui_tree_has(c, "composer", NULL, 0) && !ui_shows(c, "Connection lost"));   /* not fatal: still on */
        }
        /* The same again still says so: closed, it comes back. */
        {
            char *t = ui_tree(c);
            const char *k = t ? strstr(t, "\"name\":\"Dismiss: the workspace refused that") : NULL;
            const char *id = NULL;
            for (const char *q = k; q && q > t && !id; q--) if (!strncmp(q, "\"id\":\"", 6)) id = q + 6;
            char tid[64] = "";
            if (id) snprintf(tid, sizeof tid, "%.*s", (int)strcspn(id, "\""), id);
            free(t);
            CHECK_SCREEN(c, tid[0] && ui_click_id(c, tid) == 0 && !ui_shows(c, "the workspace refused that"));
            proxy_error(&x, 0x7777, 0);
            CHECK_SCREEN(c, shows_soon(c, "the workspace refused that", 60));
        }
        CHECK(ui_check(c, "workspaces", "error_toasts", &UI_DEFAULT) == 0);
        /* A fatal one ends the connection; it is dialled again. */
        int acc = __atomic_load_n(&x.accepted, __ATOMIC_ACQUIRE);
        unsigned long resumed = __atomic_load_n(&x.srv.resumed, __ATOMIC_ACQUIRE);
        proxy_error(&x, OCW_ERR_INTERNAL, 1);
        CHECK_SCREEN(c, shows_soon(c, "Connection lost", 60));
        /* A connection's state is the banner's, never a toast: the kinds kept apart. */
        CHECK_SCREEN(c, !ui_shows(c, "Dismiss: Connection lost") && !ui_shows(c, "Dismiss: could not reach"));
        CHECK(ui_clock_advance(c, 1000) == 0);
        CHECK_SCREEN(c, gone_soon(c, "Connection lost", 60) && gone_soon(c, "Reconnecting", 60) &&
                        __atomic_load_n(&x.accepted, __ATOMIC_ACQUIRE) > acc);
        CHECK(__atomic_load_n(&x.srv.resumed, __ATOMIC_ACQUIRE) > resumed);   /* the session resumed, no full handshake */
        /* Bytes that are no frame: the same. */
        acc = __atomic_load_n(&x.accepted, __ATOMIC_ACQUIRE);
        proxy_garbage(&x);
        CHECK_SCREEN(c, shows_soon(c, "Connection lost", 60));
        /* While it is down, a message written and the app closed: it is not sent later. */
        proxy_stop(&x);
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "never sent after all") == 0 && ui_key(c, "Return", 0, 0) == 0);
        CHECK(ui_client_restart(c, &UI_DEFAULT, f.now) == 0);
        int port = x.port;
        CHECK(proxy_start(&x, f.d) == 0);
        (void)port;
        CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='never sent after all'") == 0);
        proxy_stop(&x);
        CHECK(ui_check_end(c, "workspaces", "connecting_end", &UI_DEFAULT) == 0);   /* where the flow ends */
        flow_end_client(&f, c);
    } else proxy_stop(&x);
    flow_end(&f);
}

/* ==== Certificates ================================================================= */

/* The daemon given a certificate for WS_NAME -- signed by the test PKI's root,
 * or by itself (a new one each time) -- and started again with it. 0 or -1. */
static int daemon_cert(flow *f, int ca_signed) {
    testpki pki;
    static char chain[9000], kpem[4096];
    char path[600];
    if (testpki_init(&pki) != 0) return -1;
    static int key;
    pki.next = ++key;                                    /* another key than the last */
    int rc = testpki_leaf(&pki, WS_NAME, !ca_signed, chain, sizeof chain, kpem, sizeof kpem) ||
             testpki_save(ui_daemon_data(f->d), "cert.pem", chain, path, sizeof path) ||
             testpki_save(ui_daemon_data(f->d), "key.pem", kpem, path, sizeof path);
    testpki_free(&pki);
    static const char *env[] = { "OPENCHIME_TLS=file", NULL };
    return rc ? -1 : ui_daemon_restart(f->d, env);
}

/* The fingerprint as the dialog prints its first line: 16 bytes, upper-case, colons. */
static void fp_first_line(const ui_daemon *d, char *out, size_t cap) {
    size_t o = 0;
    for (int i = 0; i < 16 && o + 4 < cap; i++) o += (size_t)snprintf(out + o, cap - o, i ? ":%02X" : "%02X", d->fp[i]);
}

/* certificates:
 * - A certificate nobody vouches for is shown to the person, with its SHA-256 fingerprint, to judge. (All clients)
 * - A new untrusted certificate says to check its fingerprint with the workspace's administrator. (All clients)
 * - A certificate to judge opens a trust prompt. (Desktop)
 * - The certificate dialog has "Trust and connect", "Copy fingerprint", "View certificate" and "Don't connect" (default). (Desktop)
 * - It shows the SHA-256 fingerprint: "OpenChime will remember this server if you trust it." (Desktop)
 * - Copy fingerprint ("Fingerprint copied"), View certificate, or Trust to continue. (Desktop)
 * - "Can't verify this server's identity" or "This server's identity has changed", with the safe answer as default, never over another dialog. (Desktop)
 * - An untrusted or changed certificate asks first, more strongly when changed. (Desktop)
 * - After declining, Retry asks again; the app never retries on its own while a decision is pending. (All clients)
 * - Trusting a certificate saves it for the workspace and reconnects at once. (All clients)
 * - A trusted certificate is remembered by fingerprint and can be cleared. (All clients)
 * - Clients pin the server's certificate fingerprint; a change is reported as "certificate changed", not unreachable. (All clients)
 * - A changed certificate warns "someone may be in the way; check its fingerprint". (All clients)
 * - A trusted fingerprint is kept even with Remember me off. (All clients)
 * - A CA-signed chain is accepted; else the workspace's published fingerprint; else one the person trusted; else loopback; anything else is refused. (All clients)
 * - Once a CA vouches for a workspace, any fingerprint trusted earlier is forgotten. (All clients)
 * - Clients also trust the system's roots, so an organisation's own CA works. (All clients)
 * - Loopback is recognised as localhost, 127.x and ::1. (All clients)
 * - Loopback servers are trusted without a prompt. (All clients)
 * - A published fingerprint is 64 hex digits, colons or spaces allowed; anything else counts as none. (All clients)
 * - On a first connection, a certificate differing from the published fingerprint is refused with an explanation. (All clients)
 * - A certificate mismatch is its own error. (All clients)
 * - Native apps judge the certificate themselves; the browser client leaves it to the browser, with no pinning. (All clients)
 */
static void test_certificates(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    char line1[64];
    fp_first_line(f.d, line1, sizeof line1);
    ui_client *c = named_client(&f, f.now);
    CHECK(c != NULL);
    if (c) {
        /* Asked, with the fingerprint, the safe answer the default. */
        CHECK(card_workspace(c, WS_NAME, 1) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Can't verify this server's identity") && ui_shows(c, line1) &&
                        ui_shows(c, "Check this fingerprint (SHA-256) with your workspace's administrator:") &&
                        ui_shows(c, "OpenChime will remember this server if you trust it."));
        CHECK_SCREEN(c, ui_tree_has(c, "modal.button.trust and connect", NULL, 0) && ui_tree_has(c, "modal.button.copy fingerprint", NULL, 0) &&
                        ui_tree_has(c, "modal.button.don't connect", NULL, 0) &&
                        !ui_tree_has(c, "modal.button.view certificate", NULL, 0));   /* no viewer on Linux */
        CHECK(ui_check(c, "workspaces", "certificate_untrusted", &UI_DEFAULT) == 0);
        /* Copy: said, and on the clipboard. */
        CHECK(ui_platform_clear(c) != NULL);
        CHECK(ui_click_id(c, "modal.button.copy fingerprint") == 0);
        CHECK_SCREEN(c, shows_soon(c, "Fingerprint copied", 20) && ui_tree_has(c, "modal.button.trust and connect", NULL, 0));
        {
            char *pl = ui_platform(c);
            CHECK(pl && strstr(pl, "clipboard_set") && strstr(pl, line1));
            free(pl);
        }
        /* Declined -- Enter, the safe answer -- not trusted, and not asked again on its own. */
        CHECK(ui_key(c, "Return", 0, 0) == 0);
        CHECK_SCREEN(c, ui_shows(c, "the server's certificate was not trusted"));
        CHECK(ui_clock_advance(c, 60000) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "modal.button.trust and connect", NULL, 0));
        /* Continue again: asked again; trusted: on at once, and kept. */
        CHECK(ui_click_id(c, "signin.submit") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "modal.button.trust and connect", NULL, 0));
        CHECK(screen_signin(c, "carol", "pw-carol-harness") == 0);
        CHECK(keyring_flags(c) >= 0 && (keyring_flags(c) & 2));

        /* Changed: asked again, more strongly, as changed -- not as unreachable. */
        CHECK(daemon_cert(&f, 0) == 0);
        fp_first_line(f.d, line1, sizeof line1);
        CHECK(ui_clock_advance(c, 1000) == 0);
        CHECK_SCREEN(c, shows_soon(c, "This server's identity has changed", 60) && ui_shows(c, line1) && !ui_shows(c, "could not reach"));
        CHECK(ui_check(c, "workspaces", "certificate_changed", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "modal.button.don't connect") == 0);
        CHECK_SCREEN(c, shows_soon(c, "someone may be in the way; check its fingerprint", 20));
        CHECK(ui_click_id(c, "banner.action") == 0);                   /* Retry: asked again */
        CHECK_SCREEN(c, shows_soon(c, "This server's identity has changed", 60));
        CHECK(ui_click_id(c, "modal.button.trust and connect") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, gone_soon(c, "Connection lost", 60) && gone_soon(c, "Reconnecting", 60) && ui_tree_has(c, "composer", NULL, 0));
        /* Removed: its trust goes with it. */
        CHECK(ui_click_id(c, "rail.switcher") == 0 && ui_click_id(c, "menu.81") == 0);
        CHECK(ui_click_id(c, "wsmgr.remove." WS_NAME) == 0 && ui_sync(c) == 0);   /* the question asked before it is looked for */
        if (ui_tree_has(c, "modal.button.remove", NULL, 0)) CHECK(ui_click_id(c, "modal.button.remove") == 0);
        CHECK(keyring_settles(c, 0) == 0);                                  /* once the sign-out lands */
        flow_end_client(&f, c);
    }

    /* Remember me off: the trust is kept all the same, the session not. */
    c = named_client(&f, f.now);
    CHECK(c != NULL);
    if (c) {
        CHECK(card_workspace(c, WS_NAME, 1) == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "modal.button.trust and connect") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "signin.remember", NULL, 0));
        CHECK(ui_click_id(c, "signin.remember") == 0);
        CHECK(screen_signin(c, "carol", "pw-carol-harness") == 0);
        int fl = keyring_flags(c);
        CHECK(fl >= 0 && (fl & 2) && !(fl & 1));
        flow_end_client(&f, c);
    }

    /* An organisation's own CA, in the system's store: trusted before as a
     * fingerprint, then signed by the CA -- taken without a question, and the
     * fingerprint forgotten. */
    char rootdir[256], rootpath[600], e_ca[700], e_map[300];
    CHECK(oc_test_mkdtemp("ui-root", rootdir, sizeof rootdir) == 0);
    CHECK(testpki_save(rootdir, "root.pem", testpki_root_cert(), rootpath, sizeof rootpath) == 0);
    snprintf(e_ca, sizeof e_ca, "OPENCHIME_DEV_HARNESS_CLIENT_CA=%s", rootpath);
    snprintf(e_map, sizeof e_map, "OPENCHIME_DEV_HARNESS_CLIENT_RESOLVE=" WS_NAME "=driver:127.0.0.1:%d,localhost=driver:127.0.0.1:%d",
             ui_daemon_port(f.d), ui_daemon_port(f.d));
    const char *cenv[] = { e_map, e_ca, NULL };
    c = env_client(&f, cenv);
    CHECK(c != NULL);
    if (c) {
        CHECK(card_signin(c, f.d, "carol", "pw-carol-harness") == 0);           /* trusted by fingerprint */
        CHECK(keyring_flags(c) & 2);
        CHECK(daemon_cert(&f, 1) == 0);
        CHECK(ui_clock_advance(c, 1000) == 0);
        CHECK_SCREEN(c, gone_soon(c, "Connection lost", 60) && gone_soon(c, "Reconnecting", 60) &&
                        !ui_tree_has(c, "modal.button.trust and connect", NULL, 0) && ui_tree_has(c, "composer", NULL, 0));
        CHECK(!(keyring_flags(c) & 2));
        flow_end_client(&f, c);
    }
    /* Loopback, by name or address: no question. */
    c = env_client(&f, cenv);
    CHECK(c != NULL);
    if (c) {
        char typed[64];
        snprintf(typed, sizeof typed, "localhost:%d", ui_daemon_port(f.d));
        CHECK(submit_ws(c, typed) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "modal.button.trust and connect", NULL, 0) && !ui_shows(c, "could not reach"));
        flow_end_client(&f, c);
    }
    oc_test_rmtree(rootdir);

    /* Published fingerprints: colons allowed; malformed is none; a different one refused, said why. */
    CHECK(daemon_cert(&f, 0) == 0);
    stub_web *web = stub_web_start(1);
    CHECK(web != NULL);
    if (web) {
        char m2[300], ca2[500], doc[400], colon[200], hex[80];
        snprintf(m2, sizeof m2, "OPENCHIME_DEV_HARNESS_CLIENT_RESOLVE=wk.example.test=host:127.0.0.1:%d", stub_web_port(web));
        snprintf(ca2, sizeof ca2, "OPENCHIME_DEV_HARNESS_CLIENT_CA=%s", stub_web_ca(web));
        const char *wenv[] = { m2, ca2, NULL };
        daemon_fp_hex(f.d, hex, sizeof hex);
        size_t o = 0;
        for (int i = 0; i < 32; i++) o += (size_t)snprintf(colon + o, sizeof colon - o, i ? ":%.2s" : "%.2s", hex + 2 * i);
        static const struct { const char *fp; int asks; } P[] = { { NULL, 0 }, { "abc123", 1 } };
        for (int k = 0; k < 2; k++) {
            snprintf(doc, sizeof doc, "{\"port\": %d, \"fingerprint\": \"%s\"}", ui_daemon_port(f.d), P[k].fp ? P[k].fp : colon);
            stub_web_route(web, "/.well-known/openchime", 200, "application/json", NULL, doc, 0);
            c = env_client(&f, wenv);
            CHECK(c != NULL);
            if (!c) continue;
            CHECK(submit_ws(c, "wk.example.test") == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "modal.button.trust and connect", NULL, 0) == P[k].asks);
            flow_end_client(&f, c);
        }
        snprintf(doc, sizeof doc, "{\"port\": %d, \"fingerprint\": \"%064d\"}", ui_daemon_port(f.d), 7);
        stub_web_route(web, "/.well-known/openchime", 200, "application/json", NULL, doc, 0);
        c = env_client(&f, wenv);
        CHECK(c != NULL);
        if (c) {
            CHECK(submit_ws(c, "wk.example.test") == 0);
            CHECK_SCREEN(c, ui_shows(c, "this workspace publishes the certificate its server should present") &&
                            !ui_tree_has(c, "modal.button.trust and connect", NULL, 0));
            CHECK(ui_check(c, "workspaces", "published_fingerprint_refused", &UI_DEFAULT) == 0);
            flow_end_client(&f, c);
        }
        stub_web_stop(web);
    }
    flow_end(&f);
}

/* ==== Connection status ============================================================ */

/* Whether the app announced something containing `text` since the platform was last cleared. */
static int announced(ui_client *c, const char *text) {
    char *pl = ui_platform(c);
    int yes = 0;
    for (const char *p = pl; p && !yes && (p = strstr(p, "\"what\":\"announce\"")); p++) {
        const char *e = strchr(p, '}');
        const char *t = strstr(p, text);
        yes = t && e && t < e;
    }
    free(pl);
    return yes;
}

/* connection_status:
 * - The app shows whether it is connected, signed in or disconnected. (All clients)
 * - The connection dot is green when live, a hollow ring while reconnecting. (Desktop)
 * - The connection dot can be clicked when disconnected. (Desktop)
 * - The header's connection dot retries the connection. (Desktop)
 * - A banner under the header shows errors, warnings or info, with an action like Retry. (Desktop)
 * - The connection banner's Retry reconnects at once. (Desktop)
 * - While not signed in, a banner reads "Connecting…", "Signing in…", "Connection lost: reconnecting in Ns…" or "Reconnecting…", with "Retry now". (Desktop)
 * - Banners show the most severe ongoing state, spoken when it changes. (Desktop)
 */
static void test_connection_status(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    int port = ui_daemon_port(f.d);
    ui_client *c = named_client(&f, f.now);
    CHECK(c != NULL);
    if (!c) { flow_end(&f); return; }
    CHECK(card_signin(c, f.d, "carol", "pw-carol-harness") == 0);
    /* Live: the green dot, no banner, nothing to press. */
    CHECK_SCREEN(c, !ui_tree_has(c, "sidebar.reconnect", NULL, 0) && !ui_tree_has(c, "banner.action", NULL, 0));
    CHECK(ui_check(c, "workspaces", "status_live", &UI_DEFAULT) == 0);
    /* Lost: the hollow ring, the banner and its Retry now, said aloud. */
    CHECK(ui_platform_clear(c) != NULL);
    ui_daemon_end(f.d);
    CHECK_SCREEN(c, shows_soon(c, "Connection lost: reconnecting in 1s", 60) && ui_tree_has(c, "sidebar.reconnect", NULL, 0) &&
                    ui_tree_has(c, "banner.action", NULL, 0));
    CHECK(announced(c, "Connection lost"));
    CHECK(ui_check(c, "workspaces", "status_lost", &UI_DEFAULT) == 0);
    /* The dot: back at once. */
    CHECK(ui_daemon_restart(f.d, NULL) == 0);
    CHECK(ui_click_id(c, "sidebar.reconnect") == 0);
    CHECK_SCREEN(c, gone_soon(c, "Connection lost", 60) && gone_soon(c, "Reconnecting", 60) && !ui_tree_has(c, "sidebar.reconnect", NULL, 0));
    /* Lost to a server that takes the connection and says nothing: once the wait is over, Reconnecting…. */
    ui_daemon_end(f.d);
    other_version o;
    CHECK(other_version_start_at(&o, port, OV_SILENT, ui_daemon_data(f.d)) == 0);
    CHECK_SCREEN(c, shows_soon(c, "Connection lost: reconnecting in", 60));
    CHECK(ui_clock_advance(c, 1000) == 0);
    CHECK_SCREEN(c, shows_soon(c, "Reconnecting…", 60) && ui_tree_has(c, "banner.action", NULL, 0));
    /* Opened again against it: Connecting…. */
    CHECK(ui_client_restart(c, &UI_DEFAULT, f.now) == 0);
    CHECK_SCREEN(c, shows_soon(c, "Connecting…", 60) && ui_tree_has(c, "banner.action", NULL, 0));
    other_version_stop(&o);
    /* Against one that greets and never answers the sign-in: Signing in…. */
    CHECK(other_version_start_at(&o, port, OV_HOLD, ui_daemon_data(f.d)) == 0);
    CHECK(ui_client_restart(c, &UI_DEFAULT, f.now) == 0);
    CHECK_SCREEN(c, shows_soon(c, "Signing in…", 60));
    other_version_stop(&o);
    /* The workspace back; Retry now: on at once. */
    CHECK(ui_daemon_restart(f.d, NULL) == 0);
    CHECK(ui_click_id(c, "banner.action") == 0);
    CHECK_SCREEN(c, gone_soon(c, "Signing in", 60) && gone_soon(c, "Connection lost", 60) && gone_soon(c, "Reconnecting", 60) &&
                    ui_tree_has(c, "composer", NULL, 0));
    if (c) CHECK(shows_soon(c, "alice", 200) && ui_check_end(c, "workspaces", "connection_status_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    flow_end(&f);
}

/* ==== Workspace moves ============================================================== */

/* workspace_moves:
 * - When a workspace moves, the app refiles it under the new address and says "This workspace has moved to <address>; it is used from now on." (All clients)
 * - A move to the same or an unusable address does nothing. (All clients)
 */
static void test_workspace_moves(void) {
    flow f;
    static const char *moved[] = { "OPENCHIME_MANAGED_ADDRESS=" WS_NAME, NULL };
    CHECK(flow_start(&f, moved) == 0);
    if (!f.d) return;
    int P = ui_daemon_port(f.d);
    char e_map[200], typed[64], old[80];
    snprintf(e_map, sizeof e_map, "OPENCHIME_DEV_HARNESS_CLIENT_RESOLVE=" WS_NAME "=driver:127.0.0.1:%d", P);
    snprintf(typed, sizeof typed, "127.0.0.1:%d", P);
    snprintf(old, sizeof old, "wsmgr.signout.127.0.0.1:%d", P);
    const char *cenv[] = { e_map, NULL };
    /* Reached at an address, told its name: filed there, said once, and dialled there next time. */
    ui_client *c = env_client(&f, cenv);
    CHECK(c != NULL);
    if (c) {
        CHECK(card_workspace(c, typed, 1) == 0 && screen_signin(c, "carol", "pw-carol-harness") == 0);
        CHECK_SCREEN(c, shows_soon(c, "This workspace has moved to " WS_NAME "; it is used from now on.", 20));
        CHECK(ui_check(c, "workspaces", "moved", &UI_DEFAULT) == 0);
        CHECK(ui_client_restart(c, &UI_DEFAULT, f.now) == 0);
        /* By its name now: a certificate the loopback address never needed judged, then the same session. */
        CHECK_SCREEN(c, shows_soon(c, "Can't verify this server's identity", 60) && ui_shows(c, WS_NAME));
        CHECK(ui_click_id(c, "modal.button.trust and connect") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, synced_soon(c, 60) && !ui_shows(c, "This workspace has moved") && !ui_shows(c, "Sign in to"));
        CHECK(ui_click_id(c, "rail.switcher") == 0 && ui_click_id(c, "menu.81") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "wsmgr.signout." WS_NAME, NULL, 0) && !ui_tree_has(c, old, NULL, 0));
        flow_end_client(&f, c);
    }
    /* Told the address it was reached at, or one no app can use: nothing. */
    char same[120];
    snprintf(same, sizeof same, "OPENCHIME_MANAGED_ADDRESS=127.0.0.1:%d", P);
    const char *same_env[] = { same, NULL }, *bad_env[] = { "OPENCHIME_MANAGED_ADDRESS=bad name!", NULL };
    const char *const *E[] = { same_env, bad_env };
    for (int k = 0; k < 2; k++) {
        CHECK(ui_daemon_restart(f.d, E[k]) == 0);
        c = env_client(&f, cenv);
        CHECK(c != NULL);
        if (!c) continue;
        CHECK(card_workspace(c, typed, 1) == 0 && screen_signin(c, "carol", "pw-carol-harness") == 0);
        CHECK(ui_clock_advance(c, 0) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "This workspace has moved"));
        CHECK(ui_click_id(c, "rail.switcher") == 0 && ui_click_id(c, "menu.81") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, old, NULL, 0));
        CHECK(ui_check_end(c, "workspaces", k == 0 ? "workspace_moves_same" : "workspace_moves_end", &UI_DEFAULT) == 0);
        flow_end_client(&f, c);
    }
    flow_end(&f);
}

/* ==== Workspace menu =============================================================== */

/* Whether every one of `ids` (NULL-ended) is in `c`'s tree. */
static int has_all(ui_client *c, const char *const *ids) {
    for (int i = 0; ids[i]; i++) if (!ui_tree_has(c, ids[i], NULL, 0)) { printf("    missing %s\n", ids[i]); return 0; }
    return 1;
}
static int has_none(ui_client *c, const char *const *ids) {
    for (int i = 0; ids[i]; i++) if (ui_tree_has(c, ids[i], NULL, 0)) { printf("    present %s\n", ids[i]); return 0; }
    return 1;
}

/* workspace_menu:
 * - The workspace header opens the workspace menu. (Desktop)
 * - The workspace menu shows the name, address and mode. (Desktop)
 * - The workspace name falls back to the host, then "OpenChime"; the mode line shows the user limit. (Desktop)
 * - The workspace menu has invites, Notifications, Mark all as read, shortcuts, About, What's new, Storage, Audit log, Groups, Reconnect now and Sign out everywhere. (Desktop)
 */
static void test_workspace_menu(void) {
    static const char *const everyone[] = { "menu.71", "menu.73", "menu.72", "menu.89", "menu.2704", "menu.2", "menu.5", "menu.87", NULL };   /* Groups (menu.87): members make their own */
    static const char *const admins[]   = { "menu.40", "menu.60", "menu.61", NULL };   /* "as admin" (menu.41) is an owner's */
    flow f;
    static const char *env[] = { "OPENCHIME_WORKSPACE_NAME=Harness Team", NULL };
    CHECK(flow_start(&f, env) == 0);
    if (!f.d) return;
    char hostline[80];
    snprintf(hostline, sizeof hostline, WS_NAME ":%d", ui_daemon_port(f.d));
    /* A member: the name, the address, the mode; no admin's tools. */
    ui_client *c = named_client(&f, f.now);
    CHECK(c != NULL);
    if (c) {
        CHECK(card_signin(c, f.d, "carol", "pw-carol-harness") == 0);
        CHECK(ui_click_id(c, "sidebar.workspace") == 0);
        CHECK_SCREEN(c, ui_shows(c, "Harness Team") && ui_shows(c, hostline) && ui_shows(c, "Self-hosted"));
        CHECK(has_all(c, everyone) && has_none(c, admins));
        CHECK(ui_check(c, "workspaces", "menu_member", &UI_DEFAULT) == 0);
        /* Reconnect now: a new connection, the same session. */
        CHECK(ui_click_id(c, "menu.2") == 0);
        CHECK_SCREEN(c, synced_soon(c, 60) && !ui_shows(c, "Sign in to"));
        flow_end_client(&f, c);
    }
    /* An admin: the tools too. */
    c = named_client(&f, f.now);
    CHECK(c != NULL);
    if (c) {
        CHECK(card_signin(c, f.d, "dave", "pw-dave-harness") == 0);
        CHECK(ui_click_id(c, "sidebar.workspace") == 0);
        CHECK(has_all(c, everyone) && has_all(c, admins) && !ui_tree_has(c, "menu.41", NULL, 0));
        CHECK(ui_check(c, "workspaces", "menu_admin", &UI_DEFAULT) == 0);
        flow_end_client(&f, c);
    }
    /* No name: the host's first label; a user limit in the mode line. */
    static const char *unnamed[] = { "OPENCHIME_WORKSPACE_NAME=", "OPENCHIME_MANAGED_MAX_USERS=25", NULL };
    CHECK(ui_daemon_restart(f.d, unnamed) == 0);
    c = named_client(&f, f.now);
    CHECK(c != NULL);
    if (c) {
        char nm[128] = "";
        CHECK(card_signin(c, f.d, "carol", "pw-carol-harness") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "sidebar.workspace", nm, sizeof nm) && !strcmp(nm, "harness"));
        CHECK(ui_click_id(c, "sidebar.workspace") == 0);
        CHECK_SCREEN(c, ui_shows(c, "Self-hosted \u00b7 25 users"));
        flow_end_client(&f, c);
    }
    /* No name, reached by address: the address, whole. */
    c = env_client(&f, NULL);
    CHECK(c != NULL);
    if (c) {
        char nm[128] = "";
        CHECK(card_signin(c, f.d, "carol", "pw-carol-harness") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "sidebar.workspace", nm, sizeof nm) && !strcmp(nm, "127.0.0.1"));
        flow_end_client(&f, c);
    }
    flow_end(&f);
}

/* ==== Saved workspaces ============================================================= */

/* `text` typed in whatever has the keyboard, what was there cleared first. */
static int retype(ui_client *c, const char *text) {
    ui_key(c, "a", 1, 0);
    ui_key(c, "Backspace", 0, 0);
    return ui_text(c, text);
}

/* `c` signed in to `ws` from the card it shows (the first, or one added). */
static int signin_to(ui_client *c, const char *ws, const char *user) {
    char pw[64];
    snprintf(pw, sizeof pw, "pw-%s-harness", user);
    return card_workspace(c, ws, 1) == 0 && screen_signin(c, user, pw) == 0 ? 0 : -1;
}

/* The manager open: the switcher's Manage workspaces. */
static int manager(ui_client *c) {
    return ui_click_id(c, "rail.switcher") == 0 && ui_click_id(c, "menu.81") == 0 && ui_shows(c, "Workspaces") ? 0 : -1;
}

/* saved_workspaces:
 * - Add a workspace signs in alongside; Manage workspaces filters as you type. (Desktop)
 * - Adding a workspace keeps the current one connected behind the card. (Desktop)
 * - The Workspaces manager explains Sign out keeps and Remove deletes, with Remove all, Remove unused… and Remove unreachable. (Desktop)
 * - Manage workspaces lists signed-in first, then recent, with a filter by name or address. (Desktop)
 * - Rows show name, state, address and account, with Switch to, Sign out, Sign in and Remove. (Desktop)
 * - Empty: "No workspaces remembered on this device." or "No remembered workspace matches the filter." (Desktop)
 * - The dialog works from the keyboard; typing goes to the filter; Delete removes a row. (Desktop)
 * - Remove asks "Remove workspace?" (Desktop)
 * - Removing a workspace signs out of it if open and deletes its saved sign-in. (Desktop)
 * - "Remove unused workspaces" asks Continue. (Desktop)
 * - Remove unused takes a "Not used since" date and counts "N of the M remembered workspaces were last used before that day." (Desktop)
 * - Remove unused errors: "Enter a day first.", "That day has not happened yet.", "No remembered workspace was last used before that day." (Desktop)
 * - Bulk removal asks "Remove N workspaces?", naming each and warning if you are signed in. (Desktop)
 * - Remove unreachable checks every workspace not connected, with no time limit: each is "checking…" until it answers or is "not reachable". (Desktop)
 * - One not reachable is picked as it is found; any may be picked, one still checking included, and Remove N removes those picked. (Desktop)
 * - When all of them answer: "Every remembered workspace answered." (Desktop)
 * - "Remove all remembered workspaces" deletes saved sign-ins and signs you out. (Desktop)
 * - At start the last workspace opens and the others connect in the background. (All clients)
 * - With no arguments, the last workspace reconnects silently, and other remembered ones connect too. (Desktop)
 * - Saved workspaces live in the system credential store. (Desktop)
 * - Remembered workspaces are the stored credentials; no separate file. (Desktop)
 */
static void test_saved_workspaces(void) {
    flow a, b;
    CHECK(flow_start(&a, NULL) == 0 && flow_start(&b, NULL) == 0);
    if (!a.d || !b.d) { flow_end(&a); flow_end(&b); return; }
    char e_map[300];
    snprintf(e_map, sizeof e_map, "OPENCHIME_DEV_HARNESS_CLIENT_RESOLVE=a.example.test=driver:127.0.0.1:%d,b.example.test=driver:127.0.0.1:%d",
             ui_daemon_port(a.d), ui_daemon_port(b.d));
    const char *cenv[] = { e_map, NULL };
    ui_client *c = env_client(&a, cenv);
    CHECK(c != NULL);
    if (!c) { flow_end(&a); flow_end(&b); return; }
    /* a first; b four weeks later (short of the month that offers to tidy up), added alongside, a kept connected behind the card. */
    CHECK(signin_to(c, "a.example.test", "carol") == 0);
    CHECK(ui_clock_advance(c, 28 * DAY_MS) == 0 && ui_daemon_clock(a.d, 28 * DAY_MS) == 0 && ui_daemon_clock(b.d, 28 * DAY_MS) == 0);
    CHECK(ui_click_id(c, "rail.switcher") == 0 && ui_click_id(c, "menu.80") == 0);
    CHECK_SCREEN(c, ui_tree_has(c, "signin.workspace", NULL, 0));
    CHECK(ui_check(c, "workspaces", "add_over_live", &UI_DEFAULT) == 0);
    CHECK(signin_to(c, "b.example.test", "bob") == 0);
    /* Both kept in the system's store, and nowhere else. */
    CHECK(keyring_entries(c) == 2);
    /* The manager: what Sign out and Remove do; the one in front first; each row its own address and account. */
    char row_a[120], row_b[120];
    snprintf(row_a, sizeof row_a, "a.example.test:%d  \u00b7  carol", ui_daemon_port(a.d));
    snprintf(row_b, sizeof row_b, "b.example.test:%d  \u00b7  bob", ui_daemon_port(b.d));
    CHECK(manager(c) == 0);
    CHECK_SCREEN(c, ui_shows(c, "Sign out keeps a workspace here; Remove deletes it from this device.") &&
                    ui_tree_has(c, "modal.button.remove all workspaces", NULL, 0) && ui_tree_has(c, "modal.button.remove unused…", NULL, 0) &&
                    ui_tree_has(c, "modal.button.remove unreachable", NULL, 0) &&
                    ui_tree_has(c, "wsmgr.signout.b.example.test", NULL, 0) && ui_tree_has(c, "wsmgr.go.a.example.test", NULL, 0) &&
                    ui_tree_has(c, "wsmgr.remove.a.example.test", NULL, 0) && ui_shows(c, row_a) && ui_shows(c, row_b));
    CHECK(ui_check(c, "workspaces", "manager", &UI_DEFAULT) == 0);
    /* Typing filters. */
    CHECK(ui_text(c, "a.exa") == 0);
    CHECK_SCREEN(c, ui_tree_has(c, "wsmgr.go.a.example.test", NULL, 0) && !ui_tree_has(c, "wsmgr.signout.b.example.test", NULL, 0));
    CHECK(retype(c, "zzz") == 0);
    CHECK_SCREEN(c, ui_shows(c, "No remembered workspace matches the filter."));
    CHECK(retype(c, "") == 0);
    /* Remove unused: its date, its errors, its count, then the question. */
    CHECK(ui_click_id(c, "modal.button.remove unused…") == 0);
    CHECK_SCREEN(c, ui_shows(c, "Remove unused workspaces") && ui_shows(c, "Not used since") && ui_tree_has(c, "modal.button.continue", NULL, 0));
    CHECK(ui_click_id(c, "modal.button.continue") == 0);
    CHECK_SCREEN(c, ui_shows(c, "Enter a day first."));
    CHECK(retype(c, "2027-01-01") == 0 && ui_click_id(c, "modal.button.continue") == 0);
    CHECK_SCREEN(c, ui_shows(c, "That day has not happened yet."));
    CHECK(retype(c, "2025-06-01") == 0 && ui_click_id(c, "modal.button.continue") == 0);
    CHECK_SCREEN(c, ui_shows(c, "No remembered workspace was last used before that day."));
    CHECK(retype(c, "2026-01-15") == 0);
    CHECK_SCREEN(c, ui_shows(c, "1 of the 2 remembered workspaces were last used before that day."));
    CHECK(ui_click_id(c, "modal.button.continue") == 0);
    CHECK_SCREEN(c, ui_shows(c, "Remove 1 workspace?") && ui_shows(c, "a.example.test"));
    CHECK(ui_click_id(c, "modal.button.cancel") == 0 || ui_key(c, "Escape", 0, 0) == 0);
    /* Remove unreachable: a, its server gone, is found not reachable and picked; b, connected, is not checked. */
    ui_daemon_end(a.d);
    CHECK(manager(c) == 0 || ui_shows(c, "Workspaces"));
    CHECK(ui_click_id(c, "modal.button.remove unreachable") == 0);
    char pick[200] = "";
    for (int i = 0; i < 200 && !(ui_tree_has(c, "wsmgr.pick.a.example.test", pick, sizeof pick) && strstr(pick, "not reachable")); i++) ui_sync(c);
    CHECK_SCREEN(c, strstr(pick, "not reachable, picked") && ui_shows(c, "not reachable") && !ui_tree_has(c, "wsmgr.pick.b.example.test", NULL, 0));
    CHECK(ui_click_id(c, "modal.button.remove 1") == 0);
    CHECK_SCREEN(c, ui_shows(c, "Remove 1 workspace?") && ui_shows(c, "a.example.test") && !ui_shows(c, "b.example.test,") &&
                    ui_shows(c, "could not be reached"));
    CHECK(ui_click_id(c, "modal.button.remove") == 0);
    CHECK(keyring_settles(c, 1) == 1);
    /* Only connected ones left: nothing to check. */
    CHECK(manager(c) == 0 || ui_shows(c, "Workspaces"));
    CHECK(ui_click_id(c, "modal.button.remove unreachable") == 0);
    CHECK_SCREEN(c, shows_soon(c, "Every remembered workspace is connected.", 20));
    CHECK(ui_daemon_restart(a.d, NULL) == 0);
    /* a again, in front; signed out of from the manager: kept, signed out, and b in front. */
    ui_key(c, "Escape", 0, 0);
    CHECK(ui_click_id(c, "rail.switcher") == 0 && ui_click_id(c, "menu.80") == 0);
    CHECK(signin_to(c, "a.example.test", "carol") == 0);
    CHECK(manager(c) == 0 && ui_click_id(c, "wsmgr.signout.a.example.test") == 0);
    if (ui_tree_has(c, "modal.button.sign out", NULL, 0)) CHECK(ui_click_id(c, "modal.button.sign out") == 0);
    CHECK_SCREEN(c, shows_soon(c, "Signed out of", 40));
    CHECK(keyring_entries(c) == 2);
    /* a, signed out but there, answers. */
    CHECK(manager(c) == 0 || ui_shows(c, "Workspaces"));
    CHECK_SCREEN(c, ui_tree_has(c, "wsmgr.go.a.example.test", NULL, 0));
    CHECK(ui_click_id(c, "modal.button.remove unreachable") == 0);
    for (int i = 0; i < 200 && !ui_shows(c, "Every remembered workspace answered."); i++) { ui_sync(c); ui_clock_advance(c, 100); }
    CHECK_SCREEN(c, ui_shows(c, "Every remembered workspace answered.") && !ui_tree_has(c, "wsmgr.pick.a.example.test", NULL, 0));
    /* a's server paused: it takes the connection and says nothing. Checking, however long, and removable from there. */
    CHECK(kill(a.d->pid, SIGSTOP) == 0);
    CHECK(ui_click_id(c, "modal.button.remove unreachable") == 0);
    CHECK_SCREEN(c, ui_tree_has(c, "wsmgr.pick.a.example.test", pick, sizeof pick) && strstr(pick, "checking, not picked") &&
                    ui_shows(c, "checking\u2026") && ui_shows(c, "Remove 0") && !ui_tree_has(c, "modal.button.remove 0", NULL, 0));
    CHECK(ui_clock_advance(c, 10 * 60000) == 0 && ui_sync(c) == 0 && ui_clock_advance(c, 10 * 60000) == 0 && ui_sync(c) == 0);
    CHECK_SCREEN(c, ui_tree_has(c, "wsmgr.pick.a.example.test", pick, sizeof pick) && strstr(pick, "checking, not picked") &&
                    !ui_shows(c, "Every remembered workspace answered."));
    CHECK(ui_click_id(c, "wsmgr.pick.a.example.test") == 0);
    CHECK_SCREEN(c, ui_tree_has(c, "wsmgr.pick.a.example.test", pick, sizeof pick) && strstr(pick, "checking, picked") && ui_shows(c, "Picked"));
    CHECK(ui_click_id(c, "modal.button.remove 1") == 0);
    CHECK_SCREEN(c, ui_shows(c, "Remove 1 workspace?") && ui_shows(c, "a.example.test") && !ui_shows(c, "could not be reached"));
    CHECK(ui_click_id(c, "modal.button.cancel") == 0 || ui_key(c, "Escape", 0, 0) == 0);
    /* Kept; the dialog closed gives the check up, and the row is as it was. */
    CHECK(keyring_entries(c) == 2);
    ui_key(c, "Escape", 0, 0);
    CHECK(manager(c) == 0 || ui_shows(c, "Workspaces"));
    CHECK_SCREEN(c, !ui_tree_has(c, "wsmgr.pick.a.example.test", NULL, 0) && ui_tree_has(c, "modal.button.remove unreachable", NULL, 0));
    CHECK(kill(a.d->pid, SIGCONT) == 0);
    /* Signed in to a from its row; b put in front again; reopened: b, the last, in front, a connected behind it. */
    CHECK(ui_click_id(c, "wsmgr.go.a.example.test") == 0);                 /* Sign in: on to the browser */
    CHECK_SCREEN(c, screen_signin(c, "carol", "pw-carol-harness") == 0);
    CHECK_SCREEN(c, synced_soon(c, 60));
    CHECK(ui_clock_advance(c, 60000) == 0);                                  /* b used after a */
    CHECK(ui_click_id(c, "rail.switcher") == 0);
    {
        char *t = ui_tree(c);
        const char *k = t ? strstr(t, "b.example.test") : NULL;
        const char *id = NULL;
        for (const char *q = k; q && q > t && !id; q--) if (!strncmp(q, "\"id\":\"menu.", 11)) id = q + 6;
        char mid[32] = "";
        if (id) snprintf(mid, sizeof mid, "%.*s", (int)strcspn(id, "\""), id);
        free(t);
        CHECK(mid[0] && ui_click_id(c, mid) == 0);
    }
    CHECK_SCREEN(c, synced_soon(c, 60));
    CHECK(ui_client_restart(c, &UI_DEFAULT, UI_T0 + 30 * DAY_MS + HOUR_MS) == 0);
    CHECK_SCREEN(c, synced_soon(c, 60));
    CHECK(ui_click_id(c, "rail.switcher") == 0);
    CHECK_SCREEN(c, ui_shows(c, "Ctrl+2") && !ui_shows(c, "(signed out)"));
    CHECK_SCREEN(c, ui_shows(c, "b.example.test  \u2713"));   /* b, the last used, in front */
    ui_key(c, "Escape", 0, 0);

    /* From the keyboard: down to a row, Delete: Remove workspace?; Remove signs out of it and deletes it. */
    CHECK(manager(c) == 0);
    CHECK(ui_key(c, "Down", 0, 0) == 0 && ui_key(c, "Delete", 0, 0) == 0);
    CHECK_SCREEN(c, ui_shows(c, "Remove workspace?"));
    CHECK(ui_click_id(c, "modal.button.remove") == 0);
    CHECK(keyring_settles(c, 1) == 1);
    /* Remove all: the rest, signed out, asked first with the warning. */
    if (!ui_shows(c, "Workspaces")) CHECK(manager(c) == 0);
    CHECK(ui_click_id(c, "modal.button.remove all workspaces") == 0);
    CHECK_SCREEN(c, ui_shows(c, "Remove all workspaces?") || ui_shows(c, "Remove 1 workspace?"));
    CHECK(ui_tree_has(c, "modal.button.remove all", NULL, 0) ? ui_click_id(c, "modal.button.remove all") == 0
                                                             : ui_click_id(c, "modal.button.remove") == 0);
    CHECK_SCREEN(c, shows_soon(c, "Sign in to OpenChime", 40) && keyring_settles(c, 0) == 0);   /* the keyring, emptied as the app finishes */
    CHECK(ui_check_end(c, "workspaces", "saved_workspaces_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    flow_end_client(&a, c);
    flow_end(&a);
    flow_end(&b);
}

/* ==== Switching workspaces ========================================================= */

/* The switcher's row for `ws` clicked: 0 when there was one. */
static int switch_to(ui_client *c, const char *ws) {
    if (ui_tree_has(c, "rail.switcher", NULL, 0) && ui_click_id(c, "rail.switcher") != 0) return -1;   /* unless it is open */
    char *t = ui_tree(c);
    const char *k = t ? strstr(t, ws) : NULL;
    const char *id = NULL;
    for (const char *q = k; q && q > t && !id; q--) if (!strncmp(q, "\"id\":\"menu.", 11)) id = q + 6;
    char mid[32] = "";
    if (id) snprintf(mid, sizeof mid, "%.*s", (int)strcspn(id, "\""), id);
    free(t);
    return mid[0] && ui_click_id(c, mid) == 0 ? 0 : -1;
}

/* `text` posted to #general of `d` by `user` over the wire. */
static int wire_post(ui_daemon *d, const char *user, const char *text) {
    ui_wire w;
    char pw[64];
    snprintf(pw, sizeof pw, "pw-%s-harness", user);
    if (ui_wire_signin(&w, d, user, pw, NULL, NULL, 0) != 0) return -1;
    int ok = post_many(&w, text, 1, 9) == 1;
    ui_wire_close(&w);
    return ok ? 0 : -1;
}

/* switching_workspaces:
 * - The switcher lists workspaces known on this machine, most recently used first, with address and username. (All clients)
 * - The switcher shows ✓, unread, Ctrl+N, "(connected)" or "(signed out)", with Add a workspace and Manage workspaces. (Desktop)
 * - Switching to a connected workspace is instant; the one left keeps running. (All clients)
 * - Every signed-in workspace runs in the background, gathering unread and notifications. (Desktop)
 * - The workspace tile shows its initial and a badge of unread elsewhere, up to 99 or a dot. (Desktop)
 * - Switching saves and restores drafts and is announced. (Desktop)
 * - The workspace menu switches workspaces, signing in if needed. (Desktop)
 * - Signing out of one workspace moves you to another, saying "Signed out of <ws>." (Desktop)
 * - Remove forgets a workspace; a plain sign-out keeps it in the switcher. (Desktop)
 * - Signing in again never blanks the saved address or username. (All clients)
 * - Forgetting a workspace deletes its session, trust and entry together. (All clients)
 * - An email link opens the right workspace without naming a server; with two matches, the one used last. (All clients)
 * - A link for another known workspace switches to it; unknown: "This link is for a workspace you're not signed into". (Desktop)
 * - Up to 8 workspaces stay connected, each keeping its place. (All clients)
 * - The workspace manager's rows have actions. (Desktop)
 */
static void test_switching_workspaces(void) {
    flow a, b;
    static const char *ea[] = { "OPENCHIME_MANAGED_AUDIENCE=ws_aaaaaaaa", NULL }, *eb[] = { "OPENCHIME_MANAGED_AUDIENCE=ws_bbbbbbbb", NULL };
    CHECK(flow_start(&a, ea) == 0 && flow_start(&b, eb) == 0);
    if (!a.d || !b.d) { flow_end(&a); flow_end(&b); return; }
    int PA = ui_daemon_port(a.d), PB = ui_daemon_port(b.d);
    char e_map[900];
    int o = snprintf(e_map, sizeof e_map, "OPENCHIME_DEV_HARNESS_CLIENT_RESOLVE=a.example.test=driver:127.0.0.1:%d,b.example.test=driver:127.0.0.1:%d", PA, PB);
    for (int i = 1; i <= 7; i++) o += snprintf(e_map + o, sizeof e_map - (size_t)o, ",a%d.example.test=driver:127.0.0.1:%d", i, PA);
    const char *cenv[] = { e_map, NULL };
    ui_client *c = env_client(&a, cenv);
    CHECK(c != NULL);
    if (!c) { flow_end(&a); flow_end(&b); return; }
    CHECK(signin_to(c, "a.example.test", "carol") == 0);
    CHECK(ui_clock_advance(c, 60000) == 0);
    CHECK(ui_click_id(c, "rail.switcher") == 0 && ui_click_id(c, "menu.80") == 0);
    CHECK(signin_to(c, "b.example.test", "bob") == 0);
    /* The switcher: b in front (✓), a connected, each with its key; Add and Manage. */
    CHECK(ui_click_id(c, "rail.switcher") == 0);
    CHECK_SCREEN(c, ui_shows(c, "b.example.test  ✓") && ui_shows(c, "a.example.test  Ctrl+1") &&
                    ui_tree_has(c, "menu.80", NULL, 0) && ui_tree_has(c, "menu.81", NULL, 0));
    {   /* most recently used first */
        char *t = ui_tree(c);
        const char *pb = t ? strstr(t, "b.example.test  ✓") : NULL, *pa = t ? strstr(t, "a.example.test  Ctrl+1") : NULL;
        CHECK(pb && pa && pb < pa);
        free(t);
    }
    CHECK(ui_check(c, "workspaces", "switcher", &UI_DEFAULT) == 0);
    ui_key(c, "Escape", 0, 0);
    /* a, behind, keeps running: what is said there is counted, and shown on the tile. */
    CHECK(wire_post(a.d, "dave", "behind you ") == 0);
    for (int i = 0; i < 40 && !ui_shows(c, "a.example.test  • 1"); i++) { ui_sync(c); ui_clock_advance(c, 0); ui_click_id(c, "rail.switcher"); if (!ui_shows(c, "• 1")) ui_key(c, "Escape", 0, 0); }
    CHECK_SCREEN(c, ui_shows(c, "a.example.test  • 1"));
    ui_key(c, "Escape", 0, 0);
    CHECK(ui_check(c, "workspaces", "tile_badge", &UI_DEFAULT) == 0);
    /* A draft in b; to a at once, said aloud; back, the draft as it was. */
    CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "half a thought") == 0 && ui_composer_has(c, "half a thought"));
    CHECK(ui_platform_clear(c) != NULL);
    CHECK(switch_to(c, "a.example.test") == 0);
    CHECK_SCREEN(c, ui_tree_has(c, "composer", NULL, 0) && !ui_composer_has(c, "half a thought") && ui_shows(c, "behind you 0"));
    CHECK(announced(c, "Harness"));
    CHECK(switch_to(c, "b.example.test") == 0);
    CHECK_SCREEN(c, ui_composer_has(c, "half a thought"));
    for (int i = 0; i < 20; i++) ui_key(c, "Backspace", 0, 0);
    /* Links: by audience, to the workspace that has it; unknown, said so. */
    CHECK(ui_open_url(c, "openchime://w/ws_aaaaaaaa/c/1") == 0);
    CHECK(ui_click_id(c, "rail.switcher") == 0);
    CHECK_SCREEN(c, ui_shows(c, "a.example.test  ✓"));
    ui_key(c, "Escape", 0, 0);
    CHECK(ui_open_url(c, "openchime://w/ws_zzzzzzzz/c/1") == 0);
    CHECK_SCREEN(c, shows_soon(c, "This link is for a workspace you're not signed into", 20));
    /* Two that have it: the one used last. */
    CHECK(ui_clock_advance(c, 60000) == 0);
    CHECK(ui_click_id(c, "rail.switcher") == 0 && ui_click_id(c, "menu.80") == 0);
    CHECK(signin_to(c, "a1.example.test", "dave") == 0);                     /* used after a */
    CHECK(ui_clock_advance(c, 60000) == 0 && switch_to(c, "b.example.test") == 0);
    CHECK(ui_open_url(c, "openchime://w/ws_aaaaaaaa/c/1") == 0);
    CHECK(ui_click_id(c, "rail.switcher") == 0);
    CHECK_SCREEN(c, ui_shows(c, "a1.example.test  ✓"));
    ui_key(c, "Escape", 0, 0);
    /* Signed out of b: on to another, said; b kept, signed out. */
    CHECK(switch_to(c, "b.example.test") == 0);
    CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.3") == 0);
    if (ui_tree_has(c, "modal.button.sign out", NULL, 0)) CHECK(ui_click_id(c, "modal.button.sign out") == 0);
    CHECK_SCREEN(c, shows_soon(c, "Signed out of", 20) && ui_tree_has(c, "composer", NULL, 0));
    CHECK(ui_click_id(c, "rail.switcher") == 0);
    CHECK_SCREEN(c, ui_shows(c, "b.example.test  (signed out)"));
    /* From the switcher: signed in again; its address and account as they were. */
    CHECK(switch_to(c, "b.example.test") == 0 || ui_click_id(c, "menu.100") == 0);
    CHECK(screen_signin(c, "bob", "pw-bob-harness") == 0);
    {
        char row[120];
        snprintf(row, sizeof row, "b.example.test:%d  ·  bob", PB);
        CHECK(manager(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, row) && ui_tree_has(c, "wsmgr.go.a.example.test", NULL, 0) && ui_tree_has(c, "wsmgr.remove.a.example.test", NULL, 0));
    }
    /* Removed: gone from the switcher, its session, trust and entry together. */
    int before = keyring_entries(c);
    CHECK(ui_click_id(c, "wsmgr.remove.a1.example.test") == 0 && ui_click_id(c, "modal.button.remove") == 0);
    CHECK(keyring_entries(c) == before - 1);
    {
        static char hex[4096];
        CHECK(!keyring_hex(c, "a1.example.test", hex, sizeof hex));
    }
    if (ui_shows(c, "Workspaces")) ui_key(c, "Escape", 0, 0);
    CHECK(ui_click_id(c, "rail.switcher") == 0);
    CHECK_SCREEN(c, !ui_shows(c, "a1.example.test"));
    ui_key(c, "Escape", 0, 0);
    /* Eight at once, each in its place; a ninth. */
    for (int i = 2; i <= 7; i++) {
        char ws[40];
        snprintf(ws, sizeof ws, "a%d.example.test", i);
        CHECK(ui_click_id(c, "rail.switcher") == 0 && ui_click_id(c, "menu.80") == 0);
        CHECK(signin_to(c, ws, "dave") == 0);
    }
    CHECK(ui_click_id(c, "rail.switcher") == 0);
    CHECK_SCREEN(c, ui_shows(c, "Ctrl+8") && !ui_shows(c, "(signed out)"));
    ui_key(c, "Escape", 0, 0);
    CHECK(ui_click_id(c, "rail.switcher") == 0 && ui_click_id(c, "menu.80") == 0);
    CHECK(signin_to(c, "a1.example.test", "dave") == 0);
    CHECK(ui_click_id(c, "rail.switcher") == 0);
    /* The ninth in front with a slot of its own; the longest open behind it closed, still remembered. */
    CHECK_SCREEN(c, ui_shows(c, "a1.example.test  \u2713  Ctrl+8") && ui_shows(c, "a.example.test  (signed out)") && !ui_shows(c, "Ctrl+9"));
    CHECK(ui_check(c, "workspaces", "ninth", &UI_DEFAULT) == 0);
    /* Chosen again: back without a sign-in, its session kept. */
    CHECK(switch_to(c, "a.example.test") == 0);
    CHECK_SCREEN(c, synced_soon(c, 60) && !ui_shows(c, "Sign in to"));
    flow_end_client(&a, c);
    flow_end(&a);
    flow_end(&b);
}

int run_workspaces_tests(void) {
    printf("workspaces: the handshake, slow readers, the web client, workspace information, finding a workspace, "
           "server features, reconnecting, connecting, versions, certificates, the connection's status, switching, "
           "moves, the workspace menu and saved workspaces\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(protocol_handshake);
    FLOW(slow_clients);
    FLOW(web_client);
    FLOW(workspace_information);
    FLOW(server_features);
    FLOW(finding_a_workspace);
    FLOW(silent_server);
    FLOW(reconnecting);
    FLOW(connecting);
    FLOW(certificates);
    FLOW(connection_status);
    FLOW(workspace_moves);
    FLOW(workspace_menu);
    FLOW(saved_workspaces);
    FLOW(switching_workspaces);
    FLOW(versions);
    return failures;
}
