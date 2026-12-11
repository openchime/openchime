/*
 * One outbound HTTPS request, blocking, for the daemon's certificate machinery
 * (ACME, RFC 8555; and certificates through central, AUTH.md §8.9): any method,
 * any request headers, and the response's status, headers and whole body --
 * ACME is read from its headers (Replay-Nonce, Location, Retry-After) as much
 * as from its bodies, which the older single-purpose clients here discard.
 *
 * HTTPS is verified against the built-in roots and OPENCHIME_EXTRA_CA with the
 * host's name checked (tls.h, ocn_tls_client_init_ca). Plain http:// is refused
 * except to a loopback address, which is a test's fake server and nothing else.
 */
#ifndef OCD_HTTPS_CLIENT_H
#define OCD_HTTPS_CLIENT_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int    status;          /* the HTTP status, 0 if none was read */
    char  *head;            /* the status line and headers, NUL-terminated */
    char  *body;            /* the body, de-chunked, NUL-terminated */
    size_t body_len;
} ocd_https_resp;

/* Send `method` `url` with `body` (may be NULL) of type `ctype` (may be NULL),
 * plus `extra` header lines (each ending "\r\n"; may be NULL), and read the
 * whole response. Each address the host has gets OCN_CONNECT_PER_ADDR_MS to
 * connect and the exchange `timeout_ms` for each read. Returns 0 with `r`
 * filled (free it with ocd_https_resp_free), or -1 with `err` saying why. */
int ocd_https_request(const char *method, const char *url, const char *ctype,
                     const void *body, size_t body_len, const char *extra,
                     int timeout_ms, ocd_https_resp *r, char *err, size_t errcap);

/* The same, stoppable: each wait to read or write is made in slices of at most
 * 250 ms, `stop(stop_ctx)` asked before each, within the same `timeout_ms`.
 * When it answers non-zero the request ends: -1, with `err` "stopped". `stop`
 * NULL is ocd_https_request. */
int ocd_https_request_stop(const char *method, const char *url, const char *ctype,
                          const void *body, size_t body_len, const char *extra,
                          int timeout_ms, int (*stop)(void *ctx), void *stop_ctx,
                          ocd_https_resp *r, char *err, size_t errcap);

/* The value of response header `name` (case-insensitive), trimmed, into `out`;
 * 1 if present, 0 if not. */
int ocd_https_header(const ocd_https_resp *r, const char *name, char *out, size_t cap);

void ocd_https_resp_free(ocd_https_resp *r);

/* Whether the `len` bytes read so far (NUL-terminated) are a whole response:
 * its headers, then as many bytes as Content-Length says, or a chunked body up
 * to its last chunk. 1 or 0; without either, only the close ends it (0). */
int ocd_https_resp_complete(const char *buf, size_t len);

/* A whole response read into `buf` (`len` bytes, NUL-terminated) as `r`: its
 * status, its head and its body, de-chunked. 0, or -1 with `err` saying why
 * (not HTTP, or no memory). Free `r` with ocd_https_resp_free. */
int ocd_https_resp_parse(const char *buf, size_t len, ocd_https_resp *r, char *err, size_t errcap);

/* GET `url` into the file at `path` (created or truncated), following up to
 * five redirects, refusing more than `max_bytes`, hashing what is written:
 * its SHA-256 into `sha256`. For files too big to hold in memory (the summary
 * model, ARCH-116). `stop` (may be NULL), once set, ends the download. 0, or -1
 * with `err` saying why. */
int ocd_https_download(const char *url, const char *path, uint64_t max_bytes, int timeout_ms,
                      const volatile int *stop, unsigned char sha256[32], char *err, size_t errcap);


/* --- the hook a test installs in place of the network ------------------------
 *
 * Every outgoing HTTP request the daemon makes -- this client's, the download
 * below, and the signed requests to central (push.h's ocd_machine_http, the
 * push batches, enroll.h's claim and activation) -- asks the hook first when
 * one is installed. The hook sees the request as it would be sent and answers
 * it with a status, headers and a body, or fails it as a connection that could
 * not be made; nothing is connected either way. With no hook the real client
 * runs. A test installs it before what it drives and removes it after. */
typedef struct {
    const char *method;     /* "GET", "POST", "HEAD" */
    const char *url;        /* scheme, authority, path and query */
    const char *head;       /* the request line and headers, each ending "\r\n",
                               then the blank line, exactly as they would be sent */
    const void *body;       /* may be NULL */
    size_t      body_len;
} ocd_https_req;

/* Answer `rq` into `r` with ocd_https_resp_set and return 0, or return -1 for
 * no answer at all (nobody there, a timeout), with `err` saying why. */
typedef int (*ocd_https_hook_fn)(void *ctx, const ocd_https_req *rq, ocd_https_resp *r,
                                 char *err, size_t errcap);

#ifdef OC_TEST_SEAMS
/* The test builds only (OC_TEST_SEAMS): every outgoing request answered in
 * process instead of over the network. Install `fn` with `ctx` for the whole
 * process; NULL removes it. */
void ocd_https_seam_set_hook(ocd_https_hook_fn fn, void *ctx);
#endif

/* Fill `r` as an answer: `status`, `headers` (lines each ending "\r\n", may be
 * NULL) and `body_len` bytes of `body` (may be NULL). 0, or -1 out of memory. */
int ocd_https_resp_set(ocd_https_resp *r, int status, const char *headers,
                       const void *body, size_t body_len);

/* For a client of its own: ask the installed hook. 1 when there is none and
 * the request goes to the network; else 0 answered into `r`, or -1 not. */
#ifdef OC_TEST_SEAMS
int ocd_https_seam_ask(const ocd_https_req *rq, ocd_https_resp *r, char *err, size_t errcap);
#else
static inline int ocd_https_seam_ask(const ocd_https_req *rq, ocd_https_resp *r, char *err, size_t errcap) {
    (void)rq; (void)r; (void)err; (void)errcap; return 1;   /* no hook in a shipped build */
}
#endif

#endif /* OCD_HTTPS_CLIENT_H */
