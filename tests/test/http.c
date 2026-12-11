/* Unit tests for the daemon's HTTP stack (libs/openchimed/src/ocd/http.c, ARCH-32): parsing over
 * picohttpparser -- request line, headers, body framing by Content-Length,
 * partial input, size limits, and what is refused (a chunked body, two lengths
 * that disagree, a head too long or with too many headers) -- the router, and
 * the response writer; and the outgoing client's side, when a response it is
 * reading is whole and what it is once whole. The webhook payload's text is
 * webhook_payload.c's. */

#include "ocd/http.h"
#include "ocd/https_client.h"
#include "check.h"

#include <stdio.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#define MAXB 65536u

/* Build "POST <path> HTTP/1.1" + headers + body with a correct Content-Length. */
static size_t build(char *buf, size_t cap, const char *method, const char *path,
                    const char *ctype, const char *body) {
    size_t blen = body ? strlen(body) : 0;
    return (size_t)snprintf(buf, cap,
        "%s %s HTTP/1.1\r\nHost: h\r\nContent-Type: %s\r\nContent-Length: %zu\r\n\r\n%s",
        method, path, ctype, blen, body ? body : "");
}

static void test_parse_json(void) {
    char buf[512];
    size_t n = build(buf, sizeof buf, "POST", "/webhook/deadbeef",
                     "application/json", "{\"text\":\"hello world\"}");
    ocd_http_req req;
    CHECK(ocd_http_parse(buf, n, MAXB, &req) == 1);
    CHECK(req.method_len == 4 && memcmp(req.method, "POST", 4) == 0);
    CHECK(req.path_len == 17 && memcmp(req.path, "/webhook/deadbeef", 17) == 0);
    CHECK(req.is_json == 1);
    CHECK(req.body_len == strlen("{\"text\":\"hello world\"}"));
}

static void test_parse_plain(void) {
    char buf[256];
    size_t n = build(buf, sizeof buf, "POST", "/webhook/abcd", "text/plain", "raw body");
    ocd_http_req req;
    CHECK(ocd_http_parse(buf, n, MAXB, &req) == 1);
    CHECK(req.is_json == 0 && req.is_form == 0);
    CHECK(req.body_len == 8 && memcmp(req.body, "raw body", 8) == 0);
}

static void test_incomplete(void) {
    /* No header terminator yet -> need more. */
    const char *partial = "POST /webhook/x HTTP/1.1\r\nContent-Length: 5\r\n";
    ocd_http_req req;
    CHECK(ocd_http_parse(partial, strlen(partial), MAXB, &req) == 0);

    /* Headers complete but body short -> need more. */
    char buf[256];
    int n = snprintf(buf, sizeof buf,
        "POST /webhook/x HTTP/1.1\r\nContent-Length: 10\r\n\r\nabc");
    CHECK(ocd_http_parse(buf, (size_t)n, MAXB, &req) == 0);
}

static void test_body_too_large(void) {
    const char *buf =
        "POST /webhook/x HTTP/1.1\r\nContent-Length: 100\r\n\r\n";
    ocd_http_req req;
    CHECK(ocd_http_parse(buf, strlen(buf), 10, &req) == -1);   /* declared 100 > max 10 */
}

static void test_case_insensitive_headers(void) {
    const char *body = "hi";
    char buf[256];
    int n = snprintf(buf, sizeof buf,
        "post /webhook/z HTTP/1.1\r\ncOnTeNt-TyPe: application/json\r\n"
        "CONTENT-LENGTH: %zu\r\n\r\n%s", strlen(body), body);
    ocd_http_req req;
    CHECK(ocd_http_parse(buf, (size_t)n, MAXB, &req) == 1);
    CHECK(req.is_json == 1);
}

