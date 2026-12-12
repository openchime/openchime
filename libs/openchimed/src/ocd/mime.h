/*
 * A received email, read (docs/details/EMAIL.md, "Inbound", ARCH-140): RFC 5322
 * headers, folded or not; RFC 2047 encoded words and RFC 2231 parameters; nested
 * multipart, to a depth and a number of parts; base64 and quoted-printable; and
 * the character sets in mime.charset.c, what is not one of them marked. What is
 * written by a stranger is read here and nowhere else, and nothing in it is
 * trusted: every length is checked against the message's own.
 */
#ifndef OCD_MIME_H
#define OCD_MIME_H

#include <stddef.h>
#include <stdint.h>

#define OCD_MIME_DEPTH  10      /* multiparts inside one another */
#define OCD_MIME_PARTS  200     /* in one message */

/* One attachment: its name as the sender gave it, made safe to show and to save
 * (no path, no control character, never empty), its type, and its bytes. */
typedef struct {
    char    *name, *type;
    uint8_t *data;
    size_t   len;
} ocd_mime_file;

typedef struct {
    char *subject;              /* "" for none */
    char *from_name, *from;     /* the sender's name ("" for none) and address ("" when it is none) */
    char *text;                 /* what was written, UTF-8, lines ending \n; "" for none */
    int   automatic;            /* sent by a program (RFC 3834) or to a list: never answered */
    ocd_mime_file *files;
    int   n_files;
} ocd_mail;

/* Read the message at `raw`. 0; OCD_MIME_BAD when it is none (no header, or out of
 * memory); OCD_MIME_OVER when it has more than `max_files` attachments. Freed with
 * ocd_mail_free, whatever was answered. */
enum { OCD_MIME_BAD = -1, OCD_MIME_OVER = -2 };
int  ocd_mime_parse(const char *raw, size_t len, int max_files, ocd_mail *out);
void ocd_mail_free(ocd_mail *m);

/* Header number `nth` (0 the topmost) of that name, unfolded and as it came, heap;
 * NULL when there is none. */
char *ocd_mime_header(const char *raw, size_t len, const char *name, int nth);
/* Address number `nth` in a header's value ("Ana <ana@example.com>, bo@..."), into
 * `out`: 1, or 0 past the last. */
int   ocd_mime_address(const char *value, int nth, char *out, size_t cap);

/* `n` bytes of `charset` as UTF-8, heap and NUL-ended; NULL out of memory. */
char *ocd_mime_to_utf8(const char *charset, const uint8_t *in, size_t n, size_t *out_len);

/* What a reply says without what it quotes: lines starting ">", and everything
 * from the line that introduces the quote ("On ... wrote:"). In place. */
void  ocd_mail_unquote(char *text);

#endif /* OCD_MIME_H */
