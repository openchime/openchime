/*
 * Socket Mode (docs/details/APPS.md §5.3): an external app that chose
 * `delivery: socket` receives its events over a connection it opens itself,
 * so it can run with no public address.
 *
 * `apps.connections.open`, called with the install's app-level token, gets a
 * single-use ticket in a `wss://` address on the shared listener; the app
 * connects to it within OCD_APPSOCK_TICKET_MS. The connection is then told
 * `hello`, and from there carries envelopes:
 *
 *   {"envelope_id":..,"type":"events_api","payload":{..},
 *    "accepts_response_payload":false,"retry_attempt":n,"retry_reason":".."}
 *
 * the payload exactly the body HTTP delivery would post. The app answers each
 * with {"envelope_id":..} (and, where one is accepted, a "payload" standing in
 * for an HTTP response body) within OCD_APPSOCK_ACK_MS. One acknowledged is
 * done; one not, or one in flight when its connection goes, is tried again
 * as a failed HTTP delivery is -- and an install's first connection takes
 * every event still waiting for it, so nothing is lost across a reconnect.
 * Before the daemon closes a connection itself it says `disconnect`.
 *
 * This is the bookkeeping only, with no socket and no clock of its own: the
 * net loop owns the connections (netloop.appsock.c) and the writer the queue
 * (app_deliveries).
 */
#ifndef OCD_APPSOCKET_H
#define OCD_APPSOCKET_H

#include <stddef.h>
#include <stdint.h>

#include "ocd/mcp.h"

#define OCD_APPSOCK_PATH       "/apps/socket"
#define OCD_APPSOCK_TICKET_MS  30000u   /* how long an address from apps.connections.open is good */
#define OCD_APPSOCK_ACK_MS     3000u    /* an envelope's acknowledgement, at most this late */
#define OCD_APPSOCK_INFLIGHT   32u      /* envelopes unacknowledged on one connection */
#define OCD_APPSOCK_PER_APP    10u      /* connections one install may hold at once */
#define OCD_APPSOCK_MSG_MAX    65536u   /* one message from an app */
#define OCD_APPSOCK_TICKET_LEN 32u      /* hex characters */
/* An envelope's `delivery` with this bit is a command's or shortcut's run
 * (its tag), not a row of the queue. */
#define OCD_APPSOCK_RUN_BIT    (1ull << 63)

typedef struct ocd_appsock ocd_appsock;

ocd_appsock *ocd_appsock_new(void);
void         ocd_appsock_free(ocd_appsock *s);

/* A ticket for `install`, good until now + OCD_APPSOCK_TICKET_MS, into `out`
 * (OCD_APPSOCK_TICKET_LEN hex and a NUL). 0, or -1. */
int ocd_appsock_ticket(ocd_appsock *s, uint64_t install, uint64_t now, char out[OCD_APPSOCK_TICKET_LEN + 1]);
/* The install a ticket in the query of `path` ("/apps/socket?ticket=..") was
 * made for, using it up; 0 when it names none, one used, or one expired. */
uint64_t ocd_appsock_redeem(ocd_appsock *s, const char *path, size_t len, uint64_t now);

/* Connection `conn` now carries `install`'s envelopes. 0; -1 when the install
 * already holds OCD_APPSOCK_PER_APP. `*first`: no other was open for it. */
int      ocd_appsock_attach(ocd_appsock *s, uint64_t conn, uint64_t install, int *first);
uint64_t ocd_appsock_install_of(const ocd_appsock *s, uint64_t conn);
/* How many connections `install` holds. */
unsigned ocd_appsock_count(const ocd_appsock *s, uint64_t install);
/* The installs holding a connection, each once, up to `cap`; how many. */
size_t   ocd_appsock_installs(const ocd_appsock *s, uint64_t *out, size_t cap);
/* The connections `install` holds, up to `cap`; how many. */
size_t   ocd_appsock_conns_of(const ocd_appsock *s, uint64_t install, uint64_t *out, size_t cap);

/* What became of an envelope: `delivery` the app_deliveries row; `ok` it was
 * acknowledged; otherwise `reason` says why not ("timeout",
 * "connection_closed"). `payload` (malloc'd, or NULL) the acknowledgement's. */
typedef struct {
    uint64_t delivery;
    uint64_t conn;
    int      ok;
    char     reason[24];
    char    *payload;
} ocd_appsock_done;

/* `conn` is gone: what was in flight on it, each not ok with
 * "connection_closed", into `out` (up to `cap`); how many. */
size_t ocd_appsock_detach(ocd_appsock *s, uint64_t conn, ocd_appsock_done *out, size_t cap);

/* The connection of `install` with the most room for an envelope, or 0 when
 * every one is full. */
uint64_t ocd_appsock_pick(const ocd_appsock *s, uint64_t install);
/* Room for envelopes across `install`'s connections. */
unsigned ocd_appsock_room(const ocd_appsock *s, uint64_t install);
/* Whether a take for `install` is outstanding, and setting it. */
int  ocd_appsock_taking(const ocd_appsock *s, uint64_t install);
void ocd_appsock_set_taking(ocd_appsock *s, uint64_t install, int on);

/* The envelope for app_deliveries row `delivery` on `conn`, into `b`: its
 * type ("events_api", "slash_commands", "interactive"), the payload as HTTP
 * delivery would post it, and the try it is. Recorded as in flight until now
 * + OCD_APPSOCK_ACK_MS. 0, or -1 (no such connection, or it is full). */
int ocd_appsock_envelope(ocd_appsock *s, uint64_t conn, uint64_t delivery, const char *type,
                         const char *payload, int accepts_response, uint32_t attempts,
                         const char *reason, uint64_t now, ocd_mcp_buf *b);

/* A message from the app on `conn`: an acknowledgement is matched to its
 * envelope and reported in `*out` (1). 0: nothing to report (an unknown or
 * late envelope_id). -1: not an acknowledgement at all. */
int ocd_appsock_message(ocd_appsock *s, uint64_t conn, const char *json, size_t len, ocd_appsock_done *out);

/* Envelopes past their acknowledgement time at `now`, each not ok with
 * "timeout", into `out` (up to `cap`); how many. */
size_t ocd_appsock_expired(ocd_appsock *s, uint64_t now, ocd_appsock_done *out, size_t cap);

/* The first message on a connection, and the last the daemon sends. */
void ocd_appsock_hello(const ocd_appsock *s, uint64_t install, ocd_mcp_buf *b);
void ocd_appsock_disconnect(const char *reason, ocd_mcp_buf *b);

#endif
