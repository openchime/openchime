#ifndef OCD_HOOKFWD_H
#define OCD_HOOKFWD_H

/* Webhook forwarding (PROTOCOL.md §5.15; the control plane's
 * WEBHOOK-FORWARDING.md is the contract): a box nothing outside can reach
 * holds one WebSocket out to central, and central hands down it each request
 * sent to https://<central>/v1/hooks/workspace/<audience id>/<rest>.
 *
 * One worker thread holds the connection: it answers central's challenge
 * with the enrollment key, answers pings, and reconnects with backoff, except
 * after 4001 (replaced by this workspace elsewhere) and 4002 (revoked). A
 * request for /webhook/<token> is handed to the net thread (an eventfd says one
 * waits), which handles it exactly as a direct POST and answers back through
 * ocd_hookfwd_answer; any other path the worker answers 404 itself. Nothing of
 * a request -- path, header or body -- is written to the database, to disk or
 * to a log: the log has its status and its body's size. */

#include <stddef.h>
#include <stdint.h>

/* A forwarded request's jobs carry this bit in their conn_id, and the
 * request's sequence number below it, so the answer finds its way back. */
#define OCD_HOOKFWD_CONN_BIT (1ull << 62)

#define OCD_HOOKFWD_BODY_MAX  (1024u * 1024u)        /* a request's or answer's body */
#define OCD_HOOKFWD_MSG_MAX   (2u * 1024u * 1024u)   /* one message the daemon sends */
#define OCD_HOOKFWD_IN_MAX    (4u * 1024u * 1024u)   /* one message it takes */

typedef struct ocd_hookfwd ocd_hookfwd;

/* Start holding the connection to `central_url`'s origin (https://, or
 * http:// to loopback only, for a test), as `audience`, signing with
 * `privkey_pem`. NULL on failure. */
ocd_hookfwd *ocd_hookfwd_start(const char *central_url, const char *audience, const char *privkey_pem);
void ocd_hookfwd_stop(ocd_hookfwd *h);

/* The connection's state: connecting, ready (taking requests), waiting to
 * connect again, or stopped for good (after 4001 or 4002; the close code in
 * *code). */
enum { OCD_HOOKFWD_CONNECTING = 0, OCD_HOOKFWD_READY, OCD_HOOKFWD_STOPPED, OCD_HOOKFWD_WAITING };
int ocd_hookfwd_state(ocd_hookfwd *h, int *code);
/* Wait for the state to be `want`: its close code. For the tests. */
int ocd_hookfwd_wait_state(ocd_hookfwd *h, int want);
/* A field of the last `ready` (mail_domain, mail_alias), for whoever asks: 0, or -1. */
int ocd_hookfwd_ready_field(ocd_hookfwd *h, const char *name, char *out, size_t cap);

/* The net thread's side: readable while a request waits; take one (1) or none
 * (0); answer it by its seq. */
int ocd_hookfwd_eventfd(const ocd_hookfwd *h);
typedef struct {
    uint64_t seq;
    char    *path;                /* as it arrived, its query included */
    char     ctype[128];          /* its Content-Type, or "" */
    char    *body;
    size_t   body_len;
} ocd_hookfwd_req;
int  ocd_hookfwd_take(ocd_hookfwd *h, ocd_hookfwd_req *out);
void ocd_hookfwd_req_free(ocd_hookfwd_req *r);
void ocd_hookfwd_answer(ocd_hookfwd *h, uint64_t seq, int status, const char *ctype, const char *body, size_t len);

/* Messages of another type (an incoming mail's `mail`), and each `ready`: `fn` gets each
 * one's JSON on the worker thread. One handler per type; 0, or -1 when the table is full. */
typedef void (*ocd_hookfwd_handler)(void *ctx, const char *json, size_t len);
int ocd_hookfwd_on(const char *type, ocd_hookfwd_handler fn, void *ctx);

/* ---- the contract's codec, pure, for the tests ---------------------------- */

/* The hello for `nonce`: {"type":"hello","audienceId","signature"}. Its length, or 0. */
size_t ocd_hookfwd_hello(char *out, size_t cap, const char *audience, const char *privkey_pem, const char *nonce);

/* A message from central, read. Strings point into `json` unless noted. */
enum { OCD_HOOKFWD_MSG_BAD = 0, OCD_HOOKFWD_MSG_CHALLENGE, OCD_HOOKFWD_MSG_READY,
       OCD_HOOKFWD_MSG_REQUEST, OCD_HOOKFWD_MSG_OTHER };
typedef struct {
    int    kind;
    char   type[32];              /* as sent */
    char   nonce[64];             /* CHALLENGE */
    char   id[128];               /* REQUEST */
    char   method[16];
    char  *path;                  /* REQUEST, heap */
    char   ctype[128];            /* REQUEST: its Content-Type header, or "" */
    char  *body;                  /* REQUEST: decoded, heap */
    size_t body_len;
} ocd_hookfwd_msg;
int  ocd_hookfwd_parse(const char *json, size_t len, ocd_hookfwd_msg *m);
void ocd_hookfwd_msg_free(ocd_hookfwd_msg *m);

/* An answer: {"type":"response","id","status","headers","body"}, heap, its
 * length in *len; NULL when it would be over OCD_HOOKFWD_MSG_MAX. A body over
 * OCD_HOOKFWD_BODY_MAX is answered 502 with none. */
char *ocd_hookfwd_response(const char *id, int status, const char *ctype, const char *body, size_t blen, size_t *len);

/* Whether a header is one that is never passed on: hop-by-hop, or Content-Length. */
int ocd_hookfwd_hop_header(const char *name);

#endif
