/*
 * The email the daemon sends (docs/details/EMAIL.md, ARCH-126): a message is a
 * kind and its fields -- names, counts, times and destinations, never message
 * text -- written into the outbox (email_outbox) in the transaction that owes
 * it, and worked from there by a thread of its own, through one provider. The
 * provider renders it; nothing here reads the event loop or writes the
 * database, whose writer records what became of each.
 */
#ifndef OCD_EMAIL_H
#define OCD_EMAIL_H

#include <stddef.h>
#include <stdint.h>

#include "ocd/config.h"
#include "ocd/dbwriter.h"
#include "ocd/emailmsg.h"

typedef enum { OCD_EMAIL_SENT, OCD_EMAIL_RETRY, OCD_EMAIL_REFUSED } ocd_email_outcome;

/* How a message leaves: `send` takes one, blocking, on the outbox's thread, and
 * says why when it was not sent -- never with the address in it. */
typedef struct {
    const char *name;
    ocd_email_outcome (*send)(void *ctx, const ocd_email_msg *m, char *why, size_t cap);
    void *ctx;
} ocd_email_provider;

/* `null`: every message taken and dropped, and counted. */
ocd_email_outcome ocd_email_null_send(void *ctx, const ocd_email_msg *m, char *why, size_t cap);
uint64_t ocd_email_null_count(void);

/* `openchime`: relayed to central, signed with the enrollment key. Opened with
 * the enrollment URL (only its origin is used) and identity, copied. */
typedef struct ocd_email_central ocd_email_central;
ocd_email_central *ocd_email_central_open(const char *enroll_url, const char *audience, const char *privkey_pem);
ocd_email_outcome  ocd_email_central_send(void *central, const ocd_email_msg *m, char *why, size_t cap);
void               ocd_email_central_close(ocd_email_central *c);

/* What the boot refuses of the email settings in `cfg`, in words for the log,
 * or NULL: `openchime` without an enrollment (`enrolled` when this box has its
 * key and audience), or `smtp` without its host, sender or https links. */
const char *ocd_email_boot_refusal(const ocd_config *cfg, int enrolled);

/* --- the outbox ------------------------------------------------------------------ */

#define OCD_EMAIL_BACKOFF_MS     30000ull      /* before the second try, doubling */
#define OCD_EMAIL_BACKOFF_MAX_MS 3600000ull    /* up to an hour */
#define OCD_EMAIL_GIVE_UP_MS     86400000ull   /* a day after it was owed, it is not worth sending */

/* How long after try number `attempts` (1 the first) the next is made. */
uint64_t ocd_email_backoff(int attempts);

typedef struct ocd_email ocd_email;

/* The worker over the outbox in the database at `db_path`, read on a connection
 * of its own; what became of each goes to `dbw`. `mail` sends every kind but an
 * invitation, which `invites` sends; either may be NULL, and then rows of its
 * kinds wait. _new starts no thread: ocd_email_step is the caller's to run. */
ocd_email *ocd_email_start(const char *db_path, ocd_dbwriter *dbw, const ocd_email_provider *mail,
                           const ocd_email_provider *invites);
ocd_email *ocd_email_new(const char *db_path, ocd_dbwriter *dbw, const ocd_email_provider *mail,
                         const ocd_email_provider *invites);
/* Send, on the calling thread, every row due by `now_ms` (the wall clock).
 * Returns when the next is due, UINT64_MAX when none waits. */
uint64_t ocd_email_step(ocd_email *e, uint64_t now_ms);
/* Something may be owed: look now. Never blocks; a no-op for NULL. */
void ocd_email_wake(ocd_email *e);
/* Stop: a message being sent finishes; the rest wait in the outbox. */
void ocd_email_stop(ocd_email *e);

#endif /* OCD_EMAIL_H */
