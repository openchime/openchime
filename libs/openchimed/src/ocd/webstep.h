/*
 * A local account's second step on the daemon's pages (AUTH.md §8.6): the page
 * whose password was right is answered with the step page, not a token, and
 * carries a ticket to it. The ticket stands for what the password page proved
 * -- whose account, which version of its password -- and what that page was
 * going to do: a sign-in's callback and challenge, a device code to approve, or
 * a password change's new key.
 *
 * The tickets, in the event loop's memory: bounded in all and per source, five
 * minutes and five wrong codes each, dropped by a restart. The loop's alone --
 * no locks. Only a hash of a ticket is kept, so this table is no list of them.
 */
#ifndef OCD_WEBSTEP_H
#define OCD_WEBSTEP_H

#include <stddef.h>
#include <stdint.h>

#define OCD_STEP_TTL_MS     (5u * 60u * 1000u)
#define OCD_STEP_TRIES      5
#define OCD_STEP_MAX        256
#define OCD_STEP_PER_SOURCE 32   /* an office behind one address signs in at once */
#define OCD_STEP_TICKET_LEN 43    /* base64url of 32 random bytes */

/* What a ticket stands for. `page` is the page it finishes (ocd_page_kind). */
typedef struct {
    int      page;
    uint64_t uid, version;
    char     redirect_uri[512], nonce[48];   /* a sign-in's */
    char     user_code[16];                  /* a device approval's */
    int      pw;                             /* a password change's new key */
    uint32_t pw_mem;
    uint8_t  pw_salt[16], pw_hash[32];
    /* A passkey (AUTH.md §8.6), on the trusted name the page was reached at: its
     * relying party and origin, the ceremony's challenge (base64url), and the
     * person's username; `stage` 1 once a code has allowed adding one. */
    char     rp[256], origin[300], challenge[48], user[128];
    char     creds[720];                     /* its passkeys there, base64url, comma-separated */
    int      stage;
} ocd_step_ticket;

typedef struct ocd_websteps ocd_websteps;

ocd_websteps *ocd_websteps_new(void);
void         ocd_websteps_free(ocd_websteps *s);

/* Keep `t` for `source` (its limiter key): the ticket, written to `out`. 0; -1
 * when the table is full; -2 when this source already holds its share. */
int ocd_websteps_put(ocd_websteps *s, const char *source, const ocd_step_ticket *t, uint64_t now_ms,
                    char out[OCD_STEP_TICKET_LEN + 1]);
/* What a live ticket stands for, copied. 1, or 0 if there is none. */
int ocd_websteps_get(ocd_websteps *s, const char *ticket, uint64_t now_ms, ocd_step_ticket *out);
/* A wrong code against it: the tries it has left, 0 once it is gone. */
int ocd_websteps_fail(ocd_websteps *s, const char *ticket, uint64_t now_ms);
/* Spent: gone. */
void ocd_websteps_drop(ocd_websteps *s, const char *ticket);

#endif /* OCD_WEBSTEP_H */
