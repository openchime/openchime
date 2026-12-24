/*
 * The `smtp` provider (email.smtp.h): one message a connection, signed in and
 * handed over.
 */

#include "ocd/email.smtp.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <mbedtls/base64.h>

#include "ocs/clock.h"

/* --- the dialogue ------------------------------------------------------------------------------ */

struct ocd_smtp {
    ocd_smtp_opts o;
    char *host, *user, *password, *from, *origin, *workspace;
    char  sender[OCD_EMAIL_ADDRESS_MAX];       /* the address alone, for the envelope */
    uint8_t key[32];
};

static int sender_of(const char *from, char *out, size_t cap) {
    const char *lt = strrchr(from, '<'), *gt = lt ? strchr(lt, '>') : NULL;
    if (lt && gt) snprintf(out, cap, "%.*s", (int)(gt - lt - 1), lt + 1);
    else snprintf(out, cap, "%s", from);
    for (const char *p = from; *p; p++) if ((unsigned char)*p < 0x20) return 0;   /* a header is one line */
    return ocd_email_address_ok(out);
}

ocd_smtp *ocd_smtp_open(const ocd_smtp_opts *o) {
    ocd_smtp *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->o = *o;
    char **to[6] = { &s->host, &s->user, &s->password, &s->from, &s->origin, &s->workspace };
    const char *from[6] = { o->host, o->user, o->password, o->from, o->origin, o->workspace };
    int ok = 1;
    for (int i = 0; i < 6; i++) ok &= (*to[i] = strdup(from[i] ? from[i] : "")) != NULL;
    memcpy(s->key, o->key, sizeof s->key);
    if (!ok || !s->host[0] || !sender_of(s->from, s->sender, sizeof s->sender)) { ocd_smtp_close(s); return NULL; }
    s->o.host = s->host; s->o.user = s->user; s->o.password = s->password;
    s->o.from = s->from; s->o.origin = s->origin; s->o.workspace = s->workspace; s->o.key = s->key;
    if (!s->o.net) s->o.net = &ocd_mail_net_tcp;
    return s;
}

static void wipe(char *p) { for (volatile char *z = p; z && *z; z++) *z = 0; }

void ocd_smtp_close(ocd_smtp *s) {
    if (!s) return;
    wipe(s->password);
    free(s->host); free(s->user); free(s->password); free(s->from); free(s->origin); free(s->workspace);
    free(s);
}

typedef struct { const ocd_mail_net *net; void *conn; char buf[4096]; size_t n; char said[600]; } talk;

/* The server's answer: its code, its last line's text in `said`, and what it
 * offers (after EHLO) in `ext`; -1 when it said nothing that is one. */
static int answer(talk *t, char *ext, size_t cap) {
    size_t e = 0;
    if (ext && cap) ext[0] = '\0';
    for (int lines = 0; lines < 200; lines++) {
        char *nl;
        while (!(nl = memchr(t->buf, '\n', t->n))) {
            if (t->n == sizeof t->buf) return -1;
            long r = t->net->read(t->conn, t->buf + t->n, sizeof t->buf - t->n);
            if (r <= 0) return -1;
            t->n += (size_t)r;
        }
        size_t len = (size_t)(nl - t->buf);
        char line[1024];
        snprintf(line, sizeof line, "%.*s", (int)(len && t->buf[len - 1] == '\r' ? len - 1 : len), t->buf);
        memmove(t->buf, nl + 1, t->n - len - 1);
        t->n -= len + 1;
        int code = atoi(line);
        if (strlen(line) < 3 || code < 200 || code > 599 || (line[3] && line[3] != '-' && line[3] != ' ')) return -1;
        snprintf(t->said, sizeof t->said, "%.500s", line[3] ? line + 4 : "");
        if (ext && e + strlen(line) + 2 < cap) e += (size_t)snprintf(ext + e, cap - e, "\n%s", line[3] ? line + 4 : "");
        if (line[3] != '-') return code;
    }
    return -1;
}

