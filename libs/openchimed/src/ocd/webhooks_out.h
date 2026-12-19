/*
 * Outgoing webhooks' delivery (docs/details/WEBHOOKS.md). The writer keeps the
 * queue (webhook_deliveries, migration 0092); the net thread takes what is due
 * from it and hands each delivery here, and this worker, on a thread of its
 * own, opens the webhook's secret under the factor key, signs the envelope as
 * docs/details/APPS.md §5.2 says and POSTs it. A 2xx within 3 s completes it;
 * anything else is a failure, which the writer schedules again. The same
 * worker makes the endpoint check a webhook's creation waits on: a signed
 * url_verification whose challenge the endpoint must echo. The net loop never
 * waits on either.
 */
#ifndef OCD_WEBHOOKS_OUT_H
#define OCD_WEBHOOKS_OUT_H

#include <stddef.h>
#include <stdint.h>

#include "ocd/dbwriter.h"   /* ocd_outwh_due, OCD_OUTWH_SECRET_LEN */
#include "ocd/totp.h"       /* OCD_FACTOR_KEY_LEN */

/* What a request got back: `status` 0 when no HTTP answer came, and then
 * `timed_out` when time ran out rather than the connection failing. */
typedef struct {
    int    status;
    int    timed_out;
    int    no_retry;    /* it answered X-Slack-No-Retry: 1 */
    char  *body;        /* heap, NUL-terminated; may be NULL */
    size_t body_len;
} ocd_owh_reply;

/* Send one POST: `headers` are extra header lines, each ending "\r\n". 0 with
 * `out` filled (any status), or -1 when nothing came back -- `out->timed_out`
 * says whether time ran out. */
typedef int (*ocd_owh_sender)(void *ctx, const char *url, const char *headers, const char *body,
                             size_t len, int timeout_ms, ocd_owh_reply *out);
/* Unix time in milliseconds. */
typedef uint64_t (*ocd_owh_clock)(void *ctx);

typedef struct ocd_webhooks_out ocd_webhooks_out;

/* What the worker finished: a delivery (`delivery`, with `ok` or the retry
 * `reason` it failed with), or a creation's check (`check_tag`, `ok`). */
typedef struct {
    uint64_t delivery;
    uint64_t check_tag;
    int      vouch;        /* a vouch's: check_tag is its tag, ok whether it said yes */
    int      app;          /* `delivery` is an app's (ocd_outwh_due.app) */
    int      run;          /* an app's command or shortcut: check_tag is its tag, `body`
                            * what the app answered (heap, the taker's to free) */
    char    *body;
    int      ok;
    char     reason[24];
} ocd_owh_result;

#define OCD_OUTWH_TIMEOUT_MS 3000
/* Deliveries handed over and not yet finished, at most. */
#define OCD_OUTWH_INFLIGHT_MAX OCD_OUTWH_TAKE_MAX

/* Start the worker with the factor key (copied). `send` and `clock` NULL are
 * the real ones: HTTPS (libs/openchimed/src/ocd/https_client.h) and the system's clock. NULL on
 * failure. */
ocd_webhooks_out *ocd_webhooks_out_start(const uint8_t key[OCD_FACTOR_KEY_LEN], ocd_owh_sender send,
                                       ocd_owh_clock clock, void *ctx);
/* The same worker without its thread: nothing is sent until the caller runs
 * ocd_webhooks_out_step. Stopped with ocd_webhooks_out_stop. */
ocd_webhooks_out *ocd_webhooks_out_new(const uint8_t key[OCD_FACTOR_KEY_LEN], ocd_owh_sender send,
                                     ocd_owh_clock clock, void *ctx);
/* Make, on the calling thread, every check and delivery handed over, each
 * signed as of `now_ms` (the worker's clock), its result then waiting for
 * ocd_webhooks_out_next. Returns how many it made. The thread
 * ocd_webhooks_out_start starts runs this. */
int  ocd_webhooks_out_step(ocd_webhooks_out *o, uint64_t now_ms);
/* Readable when a result is waiting. */
int  ocd_webhooks_out_eventfd(ocd_webhooks_out *o);
/* How many deliveries are handed over and not finished. */
int  ocd_webhooks_out_pending(ocd_webhooks_out *o);
/* Hand over a delivery taken from the queue (copied). Never blocks. */
void ocd_webhooks_out_deliver(ocd_webhooks_out *o, const ocd_outwh_due *d);
/* Check an endpoint for a creation: `tag` comes back with the outcome. */
void ocd_webhooks_out_check(ocd_webhooks_out *o, uint64_t tag, const char *url,
                           const uint8_t secret[OCD_OUTWH_SECRET_LEN]);
/* Ask a widget's verification webhook (WEB-WIDGET.md §3c) whether it vouches
 * for what `body` says: POSTed to `url` signed with `secret` (its text) as a
 * delivery is, at a public address only, answered within OCD_WIDGET_VOUCH_MS.
 * `tag` comes back, with ok when it answered 2xx {"verified":true}. */
void ocd_webhooks_out_vouch(ocd_webhooks_out *o, uint64_t tag, const char *url, const char *secret, const char *body);
/* Deliver an app's slash command or shortcut (APPS.md §6): `form` POSTed
 * form-encoded to `url`, signed with `secret` (its text) as an event is, and
 * answered within OCD_OUTWH_TIMEOUT_MS. `tag` comes back, with ok and the
 * answer's body for a 2xx. */
void ocd_webhooks_out_run(ocd_webhooks_out *o, uint64_t tag, const char *url, const char *secret, const char *form);
/* The next finished one: 1 and `r`, or 0. */
int  ocd_webhooks_out_next(ocd_webhooks_out *o, ocd_owh_result *r);
/* Stop: a request under way finishes, the rest are dropped -- deliveries stay
 * queued in the store and are taken again. A no-op for NULL. */
void ocd_webhooks_out_stop(ocd_webhooks_out *o);

/* ---- exposed for testing ---- */

/* A secret as it is shown and used: its 40 lowercase hex digits. */
void ocd_owh_secret_text(const uint8_t raw[OCD_OUTWH_SECRET_LEN], char out[2 * OCD_OUTWH_SECRET_LEN + 1]);
/* X-Slack-Signature: "v0=" and the hex HMAC-SHA-256, keyed by the secret's
 * text, of "v0:{ts}:{body}". 0, or -1. */
int  ocd_owh_sign(const char *secret_text, uint64_t ts, const char *body, size_t len, char out[3 + 64 + 1]);
/* Whether `reply` echoes `challenge`: the body is the challenge, or JSON whose
 * "challenge" is. */
int  ocd_owh_echoes(const char *body, size_t len, const char *challenge);

#endif /* OCD_WEBHOOKS_OUT_H */
