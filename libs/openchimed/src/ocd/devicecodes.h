/*
 * Device codes (AUTH.md §8.11, RFC 8628): a client with no browser of its own --
 * the terminal client over SSH -- asks for a code, shows it, and polls; the
 * person enters it on the daemon's /device page, on any device, signs in there
 * and approves; the page's sign-in mints the ID token, bound to the client's
 * PKCE challenge, and the next poll hands it over.
 *
 * The pending requests, in the event loop's memory: bounded in all and per
 * source, ten minutes each, dropped by a restart. The loop's alone -- no locks.
 */
#ifndef OCD_DEVICECODES_H
#define OCD_DEVICECODES_H

#include <stddef.h>
#include <stdint.h>

#define OCD_DEVICE_TTL_MS      (10u * 60u * 1000u)
#define OCD_DEVICE_INTERVAL_S  5u
#define OCD_DEVICE_MAX         256
#define OCD_DEVICE_PER_SOURCE  5
#define OCD_DEVICE_CODE_LEN    43    /* base64url of 32 random bytes: the client's secret */
#define OCD_USER_CODE_LEN      9     /* "XXXX-XXXX": what the person types */

typedef struct ocd_devcodes ocd_devcodes;

ocd_devcodes *ocd_devcodes_new(void);
void         ocd_devcodes_free(ocd_devcodes *d);
/* A test's knob: how long a request lives. 0 restores OCD_DEVICE_TTL_MS. */
void         ocd_devcodes_set_ttl(ocd_devcodes *d, uint64_t ms);
/* ...and the interval a client is asked to poll at, in seconds. 0 restores
 * OCD_DEVICE_INTERVAL_S. */
void         ocd_devcodes_set_interval(ocd_devcodes *d, unsigned s);
unsigned     ocd_devcodes_interval(const ocd_devcodes *d);

/* A new request from `source` (its limiter key, ocd_source_key) at `addr`, bound
 * to `challenge`: the secret the client polls with and the code the person
 * types. 0; -1 when the table is full; -2 when this source already has
 * OCD_DEVICE_PER_SOURCE pending. */
int ocd_devcodes_begin(ocd_devcodes *d, const char *source, const char *addr, const char *challenge,
                      uint64_t now_ms, char device_code[OCD_DEVICE_CODE_LEN + 1],
                      char user_code[OCD_USER_CODE_LEN + 1]);

typedef enum {
    OCD_DEV_PENDING,   /* not approved yet */
    OCD_DEV_SLOW,      /* polled sooner than the interval: it is now longer */
    OCD_DEV_GONE,      /* no such request, expired, or already collected */
    OCD_DEV_DENIED,    /* refused on the page; the request is gone */
    OCD_DEV_TOKEN      /* approved: *token is the caller's to free; the request is gone */
} ocd_dev_poll;

/* A poll by the client's secret. `interval_s` gets the interval to keep to. */
ocd_dev_poll ocd_devcodes_poll(ocd_devcodes *d, const char *device_code, uint64_t now_ms,
                             char **token, unsigned *interval_s);

/* What the page shows for a code a person typed -- upper or lower case, with or
 * without its dash -- if it is pending. */
typedef struct {
    char     user_code[OCD_USER_CODE_LEN + 1];
    char     challenge[48];
    char     addr[46];
    uint64_t created_ms;
} ocd_dev_info;
int ocd_devcodes_find(ocd_devcodes *d, const char *typed, uint64_t now_ms, ocd_dev_info *out);

/* The page's answer for a pending code: approved with the token the sign-in
 * minted (copied), or denied. 0, or -1 if it is no longer pending. */
int ocd_devcodes_approve(ocd_devcodes *d, const char *user_code, const char *token, uint64_t now_ms);
int ocd_devcodes_deny(ocd_devcodes *d, const char *user_code, uint64_t now_ms);

/* The code a person typed, as stored: upper case, "XXXX-XXXX". 0, or -1 if it
 * cannot be one. */
int ocd_user_code_normalise(const char *typed, char out[OCD_USER_CODE_LEN + 1]);

#endif /* OCD_DEVICECODES_H */