static int say(talk *t, const char *fmt, ...) {
    char b[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b - 2, fmt, ap);
    va_end(ap);
    if (n < 0 || n >= (int)sizeof b - 2) return -1;
    memcpy(b + n, "\r\n", 2);
    int rc = t->net->write(t->conn, b, (size_t)n + 2);
    for (volatile char *z = b; z < b + sizeof b; z++) *z = 0;      /* a sign-in goes through here */
    return rc;
}

/* Does the EHLO answer offer `what`, with `arg` among its words (or any)? */
static int offers(const char *ext, const char *what, const char *arg) {
    for (const char *l = strchr(ext, '\n'); l; l = strchr(l + 1, '\n')) {
        size_t n = strlen(what);
        if (strncasecmp(l + 1, what, n) != 0 || (l[1 + n] && l[1 + n] != ' ' && l[1 + n] != '\n' && l[1 + n] != '=')) continue;
        if (!arg) return 1;
        const char *end = strchr(l + 1, '\n');
        size_t al = strlen(arg);
        for (const char *p = l + 1 + n; *p && p != end; p++)
            if ((p[-1] == ' ' || p[-1] == '=') && strncasecmp(p, arg, al) == 0 && (!p[al] || p[al] == ' ' || p[al] == '\n')) return 1;
    }
    return 0;
}

/* A refusal, in words the log can have: never the address, which a server's own may hold. */
static ocd_email_outcome refused(int code, const char *at, char *why, size_t cap) {
    if (code < 0) { snprintf(why, cap, "the mail server closed the connection at %s", at); return OCD_EMAIL_RETRY; }
    snprintf(why, cap, "the mail server answered %d at %s", code, at);
    return code >= 500 ? OCD_EMAIL_REFUSED : OCD_EMAIL_RETRY;
}

static int b64_line(talk *t, const char *cmd, const char *raw, size_t n) {
    unsigned char enc[6000];
    size_t el = 0;
    if (mbedtls_base64_encode(enc, sizeof enc, &el, (const unsigned char *)raw, n) != 0) return -1;
    int rc = say(t, "%s%.*s", cmd, (int)el, enc);
    for (volatile unsigned char *z = enc; z < enc + sizeof enc; z++) *z = 0;
    return rc;
}

/* Signed in: 0; or the outcome in `*o`, with why. */
static int sign_in(ocd_smtp *s, talk *t, const char *ext, ocd_email_outcome *o, char *why, size_t cap) {
    char raw[4600];
    int n, code;
    if (s->o.token) {
        char tok[4096], err[160] = "";
        if (s->o.token(s->o.token_ctx, tok, sizeof tok, err, sizeof err) != 0) {
            snprintf(why, cap, "the mail account's sign-in: %s", err);
            *o = OCD_EMAIL_RETRY;
            return -1;
        }
        n = snprintf(raw, sizeof raw, "user=%s\001auth=Bearer %s\001\001", s->user, tok);
        wipe(tok);
        if (n < 0 || n >= (int)sizeof raw) { snprintf(why, cap, "the token is too long"); *o = OCD_EMAIL_RETRY; return -1; }
        code = b64_line(t, "AUTH XOAUTH2 ", raw, (size_t)n) == 0 ? answer(t, NULL, 0) : -1;
        if (code == 334) code = say(t, "%s", "") == 0 ? answer(t, NULL, 0) : -1;    /* its reason; then the refusal */
    } else if (s->user[0]) {
        if (!offers(ext, "AUTH", "PLAIN")) { snprintf(why, cap, "the mail server takes no password (AUTH PLAIN)"); *o = OCD_EMAIL_RETRY; return -1; }
        n = snprintf(raw, sizeof raw, "%c%s%c%s", 0, s->user, 0, s->password);
        if (n < 0 || n >= (int)sizeof raw) { snprintf(why, cap, "the password is too long"); *o = OCD_EMAIL_RETRY; return -1; }
        code = b64_line(t, "AUTH PLAIN ", raw, (size_t)n) == 0 ? answer(t, NULL, 0) : -1;
    } else return 0;
    for (volatile char *z = raw; z < raw + sizeof raw; z++) *z = 0;
    if (code == 235) return 0;
    /* A wrong password is the operator's to put right, and the mail waits for it. */
    refused(code, "the sign-in", why, cap);
    *o = OCD_EMAIL_RETRY;
    return -1;
}

