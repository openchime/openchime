/*
 * The mail account's sign-in (docs/details/EMAIL.md §3): Google and Microsoft
 * take no password for SMTP or IMAP from a program, only a token of the
 * account's. The operator signs in once, with their own OAuth client, through
 * `openchimed --mail-signin`: at Microsoft with the device-authorization grant
 * (RFC 8628), a code typed into any browser; at Google, whose device grant
 * gives no mail scope, in the browser, the address it ends at pasted back (RFC
 * 8252, with PKCE). The refresh token that answers is kept sealed, an access
 * token made from it as each runs out. The `smtp` provider uses it now, and a
 * mailbox read later uses it too.
 */
#ifndef OCD_MAILAUTH_H
#define OCD_MAILAUTH_H

#include <stddef.h>
#include <stdint.h>

/* Where a provider's endpoints are, and what is asked for: `device_url` NULL
 * for one signed in to in the browser, `auth_url` NULL for the other. */
typedef struct { const char *name, *device_url, *auth_url, *token_url, *scope; } ocd_mailauth_provider;
/* "google" or "microsoft"; NULL for anything else. */
const ocd_mailauth_provider *ocd_mailauth_find(const char *name);

/* One form POST: its status and body (NUL-terminated, heap), or -1 with why.
 * NULL in the calls below is the network. */
typedef int (*ocd_mailauth_post)(void *ctx, const char *url, const char *form, char **body, char *err, size_t cap);

/* The grant begun: the code to type and where, and what the polling needs. */
typedef struct { char device_code[1024], user_code[64], url[256]; int interval_s, expires_s; } ocd_mailauth_grant;
int ocd_mailauth_begin(const ocd_mailauth_provider *p, const char *client_id, ocd_mailauth_post post, void *ctx,
                       ocd_mailauth_grant *g, char *err, size_t cap);
/* Asked once whether it was answered: 1 with the refresh token (heap) in
 * `*refresh`, 0 not yet (`g->interval_s` longer when told to slow down), -1
 * over, with why. */
int ocd_mailauth_poll(const ocd_mailauth_provider *p, const char *client_id, const char *client_secret, ocd_mailauth_post post, void *ctx,
                      ocd_mailauth_grant *g, char **refresh, char *err, size_t cap);

/* The browser's sign-in begun: the address to open, and what its answer is
 * checked with. 0, or -1 with why. */
typedef struct { char url[1200], verifier[64], state[48]; } ocd_mailauth_ask;
int ocd_mailauth_ask_begin(const ocd_mailauth_provider *p, const char *client_id, ocd_mailauth_ask *a, char *err, size_t cap);
/* `pasted`, the address the browser ended at, turned into the refresh token
 * (heap) in `*refresh`: 1, or -1 with why. */
int ocd_mailauth_ask_answer(const ocd_mailauth_provider *p, const char *client_id, const char *client_secret, ocd_mailauth_post post, void *ctx,
                            const ocd_mailauth_ask *a, const char *pasted, char **refresh, char *err, size_t cap);

/* The refresh token kept in `path` (mode 0600), sealed under the factor key and
 * bound to the provider and client it is for. 0, or -1 with why. */
int ocd_mailauth_save(const char *path, const uint8_t key[32], const char *provider, const char *client_id, const char *refresh, char *err, size_t cap);

/* The signed-in account: an access token whenever one is asked for, refreshed a
 * minute before it runs out. Safe from any thread. NULL with why when there is
 * no sign-in, or it is another client's. */
typedef struct ocd_mailauth ocd_mailauth;
ocd_mailauth *ocd_mailauth_open(const char *path, const uint8_t key[32], const char *provider, const char *client_id,
                                const char *client_secret, ocd_mailauth_post post, void *ctx, char *err, size_t cap);
/* ocd_smtp_opts.token's shape: `mailauth` the account. */
int  ocd_mailauth_token(void *mailauth, char *out, size_t cap, char *err, size_t errcap);
void ocd_mailauth_close(ocd_mailauth *a);

#endif /* OCD_MAILAUTH_H */
