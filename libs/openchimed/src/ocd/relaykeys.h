/*
 * The relay's published keys (AUTH.md §3.3). A daemon enrolled with central
 * reads `<relay issuer>/jwks` (the issuer per central.h) at boot and daily, over HTTPS verified with
 * the built-in roots, and trusts the ES256 keys there beside any pinned one
 * (OPENCHIME_MANAGED_RELAY_KEY) -- which stays the floor whatever the fetch says. So a
 * rotation that publishes the next key a day before signing with it reaches
 * every enrolled daemon by itself.
 */
#ifndef OCD_RELAYKEYS_H
#define OCD_RELAYKEYS_H

#include <stddef.h>
#include <stdint.h>

#include "ocd/dbwriter.h"

#define OCD_RELAYKEYS_MAX 8   /* keys taken from one fetch */

typedef struct ocd_relaykeys ocd_relaykeys;

/* Every EC P-256 signing key in a JWKS document, as concatenated PEM
 * SubjectPublicKeyInfo blocks into `out`. The number of keys (at most
 * OCD_RELAYKEYS_MAX), 0 for a set with none, -1 for a document that is not one or
 * keys that do not fit. Pure. */
int ocd_relaykeys_pem(const char *jwks, size_t len, char *out, size_t cap);

/* Fetch `jwks_url` now, then daily -- every minute while it gets no good answer --
 * and give the writer each key set that parses. NULL on failure to start. */
ocd_relaykeys *ocd_relaykeys_start(const char *jwks_url, ocd_dbwriter *dbw);
/* The same worker without its thread: nothing is fetched until the caller runs
 * ocd_relaykeys_step. Stopped with ocd_relaykeys_stop. */
ocd_relaykeys *ocd_relaykeys_new(const char *jwks_url, ocd_dbwriter *dbw);
/* Fetch on the calling thread when a fetch is due by `now_ms` (the wall clock,
 * ocs_clock_wall_ms), the next counted from `now_ms`. Returns when the next is
 * due. The thread ocd_relaykeys_start starts runs this. */
uint64_t ocd_relaykeys_step(ocd_relaykeys *rk, uint64_t now_ms);
/* 1 once a fetch has given the writer a key set. */
int  ocd_relaykeys_fetched(ocd_relaykeys *rk);
void ocd_relaykeys_stop(ocd_relaykeys *rk);

#endif /* OCD_RELAYKEYS_H */
