#ifndef OCD_HTTP_H
#define OCD_HTTP_H

#include <stddef.h>
#include <stdint.h>

/* The daemon's HTTP stack (ARCH-32): parsing, routing and the response writer,
 * used by the I/O threads (ioloop.c) for every HTTP connection -- a webhook
 * sender on the TLS port (ALPN, ARCH-54) and an orchestrator on the plaintext
 * health port (ARCH-25).
 *
 * Parsing is picohttpparser's (external/picohttpparser, MIT): it parses the
 * request line and headers and does nothing else. What is ours is small: which
 * headers matter (Content-Length, Content-Type, and Host and Origin for the
 * sign-in pages' same-origin check; a Transfer-Encoding is refused,
 * since no route takes a chunked body), the routes, and the bytes of a
 * response. One request per connection, answered with `Connection: close`. */

/* The most header bytes a request may send before its blank line, and the most
 * headers it may have. Past either it is refused (400). */
#define OCD_HTTP_MAX_HEAD    8192u
#define OCD_HTTP_MAX_HEADERS 32

typedef struct {
    const char *method; size_t method_len;
    const char *path;   size_t path_len;     /* as sent, query included */
    const char *body;   size_t body_len;     /* set once the body is whole */
    int         is_json;                     /* Content-Type is application/json */
    int         is_form;                     /* ...application/x-www-form-urlencoded */
    const char *host;   size_t host_len;     /* the Host header; NULL if none */
    const char *origin; size_t origin_len;   /* the Origin header; NULL if none */
    /* What the MCP endpoint reads (docs/details/MCP.md): Authorization, and the
     * revision, method and tool name it must find again in the body. */
    const char *authorization; size_t authorization_len;
    const char *mcp_version;   size_t mcp_version_len;
    const char *mcp_method;    size_t mcp_method_len;
    const char *mcp_name;      size_t mcp_name_len;
    const char *hook_time;     size_t hook_time_len;     /* X-OpenChime-Timestamp and -Signature: mail's webhook */
    const char *hook_sig;      size_t hook_sig_len;
    const char *idem_key;      size_t idem_key_len;      /* Idempotency-Key: the HTTP API's posts (API.md) */
    /* A WebSocket opening handshake (RFC 6455 §4): `Upgrade: websocket` with
     * its key, and the first subprotocol it asked for, if any. The route of
     * kind OCD_HTTP_WS takes it; every other route ignores these. */
    int         upgrade_ws;
    const char *ws_key;   size_t ws_key_len;
    const char *ws_proto; size_t ws_proto_len;
    /* What a static route's answer depends on (ocd_http_static_choose): whether
     * any Accept-Encoding takes gzip, and the first If-None-Match. */
    int         accept_gzip;
    const char *inm;      size_t inm_len;
    size_t      head_len;                    /* request line + headers + blank line */
    size_t      content_length;              /* declared; 0 when absent */
} ocd_http_req;

/* Parse the request line and headers from `buf`/`len`. Fields of *req point
 * into `buf`; the body is not looked at. Returns:
 *    1  the head is whole: head_len and content_length are set,
 *    0  incomplete -- read more and call again,
 *   -1  malformed: a bad request line or header, a head over OCD_HTTP_MAX_HEAD
 *       or with more than OCD_HTTP_MAX_HEADERS headers, a Content-Length that is
 *       not a number, or any Transfer-Encoding. */
int ocd_http_parse_head(const char *buf, size_t len, ocd_http_req *req);

/* The head and then the body: 1 with body/body_len set once the declared body
 * is all here, 0 while it is not, -1 as above or when the declared body exceeds
 * `max_body`. */
int ocd_http_parse(const char *buf, size_t len, size_t max_body, ocd_http_req *req);

/* The webhook message text for a parsed request (ARCH-71), composed into `out`
 * (at most `cap` - 1 bytes and a NUL, never ending inside a character), its
 * length in *outlen:
 *   - a body that is neither JSON nor a form: posted as sent;
 *   - a form (application/x-www-form-urlencoded): its `payload` field,
 *     URL-decoded, read as the JSON below;
 *   - JSON, in the common chat-webhook format: the text of its `blocks` (header,
 *     section with its fields, context), a block to a line, or else its `text`;
 *     then each attachment's pretext, title (a link with its title_link), text
 *     and fields (`*title*: value`), or its fallback when it has none of them.
 *     Every string is JSON-unescaped and its link syntax converted (`<url|label>`
 *     a labelled link, `<!here>` @here, `<#ID|name>` #name, `&lt;` `&gt;`
 *     `&amp;`); `<@ID>` is left as written. `username`, the icons, `channel`,
 *     `mrkdwn` and the unfurl flags are read past.
 * Returns 1 with text, 0 with none: no body, a form with no `payload`, JSON that
 * does not parse or has more tokens than the reader takes, or nothing to say. */
int ocd_http_webhook_payload(const ocd_http_req *req, char *out, size_t cap, size_t *outlen);

/* --- routes ------------------------------------------------------------------ */

