/*
 * The addresses mail comes in at (docs/details/EMAIL.md §10): each carries a
 * 128-bit token as 26 characters of lower-case base32. A token is made from the
 * address's own random nonce under `mail.key`, so it can be shown again to whoever
 * may see it while the database holds only its hash.
 */
#ifndef OCD_MAILADDR_H
#define OCD_MAILADDR_H

#include <stddef.h>
#include <stdint.h>

#define OCD_MAIL_TOKEN_LEN  26
#define OCD_MAIL_NONCE_LEN  16

/* What a source is told became of a message. */
enum { OCD_MAIL_TAKEN = 202, OCD_MAIL_NONE = 404, OCD_MAIL_OVER = 413, OCD_MAIL_BUSY = 429, OCD_MAIL_RETRY = 503 };

/* Address policies (REQ-412). */
enum { OCD_MAIL_FROM_ANYONE = 0, OCD_MAIL_FROM_MEMBERS = 1, OCD_MAIL_FROM_LIST = 2, OCD_MAIL_FROM_ME = 3 };

/* The key and how an address is written: "chime+{token}@example.com". Copied; NULL
 * for either leaves it as it is, "" for no format. Any thread may read them after. */
void ocd_mailaddr_set(const uint8_t key[32], const char *format);
/* Through central, the format central assigns: "<alias>.{token}@<domain>",
 * from its `ready` message's `mail_alias` and `mail_domain`. 0, or -1 when it
 * names none that makes one. */
int  ocd_mailaddr_central_format(const char *ready_json, size_t len, char *out, size_t cap);
/* Whether `format` is one: "{token}" once, right before its "@" and after a ".", "+" or "-". */
int  ocd_mailaddr_format_ok(const char *format);

/* The token of an address's nonce: 0, or -1 with no key. */
int  ocd_mailaddr_token(const uint8_t nonce[OCD_MAIL_NONCE_LEN], char out[OCD_MAIL_TOKEN_LEN + 1]);
/* The whole address of a token: 0, or -1 with no format. */
int  ocd_mailaddr_write(const char *token, char *out, size_t cap);
/* What is stored of a token, its case aside. */
void ocd_mailaddr_hash(const char *token, uint8_t out[32]);
/* The token an address carries: the last 26 characters of its local part, after a
 * ".", "+" or "-", lower-cased. 1, or 0 when it has none. */
int  ocd_mailaddr_find(const char *address, char out[OCD_MAIL_TOKEN_LEN + 1]);

#endif /* OCD_MAILADDR_H */
