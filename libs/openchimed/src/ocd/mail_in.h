/*
 * Mail into the workspace (docs/details/EMAIL.md §10, ARCH-142). Every source --
 * central, the webhook, a mailbox -- hands over one raw message and what it knows
 * of its sender, and all go the same way: the address's token found, its sender
 * policy asked, the message parsed and its files stored on the thread that came
 * with it, and the post made on the writer. What a source is answered is one of
 * the codes below, whichever it is.
 */
#ifndef OCD_MAIL_IN_H
#define OCD_MAIL_IN_H

#include <stddef.h>
#include <stdint.h>

#include "ocd/blobstore.h"
#include "ocd/dbwriter.h"
#include "ocd/mailaddr.h"

#define OCD_MAIL_MAX        (10u * 1024u * 1024u)   /* one message, whole (REQ-413) */
#define OCD_MAIL_FILES      20
#define OCD_MAIL_TEXT_MAX   40000                   /* characters; the rest is cut, and said to be */
#define OCD_MAIL_PER_MIN    30                      /* to one address, in a minute */
#define OCD_MAIL_WS_PER_MIN 120                     /* to the workspace */

/* What a source knows: the envelope's recipient, NULL to look in the message's own
 * headers; and whether the sender's address was proved theirs (DMARC): 1, 0, or -1
 * to read an Authentication-Results header from OPENCHIME_MAIL_AUTHSERV_ID. */
typedef struct { const char *recipient; int proved; } ocd_mail_trust;

typedef struct ocd_mail_in ocd_mail_in;

/* `submit` hands a finished post to the event loop, which checks its content as any
 * post's and writes it; what came of it returns through ocd_mail_in_done, always,
 * since whoever brought the mail waits for it with no limit of its own. `blobs`
 * NULL leaves files out. */
typedef void (*ocd_mail_submit)(void *ctx, ocd_job *j);
ocd_mail_in *ocd_mail_in_open(const char *db_path, ocd_blobstore *blobs, ocd_mail_submit submit, void *ctx);
/* No more posts will be answered: whoever waits for one goes, with OCD_MAIL_RETRY, and
 * so does whoever asks after. Before the sources' threads are joined, and the loop
 * that answered has ended. NULL is a no-op. */
void ocd_mail_in_stop(ocd_mail_in *m);
void ocd_mail_in_close(ocd_mail_in *m);      /* stopped first, if it was not */

/* Take one message, blocking until it is posted or refused. Any thread. */
int  ocd_mail_in_take(ocd_mail_in *m, const char *raw, size_t len, const ocd_mail_trust *t);
/* The same on a thread of the pipeline's, for a caller that cannot wait: `done` is
 * called there with the answer. `raw` is copied. 0, or -1 when too many wait. */
int  ocd_mail_in_later(ocd_mail_in *m, const char *raw, size_t len, const ocd_mail_trust *t,
                       void (*done)(void *ctx, uint64_t id, int status), void *ctx, uint64_t id);

/* The post `ticket` (its job's mail_ticket) came to `status`. NULL is a no-op. */
void ocd_mail_in_done(ocd_mail_in *m, uint64_t ticket, int status);

/* --- the parts, for the tests ------------------------------------------------------- */

/* Whether the topmost Authentication-Results header is `authserv`'s and says that
 * DMARC passed for the domain of `from`. */
int  ocd_mail_proved(const char *raw, size_t len, const char *authserv, const char *from);
/* The webhook's signature: "t", a newline and the body under `secret`, HMAC-SHA-256 in
 * hex; right, and `t` within five minutes of `now_s`. */
int  ocd_mail_signed(const char *secret, const char *t, const char *sig, const char *body, size_t len, int64_t now_s);

#endif /* OCD_MAIL_IN_H */