typedef enum {
    OCD_HTTP_STATIC,   /* answered on the I/O thread with `body`, no loop involved */
    OCD_HTTP_LOOP,     /* reported to the event loop, which answers (it touches state) */
    OCD_HTTP_WS,       /* a WebSocket upgrade: from here the connection carries the
                       * binary protocol in WebSocket frames (ioloop.c), for the
                       * browser client, which has no socket of its own */
    OCD_HTTP_REDIRECT, /* a 302 to `body` (the Location), answered on the I/O thread */
    OCD_HTTP_WS_TEXT,  /* the web widget's WebSocket (WEB-WIDGET.md): JSON in text frames,
                       * each message reported to the loop whole, from a site
                       * OPENCHIME_WIDGET_ORIGINS allows (else 403) */
    OCD_HTTP_WS_APP,   /* an app's Socket Mode connection (appsocket.h): JSON in text
                       * frames, each message reported to the loop whole, OPENED
                       * carrying the path, whose ticket says which app it is */
    OCD_HTTP_STREAM    /* reported to the loop as soon as its head is whole, its body
                       * following in pieces as it is read (OCD_IO_BODY), never
                       * gathered: an upload to the HTTP API (API.md §9), as large
                       * as an attachment may be */
} ocd_http_kind;

typedef struct {
    const char  *method;      /* NULL: any method */
    const char  *path;        /* matched against the path without its query */
    int          prefix;      /* 1: `path` is a prefix; 0: the whole path */
    ocd_http_kind kind;
    size_t       max_body;    /* a declared body over this is refused (413) */
    const char  *ctype;       /* OCD_HTTP_STATIC: the answer */
    const char  *body;
    size_t       body_len;
    const char  *extra;       /* OCD_HTTP_STATIC: headers added to the answer ("A: b\r\n"), or NULL */
    /* OCD_HTTP_STATIC, optional. The same body gzipped, sent with
     * Content-Encoding to a request that takes it (NULL: none); and the
     * body's ETag, quoted, with the gzip copy's beside it, so a browser that
     * already holds what it would get is answered 304 (NULL: no ETag). */
    const char  *gz_body;
    size_t       gz_len;
    const char  *etag;
    const char  *etag_gz;
} ocd_http_route;

/* What one listener serves: its routes, in order, and what a path none of them
 * names gets -- NULL for 404. */
typedef struct {
    const ocd_http_route *routes;
    size_t               n;
    const ocd_http_route *fallback;
} ocd_http_site;

/* The route for a parsed head. NULL with *status set when there is none: 404
 * for a path nothing names, 405 for a path named only under other methods. */
const ocd_http_route *ocd_http_route_find(const ocd_http_site *site, const ocd_http_req *req,
                                        int *status);

/* --- responses --------------------------------------------------------------- */

/* Write a response head -- status line, Content-Type, Content-Length and
 * `Connection: close` -- into `out`. Returns its length, or 0 if `cap` is too
 * small. OCD_HTTP_HEAD_MAX always suffices for a Content-Type under 64 bytes. */
#define OCD_HTTP_HEAD_MAX 1024u
size_t ocd_http_head(char *out, size_t cap, int status, const char *ctype, size_t body_len);
/* The same with `extra` -- whole header lines, each ending "\r\n", or NULL --
 * after Content-Type: a Location, the pages' security headers. */
size_t ocd_http_head_ex(char *out, size_t cap, int status, const char *ctype, size_t body_len,
                       const char *extra);

/* A static route's answer to a request: 304 when the request already holds the
 * representation it would be sent (If-None-Match names its ETag), the gzip copy
 * when the route has one and the request takes gzip, otherwise the body. */
typedef struct {
    int         status;               /* 200 or 304 */
    const char *body; size_t len;     /* what follows the head; nothing on a 304 */
    int         gzip;                 /* the body is the gzip copy */
    const char *etag;                 /* the representation's ETag, or NULL */
} ocd_http_static_pick;
void ocd_http_static_choose(const ocd_http_route *rt, const ocd_http_req *req, ocd_http_static_pick *out);
/* Its head: the route's Content-Type and `extra`, then the ETag, the
 * Content-Encoding and `Vary: Accept-Encoding` as they apply. A 304 carries no
 * Content-Type or Content-Length. Returns the length, or 0 when `cap` is short. */
size_t ocd_http_static_head(char *out, size_t cap, const ocd_http_route *rt, const ocd_http_static_pick *p);
/* Does an Accept-Encoding value take gzip (by name or `*`, at a q above 0)? */
int ocd_http_accepts_gzip(const char *v, size_t n);
/* Does an If-None-Match value name `etag` (or say `*`)? Weak forms match. */
int ocd_http_etag_listed(const char *v, size_t n, const char *etag);

/* The small fixed page an error status is answered with (text/plain). */
const char *ocd_http_error_body(int status, size_t *len);

/* One client-to-server WebSocket frame (RFC 6455 §5) at the front of `buf`:
 * OCD_WS_FRAME with `out` filled (the opcode, the masking key's and the
 * payload's offsets, the payload's length and the frame's whole length);
 * OCD_WS_MORE when more bytes are needed; OCD_WS_REFUSE for a frame no browser
 * sends -- reserved bits set, unmasked, or a payload over `max_len`. The
 * payload is not unmasked: that is the caller's, in place. */
enum { OCD_WS_REFUSE = -1, OCD_WS_MORE = 0, OCD_WS_FRAME = 1 };
typedef struct { int opcode, fin; size_t mask_off, payload_off, len, whole; } ocd_ws_frame;
int ocd_ws_parse(const uint8_t *buf, size_t n, uint64_t max_len, ocd_ws_frame *out);

#endif /* OCD_HTTP_H */
