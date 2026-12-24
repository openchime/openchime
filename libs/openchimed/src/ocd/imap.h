/*
 * The mailbox the daemon watches for mail (docs/details/EMAIL.md, "Inbound"): an
 * IMAP4rev1 client (RFC 3501, IDLE RFC 2177, MOVE RFC 6851) that signs in, hands
 * over every message in one folder, and moves each handled one to another, or
 * deletes it. Over the mail connection's table (mailnet.h), so a test plays the
 * server.
 */
#ifndef OCD_IMAP_H
#define OCD_IMAP_H

#include <stddef.h>
#include <stdint.h>

#include "ocd/mailnet.h"

#define OCD_IMAP_MSG_MAX  (10u * 1024u * 1024u)     /* one message (REQ-399) */
#define OCD_IMAP_IDLE_MS  (25u * 60u * 1000u)       /* IDLE is begun again before a server ends it */
#define OCD_IMAP_POLL_MS  (2u * 60u * 1000u)        /* where there is no IDLE */

typedef struct {
    const char *host;
    int         port, starttls;         /* TLS from the start, or STARTTLS */
    const char *user, *password;
    /* XOAUTH2 in place of the password: an access token into `out`; 0, or -1 with why. */
    int       (*token)(void *ctx, char *out, size_t cap, char *err, size_t errcap);
    void       *token_ctx;
    const char *folder;                 /* "INBOX" */
    const char *done;                   /* where a handled message goes; "" deletes it */
    const ocd_mail_net *net;            /* NULL: the network */
} ocd_imap_opts;

/* One message, whole; or NULL with its size, when it is over OCD_IMAP_MSG_MAX.
 * 1: handled, it leaves the folder; 0: not now, it is offered again later. */
typedef int (*ocd_imap_take)(void *ctx, const char *raw, size_t len);

/* Connected, signed in, and watching until `stopping(ctx)` or the connection ends:
 * 0 stopped, -1 with why. `*was_ready` is set once the folder was read. */
int ocd_imap_watch(const ocd_imap_opts *o, ocd_imap_take take, int (*stopping)(void *ctx), void *ctx,
                   int *was_ready, char *err, size_t cap);

/* --- the answers, pure ------------------------------------------------------------- */

/* One answer at the front of `b`: its length; 0 when it is not all there yet; -1 when
 * it is none. `line` is its first line without its end; a literal in it is `lit`. */
typedef struct { const char *line; size_t line_len; const char *lit; size_t lit_len; } ocd_imap_resp;
long ocd_imap_parse(const char *b, size_t n, ocd_imap_resp *r);

#endif /* OCD_IMAP_H */