static void test_get_and_paths(void) {
    char buf[256];
    size_t n = build(buf, sizeof buf, "GET", "/healthz", "text/plain", "");
    ocd_http_req req;
    CHECK(ocd_http_parse(buf, n, MAXB, &req) == 1);   /* parser is method-agnostic */
    CHECK(req.method_len == 3 && memcmp(req.method, "GET", 3) == 0);
    CHECK(req.body_len == 0);

    /* Malformed request line (no path) -> -1. */
    const char *bad = "POST\r\n\r\n";
    CHECK(ocd_http_parse(bad, strlen(bad), MAXB, &req) == -1);
}

static void test_refused(void) {
    ocd_http_req req;
    /* A chunked body is never taken: no route reads one. */
    const char *te = "POST /webhook/x HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n";
    CHECK(ocd_http_parse_head(te, strlen(te), &req) == -1);
    /* Two lengths that disagree are refused; the same one twice is not. */
    const char *two = "POST /x HTTP/1.1\r\nContent-Length: 3\r\nContent-Length: 4\r\n\r\nabcd";
    CHECK(ocd_http_parse_head(two, strlen(two), &req) == -1);
    const char *same = "POST /x HTTP/1.1\r\nContent-Length: 3\r\nContent-Length: 3\r\n\r\nabc";
    CHECK(ocd_http_parse(same, strlen(same), MAXB, &req) == 1 && req.body_len == 3);
    const char *nan = "POST /x HTTP/1.1\r\nContent-Length: 3x\r\n\r\n";
    CHECK(ocd_http_parse_head(nan, strlen(nan), &req) == -1);
    const char *neg = "POST /x HTTP/1.1\r\nContent-Length: -1\r\n\r\n";
    CHECK(ocd_http_parse_head(neg, strlen(neg), &req) == -1);
    /* A head that has not ended by OCD_HTTP_MAX_HEAD bytes never will. */
    static char big[OCD_HTTP_MAX_HEAD + 32];
    int hl = snprintf(big, sizeof big, "GET / HTTP/1.1\r\nX-Pad: ");
    memset(big + hl, 'x', sizeof big - (size_t)hl);
    CHECK(ocd_http_parse_head(big, OCD_HTTP_MAX_HEAD, &req) == 0);
    CHECK(ocd_http_parse_head(big, sizeof big, &req) == -1);
    /* More headers than OCD_HTTP_MAX_HEADERS. */
    static char many[4096];
    size_t n = (size_t)snprintf(many, sizeof many, "GET / HTTP/1.1\r\n");
    for (int i = 0; i <= OCD_HTTP_MAX_HEADERS; i++)
        n += (size_t)snprintf(many + n, sizeof many - n, "X-%d: y\r\n", i);
    n += (size_t)snprintf(many + n, sizeof many - n, "\r\n");
    CHECK(ocd_http_parse_head(many, n, &req) == -1);
    /* A JSON type is JSON only when it is exactly that. */
    const char *js = "POST /x HTTP/1.1\r\nContent-Type: application/jsonx\r\n\r\n";
    CHECK(ocd_http_parse_head(js, strlen(js), &req) == 1 && req.is_json == 0);
    const char *jc = "POST /x HTTP/1.1\r\nContent-Type: application/json; charset=utf-8\r\n\r\n";
    CHECK(ocd_http_parse_head(jc, strlen(jc), &req) == 1 && req.is_json == 1);
}

static void test_head_fields(void) {
    const char *r = "POST /a?b=1 HTTP/1.0\r\nContent-Length: 2\r\n\r\nhi";
    ocd_http_req req;
    CHECK(ocd_http_parse_head(r, strlen(r), &req) == 1);
    CHECK(req.head_len == strlen(r) - 2 && req.content_length == 2 && req.body == NULL);
    CHECK(req.path_len == 6 && memcmp(req.path, "/a?b=1", 6) == 0);
}

