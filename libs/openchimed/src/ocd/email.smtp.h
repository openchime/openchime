/*
 * The `smtp` provider (docs/details/EMAIL.md §3): the operator's own relay,
 * spoken to as a mail client does (RFC 5321, RFC 6409): implicit TLS, or
 * STARTTLS with nothing said in the clear before it, its certificate checked
 * against the daemon's roots; signed in with a password (AUTH PLAIN) or a
 * mail account's token (XOAUTH2, mailauth.h). A message is rendered here, as
 * plain text (email.render.c).
 */
#ifndef OCD_EMAIL_SMTP_H
#define OCD_EMAIL_SMTP_H

#include "ocd/email.h"
#include "ocd/mailnet.h"

enum { OCD_SMTP_TLS = 0, OCD_SMTP_STARTTLS = 1 };

typedef struct {
    const char *host;
    int         port;
    int         tls;                 /* OCD_SMTP_* */
    const char *user, *password;     /* both empty: no sign-in */
    const char *from;                /* the sender: "name@example.com", or "Name <name@example.com>" */
    /* XOAUTH2 in place of the password: an access token, fresh, into `out`; 0,
     * or -1 with why. NULL: the password. */
    int       (*token)(void *ctx, char *out, size_t cap, char *err, size_t errcap);
    void       *token_ctx;
    const char *origin;              /* the workspace's own address, "https://chat.example.com": its links */
    const char *workspace;           /* its name */
    const uint8_t *key;              /* 32 bytes the confirm and unsubscribe links are signed with */
    const ocd_mail_net *net;         /* NULL: the network */
} ocd_smtp_opts;

typedef struct ocd_smtp ocd_smtp;
ocd_smtp *ocd_smtp_open(const ocd_smtp_opts *o);      /* copied; NULL when out of memory or the sender is no address */
ocd_email_outcome ocd_smtp_send(void *smtp, const ocd_email_msg *m, char *why, size_t cap);
void ocd_smtp_close(ocd_smtp *s);

/* --- rendering (email.render.c) --------------------------------------------------------- */

/* The link's signature over what it asks and of whom (HMAC-SHA-256, base64url). */
void ocd_email_link_sign(const uint8_t key[32], int what, const char *address, char out[48]);
/* 1 when `sig` is right for it, compared in constant time. */
int  ocd_email_link_ok(const uint8_t key[32], int what, const char *address, const char *sig);

/* The whole message, headers and body, lines ending CRLF, heap; NULL when its
 * fields are not its kind's. `now_s` is the Date. */
char *ocd_email_render(const ocd_smtp_opts *o, const ocd_email_msg *m, int64_t now_s);

#endif /* OCD_EMAIL_SMTP_H */
