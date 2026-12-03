/* Second-step tickets -- see webstep.h. */

#include "ocd/webstep.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocd/auth.h"     /* ocd_rand_bytes, ocd_sha256, ocd_ct_eq */
#include "ocd/jwt.h"      /* ocd_base64url_encode */

typedef struct {
    int            used;
    uint8_t        hash[32];          /* SHA-256 of the ticket */
    char           source[46];
    uint64_t       expires_ms;
    int            tries;
    ocd_step_ticket t;
} sentry;

struct ocd_websteps {
    sentry   e[OCD_STEP_MAX];
    uint64_t ttl_ms;
};

static void clear(sentry *x) { memset(x, 0, sizeof *x); }

ocd_websteps *ocd_websteps_new(void) {
    ocd_websteps *s = calloc(1, sizeof *s);
    if (s) s->ttl_ms = OCD_STEP_TTL_MS;
    return s;
}

void ocd_websteps_free(ocd_websteps *s) {
    if (!s) return;
    for (int i = 0; i < OCD_STEP_MAX; i++) clear(&s->e[i]);
    free(s);
}

static void sweep(ocd_websteps *s, uint64_t now) {
    for (int i = 0; i < OCD_STEP_MAX; i++)
        if (s->e[i].used && now >= s->e[i].expires_ms) clear(&s->e[i]);
}

static sentry *find(ocd_websteps *s, const char *ticket, uint64_t now) {
    if (!s || !ticket || strlen(ticket) != OCD_STEP_TICKET_LEN) return NULL;
    sweep(s, now);
    uint8_t h[32];
    if (ocd_sha256(ticket, OCD_STEP_TICKET_LEN, h) != 0) return NULL;
    sentry *hit = NULL;
    for (int i = 0; i < OCD_STEP_MAX; i++)
        if (s->e[i].used && ocd_ct_eq(s->e[i].hash, h, sizeof h)) hit = &s->e[i];
    return hit;
}

int ocd_websteps_put(ocd_websteps *s, const char *source, const ocd_step_ticket *t, uint64_t now_ms,
                    char out[OCD_STEP_TICKET_LEN + 1]) {
    sweep(s, now_ms);
    int mine = 0;
    sentry *slot = NULL;
    for (int i = 0; i < OCD_STEP_MAX; i++) {
        if (!s->e[i].used) { if (!slot) slot = &s->e[i]; continue; }
        if (strcmp(s->e[i].source, source ? source : "") == 0) mine++;
    }
    if (mine >= OCD_STEP_PER_SOURCE) return -2;
    if (!slot) return -1;
    uint8_t raw[32];
    if (ocd_rand_bytes(raw, sizeof raw) != 0) return -1;
    char enc[4 * ((sizeof raw + 2) / 3) + 1];   /* the encoder's own bound */
    size_t n = ocd_base64url_encode(raw, sizeof raw, enc);
    memset(raw, 0, sizeof raw);
    if (n != OCD_STEP_TICKET_LEN) { memset(enc, 0, sizeof enc); return -1; }
    memcpy(out, enc, OCD_STEP_TICKET_LEN + 1);
    memset(enc, 0, sizeof enc);
    if (ocd_sha256(out, OCD_STEP_TICKET_LEN, slot->hash) != 0) return -1;
    slot->used = 1;
    snprintf(slot->source, sizeof slot->source, "%s", source ? source : "");
    slot->expires_ms = now_ms + s->ttl_ms;
    slot->tries = OCD_STEP_TRIES;
    slot->t = *t;
    return 0;
}

int ocd_websteps_get(ocd_websteps *s, const char *ticket, uint64_t now_ms, ocd_step_ticket *out) {
    sentry *x = find(s, ticket, now_ms);
    if (!x) return 0;
    *out = x->t;
    return 1;
}

int ocd_websteps_fail(ocd_websteps *s, const char *ticket, uint64_t now_ms) {
    sentry *x = find(s, ticket, now_ms);
    if (!x) return 0;
    if (--x->tries <= 0) { clear(x); return 0; }
    return x->tries;
}

void ocd_websteps_drop(ocd_websteps *s, const char *ticket) {
    sentry *x = find(s, ticket, 0);
    if (x) clear(x);
}