static void test_router(void) {
    static const ocd_http_route R[] = {
        { "POST", "/webhook/", 1, OCD_HTTP_LOOP,   64, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
        { "GET",  "/page",     0, OCD_HTTP_STATIC, 0, "text/plain", "p", 1, NULL, NULL, 0, NULL, NULL },
        { NULL,   "/any",      0, OCD_HTTP_STATIC, 0, "text/plain", "a", 1, NULL, NULL, 0, NULL, NULL },
    };
    static const ocd_http_route FB = { NULL, "/", 1, OCD_HTTP_STATIC, 0, "text/html", "f", 1, NULL, NULL, 0, NULL, NULL };
    ocd_http_site site = { R, 3, NULL }, site_fb = { R, 3, &FB };
    ocd_http_req req;
    int st = 0;
#define ROUTE(site_, line) (ocd_http_parse_head(line, strlen(line), &req) == 1 ? \
                            (st = 0, ocd_http_route_find(&(site_), &req, &st)) : NULL)
    CHECK(ROUTE(site, "POST /webhook/abc HTTP/1.1\r\n\r\n") == &R[0]);
    CHECK(ROUTE(site, "POST /webhook/ HTTP/1.1\r\n\r\n") == NULL && st == 404);   /* a prefix needs more */
    CHECK(ROUTE(site, "GET /webhook/abc HTTP/1.1\r\n\r\n") == NULL && st == 405);
    CHECK(ROUTE(site, "GET /page?x=1 HTTP/1.1\r\n\r\n") == &R[1]);           /* the query is not the path */
    CHECK(ROUTE(site, "GET /page/ HTTP/1.1\r\n\r\n") == NULL && st == 404);    /* exact is exact */
    CHECK(ROUTE(site, "HEAD /page HTTP/1.1\r\n\r\n") == NULL && st == 405);    /* methods match as sent */
    CHECK(ROUTE(site, "DELETE /any HTTP/1.1\r\n\r\n") == &R[2]);             /* NULL: any method */
    CHECK(ROUTE(site, "GET /elsewhere HTTP/1.1\r\n\r\n") == NULL && st == 404);
    CHECK(ROUTE(site_fb, "GET /elsewhere HTTP/1.1\r\n\r\n") == &FB);
    CHECK(ROUTE(site_fb, "GET /webhook/abc HTTP/1.1\r\n\r\n") == NULL && st == 405); /* named beats fallback */
#undef ROUTE
}

static void test_writer(void) {
    char out[OCD_HTTP_HEAD_MAX];
    size_t n = ocd_http_head(out, sizeof out, 404, "text/plain", 10);
    const char *want = "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\n"
                       "Content-Length: 10\r\nConnection: close\r\n\r\n";
    CHECK(n == strlen(want) && memcmp(out, want, n) == 0);
    CHECK(ocd_http_head(out, 16, 200, "text/plain", 2) == 0);                   /* too small: nothing */
    static const int codes[] = { 400, 404, 405, 408, 413 };
    for (size_t i = 0; i < sizeof codes / sizeof codes[0]; i++) {
        size_t bl = 0;
        const char *b = ocd_http_error_body(codes[i], &bl);
        CHECK(b && bl > 0 && bl == strlen(b) && b[bl - 1] == '\n');
        n = ocd_http_head(out, sizeof out, codes[i], "text/plain", bl);
        char code[8]; snprintf(code, sizeof code, " %d ", codes[i]);
        CHECK(n > 0 && strstr(out, code) != NULL && strstr(out, " Error\r\n") == NULL);
    }
}

/* A static route with a gzip copy and ETags (the web client's, webapp.h):
 * gzip only to a request that takes it, 304 to one that already holds the
 * representation it would get, and the head saying which. */