ocd_email_outcome ocd_smtp_send(void *ctx, const ocd_email_msg *m, char *why, size_t cap) {
    ocd_smtp *s = ctx;
    char *text = ocd_email_render(&s->o, m, (int64_t)(ocs_clock_wall_ms() / 1000));
    if (!text) { snprintf(why, cap, "its fields are not a %s's", m->kind); return OCD_EMAIL_REFUSED; }
    ocd_email_outcome o = OCD_EMAIL_RETRY;
    char err[160] = "", ext[4096];
    talk t;
    memset(&t, 0, sizeof t);
    t.net = s->o.net;
    t.conn = t.net->dial(t.net->ctx, s->host, s->o.port, s->o.tls == OCD_SMTP_TLS, err, sizeof err);
    if (!t.conn) { snprintf(why, cap, "%s", err); free(text); return OCD_EMAIL_RETRY; }
    int code = answer(&t, NULL, 0);
    if (code != 220) { o = refused(code, "its greeting", why, cap); goto out; }
    const char *me = strchr(s->sender, '@') + 1;
    for (int hello = 0; ; hello++) {
        if (say(&t, "EHLO %s", me) != 0 || (code = answer(&t, ext, sizeof ext)) != 250) { o = refused(code, "EHLO", why, cap); goto out; }
        if (s->o.tls != OCD_SMTP_STARTTLS || hello) break;
        /* Nothing is said, the sign-in least of all, until it is encrypted. */
        if (!offers(ext, "STARTTLS", NULL)) { snprintf(why, cap, "the mail server offers no STARTTLS"); goto out; }
        if (say(&t, "STARTTLS") != 0 || (code = answer(&t, NULL, 0)) != 220) { o = refused(code, "STARTTLS", why, cap); goto out; }
        /* Anything sent ahead of the handshake was not from inside it. */
        if (t.n) { snprintf(why, cap, "the mail server spoke before the handshake"); goto out; }
        if (t.net->starttls(t.conn, s->host, err, sizeof err) != 0) { snprintf(why, cap, "%s", err); goto out; }
    }
    if (sign_in(s, &t, ext, &o, why, cap) != 0) goto out;
    if (say(&t, "MAIL FROM:<%s>", s->sender) != 0 || (code = answer(&t, NULL, 0)) != 250) { o = refused(code, "MAIL FROM", why, cap); goto out; }
    if (say(&t, "RCPT TO:<%s>", m->recipient) != 0 || ((code = answer(&t, NULL, 0)) != 250 && code != 251)) { o = refused(code, "RCPT TO", why, cap); goto out; }
    if (say(&t, "DATA") != 0 || (code = answer(&t, NULL, 0)) != 354) { o = refused(code, "DATA", why, cap); goto out; }
    /* Lines as they are, one that starts with a dot given another. */
    for (const char *p = text; *p; ) {
        const char *nl = strstr(p, "\r\n");
        size_t n = nl ? (size_t)(nl - p) + 2 : strlen(p);
        if ((*p == '.' && t.net->write(t.conn, ".", 1) != 0) || t.net->write(t.conn, p, n) != 0) { o = refused(-1, "the message", why, cap); goto out; }
        p += n;
    }
    if (say(&t, ".") != 0 || (code = answer(&t, NULL, 0)) != 250) { o = refused(code, "the message", why, cap); goto out; }
    if (cap) why[0] = '\0';
    o = OCD_EMAIL_SENT;
    say(&t, "QUIT");
out:
    t.net->close(t.conn);
    free(text);
    return o;
}
