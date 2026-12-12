/*
 * An email as the daemon writes it down (docs/details/EMAIL.md §5): its kind,
 * and its fields as JSON -- what the writer puts in the outbox and the outbox's
 * worker (email.h) hands a provider.
 */
#ifndef OCD_EMAILMSG_H
#define OCD_EMAILMSG_H

#include <stddef.h>
#include <stdint.h>

/* What a message is, as the outbox and central's contract name it. */
#define OCD_EMAIL_INVITE  "invite"         /* an invitation bound to an address (ARCH-85) */
#define OCD_EMAIL_MENTION "mention"        /* unread after the person's delay (REQ-365) */
#define OCD_EMAIL_DIGEST  "digest"         /* REQ-366 */
#define OCD_EMAIL_SIGNIN  "new_signin"     /* signed in on a new device (REQ-408) */
#define OCD_EMAIL_EXTERNAL "external_message" /* a message of a conversation outside (REQ-414): the one kind with text */
#define OCD_EMAIL_CONFIRM "confirm"        /* `smtp` alone: asks an address to agree (REQ-370) */

#define OCD_EMAIL_ADDRESS_MAX 255          /* with its NUL; an address is at most 254 bytes */

/* One message, as a provider is given it. */
typedef struct {
    const char *kind;
    const char *id;            /* 32 lowercase hex: the same on every try */
    const char *recipient;
    const char *fields;        /* the kind's fields, the members of one JSON object, without its braces */
} ocd_email_msg;

#define OCD_EMAIL_KEEP_MS        604800000ull  /* a finished row is kept a week */

/* What a link in a mail asks, sent with the smtp provider: an address to agree
 * to mail, or to stop it. */
enum { OCD_EMAIL_LINK_CONFIRM = 'c', OCD_EMAIL_LINK_STOP = 'u' };

/* --- building fields --------------------------------------------------------------- */

/* A growing JSON text. `bad` once memory ran out. */
typedef struct { char *p; size_t n, cap; int bad; } ocd_email_buf;
void ocd_email_put(ocd_email_buf *b, const char *raw);
/* `s` as a JSON string. As a name it is one line of at most 200 characters with
 * no control character, which is what central takes. */
void ocd_email_put_name(ocd_email_buf *b, const char *s);
void ocd_email_put_text(ocd_email_buf *b, const char *s);    /* as a JSON string, whole, its lines kept */
void ocd_email_put_num(ocd_email_buf *b, uint64_t v);

/* An address mail can be sent to: one plain mailbox, no spaces or controls. */
int ocd_email_address_ok(const char *s);

#endif /* OCD_EMAILMSG_H */