static void test_static_answers(void) {
    CHECK(ocd_http_accepts_gzip("gzip", 4));
    CHECK(ocd_http_accepts_gzip("deflate, gzip, br", 17));
    CHECK(ocd_http_accepts_gzip("GZip;q=0.5", 10));
    CHECK(ocd_http_accepts_gzip("*", 1));
    CHECK(!ocd_http_accepts_gzip("gzip;q=0", 8));
    CHECK(!ocd_http_accepts_gzip("gzip; q=0.000, br", 17));
    CHECK(!ocd_http_accepts_gzip("br, identity", 12));
    CHECK(!ocd_http_accepts_gzip("gzipx", 5));                       /* whole names */
    CHECK(!ocd_http_accepts_gzip("*;q=0", 5));
    CHECK(!ocd_http_accepts_gzip("", 0));
    CHECK(ocd_http_accepts_gzip("*, gzip;q=0.1", 13));

    CHECK(ocd_http_etag_listed("\"a\"", 3, "\"a\""));
    CHECK(ocd_http_etag_listed("\"x\", W/\"a\"", 10, "\"a\""));     /* weak forms match */
    CHECK(ocd_http_etag_listed("*", 1, "\"a\""));
    CHECK(!ocd_http_etag_listed("\"ab\"", 4, "\"a\""));
    CHECK(!ocd_http_etag_listed("\"a-gz\"", 6, "\"a\""));           /* another representation */

    static const ocd_http_route R = { "GET", "/w", 0, OCD_HTTP_STATIC, 0, "application/wasm", "BODY", 4,
                                     "X-A: 1\r\n", "GZ", 2, "\"e\"", "\"e-gz\"" };
    ocd_http_req req;
    ocd_http_static_pick p;
    char head[OCD_HTTP_HEAD_MAX];
#define PICK(line) (ocd_http_parse_head(line, strlen(line), &req) == 1 ? (ocd_http_static_choose(&R, &req, &p), 1) : 0)
    CHECK(PICK("GET /w HTTP/1.1\r\n\r\n") && p.status == 200 && !p.gzip && p.len == 4 && !strcmp(p.etag, "\"e\""));
    CHECK(ocd_http_static_head(head, sizeof head, &R, &p) > 0 && strstr(head, "X-A: 1\r\n") &&
          strstr(head, "ETag: \"e\"\r\n") && strstr(head, "Vary: Accept-Encoding\r\n") &&
          !strstr(head, "Content-Encoding") && strstr(head, "Content-Length: 4\r\n"));
    CHECK(PICK("GET /w HTTP/1.1\r\nAccept-Encoding: gzip, br\r\n\r\n") && p.status == 200 && p.gzip &&
          p.len == 2 && memcmp(p.body, "GZ", 2) == 0);
    CHECK(ocd_http_static_head(head, sizeof head, &R, &p) > 0 && strstr(head, "Content-Encoding: gzip\r\n") &&
          strstr(head, "ETag: \"e-gz\"\r\n") && strstr(head, "Content-Length: 2\r\n"));
    /* Revalidation: the representation held is the one that would be sent. */
    CHECK(PICK("GET /w HTTP/1.1\r\nAccept-Encoding: gzip\r\nIf-None-Match: \"e-gz\"\r\n\r\n") &&
          p.status == 304 && p.len == 0);
    CHECK(ocd_http_static_head(head, sizeof head, &R, &p) > 0 && !strncmp(head, "HTTP/1.1 304 Not Modified\r\n", 27) &&
          strstr(head, "ETag: \"e-gz\"\r\n") && !strstr(head, "Content-Length") && !strstr(head, "Content-Type"));
    CHECK(PICK("GET /w HTTP/1.1\r\nIf-None-Match: \"e-gz\"\r\n\r\n") && p.status == 200 && !p.gzip);
    CHECK(PICK("GET /w HTTP/1.1\r\nIf-None-Match: \"old\"\r\n\r\n") && p.status == 200);
    /* A route with neither (every other static route) answers as it always has. */
    static const ocd_http_route PLAIN = { NULL, "/p", 0, OCD_HTTP_STATIC, 0, "text/plain", "ok", 2,
                                         NULL, NULL, 0, NULL, NULL };
    const char *rp = "GET /p HTTP/1.1\r\nAccept-Encoding: gzip\r\nIf-None-Match: *\r\n\r\n";
    CHECK(ocd_http_parse_head(rp, strlen(rp), &req) == 1);
    ocd_http_static_choose(&PLAIN, &req, &p);
    CHECK(p.status == 200 && !p.gzip && p.etag == NULL && p.len == 2);
    CHECK(ocd_http_static_head(head, sizeof head, &PLAIN, &p) > 0 && !strstr(head, "ETag") && !strstr(head, "Vary"));
#undef PICK
}

