/*
 * Where mail comes from besides the webhook (docs/details/EMAIL.md §10): central,
 * which receives it, encrypts it to the workspace's mail key and says one waits
 * down the forwarding connection; and a mailbox of the operator's. Each has a
 * thread of its own and hands what it gets to the one pipeline (mail_in.h).
 */
#ifndef OCD_MAIL_SRC_H
#define OCD_MAIL_SRC_H

#include "ocd/imap.h"
#include "ocd/mail_in.h"

/* --- central --- */
typedef struct ocd_mail_central ocd_mail_central;
/* Registers the mail key kept in `key_path` with central, making and rotating it as
 * it must, and fetches each message central says it has. NULL when it cannot start. */
ocd_mail_central *ocd_mail_central_start(ocd_mail_in *in, const char *enroll_url, const char *audience, const char *privkey_pem, const char *key_path);
void ocd_mail_central_stop(ocd_mail_central *c);
/* Without the thread: the notice as it comes down the connection, and what is due at
 * `now_ms` (wall) done here. Returns when there is next something to do. */
ocd_mail_central *ocd_mail_central_new(ocd_mail_in *in, const char *enroll_url, const char *audience, const char *privkey_pem, const char *key_path);
void     ocd_mail_central_notice(void *c, const char *json, size_t len);
uint64_t ocd_mail_central_step(ocd_mail_central *c, uint64_t now_ms);

/* What central signs over with a message, so none of it can be altered apart from
 * it: the additional data of its sealing. Its length, or 0 when it does not fit. */
size_t ocd_mail_central_aad(char *out, size_t cap, const char *id, const char *audience, const char *recipient, const char *dmarc);
#define OCD_MAIL_CENTRAL_INFO "openchime-mail-v1"

/* --- a mailbox --- */
typedef struct ocd_mail_box ocd_mail_box;
/* `o` is copied; watched until stopped, and again after a drop, waiting longer each time. */
ocd_mail_box *ocd_mail_box_start(ocd_mail_in *in, const ocd_imap_opts *o);
void ocd_mail_box_stop(ocd_mail_box *b);
/* How long after failure number `n` in a row (1 the first). */
uint64_t ocd_mail_box_backoff(int n);

#endif /* OCD_MAIL_SRC_H */