/* A browser's WebSocket frame (RFC 6455 §5), parsed before it is unmasked:
 * each length form, and each refusal. */
static void test_ws_parse(void) {
    ocd_ws_frame f;
    uint8_t b[300];
    /* Short form: binary, masked, three bytes. */
    const uint8_t small[] = { 0x82, 0x83, 1, 2, 3, 4, 'a', 'b', 'c' };
    CHECK(ocd_ws_parse(small, sizeof small, 1000, &f) == OCD_WS_FRAME);
    CHECK(f.opcode == 2 && f.fin && f.mask_off == 2 && f.payload_off == 6 && f.len == 3 && f.whole == 9);
    for (size_t n = 0; n < sizeof small; n++) CHECK(ocd_ws_parse(small, n, 1000, &f) == OCD_WS_MORE);
    /* 16-bit length. */
    memset(b, 0, sizeof b);
    b[0] = 0x02; b[1] = 0x80 | 126; b[2] = 0; b[3] = 200;
    CHECK(ocd_ws_parse(b, 3, 1000, &f) == OCD_WS_MORE);
    CHECK(ocd_ws_parse(b, 8 + 200, 1000, &f) == OCD_WS_FRAME && f.len == 200 && !f.fin && f.payload_off == 8);
    /* 64-bit length, over the limit. */
    memset(b, 0, sizeof b);
    b[0] = 0x82; b[1] = 0x80 | 127; b[6] = 1;
    CHECK(ocd_ws_parse(b, 9, 1000, &f) == OCD_WS_MORE);
    CHECK(ocd_ws_parse(b, 14, 1000, &f) == OCD_WS_REFUSE);
    /* Unmasked, and a reserved bit. */
    const uint8_t bare[] = { 0x82, 0x01, 'x' }, rsv[] = { 0xC2, 0x81, 0, 0, 0, 0, 'x' };
    CHECK(ocd_ws_parse(bare, sizeof bare, 1000, &f) == OCD_WS_REFUSE);
    CHECK(ocd_ws_parse(rsv, sizeof rsv, 1000, &f) == OCD_WS_REFUSE);
}

/* A response read a piece at a time is whole once its Content-Length is in, or
 * its last chunk: not a byte before. With neither, only the close ends it. */
static void test_client_complete(void) {
    const char *cl = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello";
    size_t n = strlen(cl);
    for (size_t i = 0; i < n; i++) {
        char part[128];
        memcpy(part, cl, i); part[i] = '\0';
        if (ocd_https_resp_complete(part, i)) { CHECK(!"whole before its last byte"); break; }
    }
    CHECK(ocd_https_resp_complete(cl, n) == 1);
    CHECK(ocd_https_resp_complete("HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n", 38) == 1);
    const char *ch = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n";
    CHECK(ocd_https_resp_complete(ch, strlen(ch)) == 1);
    char cut[128];
    snprintf(cut, sizeof cut, "%.*s", (int)strlen(ch) - 2, ch);   /* the last CRLF not yet in */
    CHECK(ocd_https_resp_complete(cut, strlen(cut)) == 0);
    const char *none = "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nthe rest until the close";
    CHECK(ocd_https_resp_complete(none, strlen(none)) == 0);
    CHECK(ocd_https_resp_complete("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n", 36) == 0);   /* head not whole */
}

/* A whole response as the caller gets it: status, head, and the body with any
 * chunking undone; anything not HTTP refused. */
static void test_client_parse(void) {
    ocd_https_resp r;
    char err[128];
    const char *cl = "HTTP/1.1 201 Created\r\nContent-Length: 5\r\nX-A: b\r\n\r\nhello";
    CHECK(ocd_https_resp_parse(cl, strlen(cl), &r, err, sizeof err) == 0);
    CHECK(r.status == 201 && r.body_len == 5 && memcmp(r.body, "hello", 6) == 0);
    char v[16];
    CHECK(ocd_https_header(&r, "x-a", v, sizeof v) && strcmp(v, "b") == 0);
    CHECK(strstr(r.head, "hello") == NULL);
    ocd_https_resp_free(&r);
    const char *ch = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n";
    CHECK(ocd_https_resp_parse(ch, strlen(ch), &r, err, sizeof err) == 0);
    CHECK(r.status == 200 && r.body_len == 11 && memcmp(r.body, "hello world", 12) == 0);
    ocd_https_resp_free(&r);
    CHECK(ocd_https_resp_parse("SSH-2.0-x\r\n\r\n", 13, &r, err, sizeof err) == -1 && strstr(err, "HTTP") != NULL);
    CHECK(ocd_https_resp_parse("HTTP/1.1 200 OK\r\n", 17, &r, err, sizeof err) == -1);
}

/* A stop that lets the request go on `go` times, then says to stop. */
static int g_stop_asked, g_stop_go;
static int stop_after(void *ctx) { (void)ctx; return g_stop_asked++ >= g_stop_go; }

/* A stoppable request to a server that takes the connection and never
 * answers (a loopback listener nobody accepts on, its backlog holding the
 * connection) ends when it is told to stop, while it waits for the answer --
 * not when its timeout runs out. */
static void test_client_stopped(void) {
    int l = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = 0;
    socklen_t al = sizeof a;
    CHECK(l >= 0 && bind(l, (struct sockaddr *)&a, sizeof a) == 0 && listen(l, 4) == 0 &&
          getsockname(l, (struct sockaddr *)&a, &al) == 0);
    char url[64], err[160] = "";
    snprintf(url, sizeof url, "http://127.0.0.1:%u/v1/chat/completions", (unsigned)ntohs(a.sin_port));
    ocd_https_resp r;
    /* Asked before connecting and before sending (ready at once), then while
     * it waits for the answer: there it stops. */
    g_stop_asked = 0; g_stop_go = 2;
    CHECK(ocd_https_request_stop("POST", url, "application/json", "{}", 2, NULL, 600000, stop_after, NULL, &r, err, sizeof err) == -1);
    CHECK(!strcmp(err, "stopped") && g_stop_asked == 3);          /* contract: the read's wait asked, and stopped */
    /* Told to stop before it starts: nothing is sent. */
    g_stop_asked = 0; g_stop_go = 0;
    CHECK(ocd_https_request_stop("POST", url, "application/json", "{}", 2, NULL, 600000, stop_after, NULL, &r, err, sizeof err) == -1);
    CHECK(!strcmp(err, "stopped") && g_stop_asked == 1);
    close(l);
}

int run_http_tests(void) {
    printf("test_http: request line, headers, body framing, partial input, size limits,\n");
    printf("           refusals, the router, the response writer,\n");
    printf("           a static route's gzip copy and ETag, the client's reading of a response,\n");
    printf("           a request stopped while it waits\n");
    test_parse_json();
    test_parse_plain();
    test_ws_parse();
    test_incomplete();
    test_body_too_large();
    test_case_insensitive_headers();
    test_get_and_paths();
    test_refused();
    test_head_fields();
    test_router();
    test_writer();
    test_static_answers();
    test_client_complete();
    test_client_stopped();
    test_client_parse();
    return failures;
}
