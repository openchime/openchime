/*
 * The mailbox the daemon watches for mail (imap.h).
 */

#include "ocd/imap.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <mbedtls/base64.h>

#include "ocs/clock.h"

#define LINE_MAX_  65536u                             /* an answer's lines, its literals aside */
#define BUF_MAX_   (OCD_IMAP_MSG_MAX + 2 * LINE_MAX_)
#define UIDS       256                                /* messages looked at in one round */

/* --- the answers --------------------------------------------------------------------------- */

long ocd_imap_parse(const char *b, size_t n, ocd_imap_resp *r) {
    size_t at = 0, said = 0;
    memset(r, 0, sizeof *r);
    for (;;) {
        const char *nl = memchr(b + at, '\n', n - at);
        if (!nl) return n - at > LINE_MAX_ ? -1 : 0;
        size_t end = (size_t)(nl - b), e = end;
        if (e > at && b[e - 1] == '\r') e--;
        if ((said += end - at) > LINE_MAX_) return -1;
        if (!r->line) { r->line = b; r->line_len = e; }
        /* "{123}" at a line's end: that many bytes, then more of the same answer. */
        if (e == at || b[e - 1] != '}') return (long)(end + 1);
        size_t k = e - 1;
        while (k > at && isdigit((unsigned char)b[k - 1])) k--;
        if (k == e - 1 || k == at || b[k - 1] != '{' || e - 1 - k > 9) return (long)(end + 1);
        size_t len = 0;
        for (size_t i = k; i < e - 1; i++) len = len * 10 + (size_t)(b[i] - '0');
        if (len > OCD_IMAP_MSG_MAX) return -1;
        if (n - end - 1 < len) return 0;
        if (!r->lit) { r->lit = b + end + 1; r->lit_len = len; }
        at = end + 1 + len;
    }
}

/* --- the dialogue ------------------------------------------------------------------------------ */

typedef struct {
    const ocd_imap_opts *o;
    const ocd_mail_net  *net;
    void   *conn;
    char   *b;
    size_t  n, cap, gone;      /* held; room; of them, the answer last given */
    int     tag, idle, move, uidplus, plain;
    int   (*stopping)(void *);
    void   *ctx;
    char   *err;
    size_t  errcap;
} talk;

static int why(talk *t, const char *s) { if (!t->err[0]) snprintf(t->err, t->errcap, "%s", s); return -1; }

static int say(talk *t, const char *fmt, ...) {
    char b[8192];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b - 2, fmt, ap);
    va_end(ap);
    if (n < 0 || n >= (int)sizeof b - 2) return why(t, "a command is too long");
    memcpy(b + n, "\r\n", 2);
    int rc = t->net->write(t->conn, b, (size_t)n + 2);
    for (volatile char *z = b; z < b + sizeof b; z++) *z = 0;     /* a sign-in goes through here */
    return rc == 0 ? 0 : why(t, "the mail server closed the connection");
}

/* The next answer, kept until the one after. 1; or 0 when none came within `ms`
 * (which is <0 to wait as long as the connection does); -1 with why. */
static int next(talk *t, ocd_imap_resp *r, int ms) {
    if (t->gone) { memmove(t->b, t->b + t->gone, t->n - t->gone); t->n -= t->gone; t->gone = 0; }
    for (;;) {
        long k = t->n ? ocd_imap_parse(t->b, t->n, r) : 0;
        if (k < 0) return why(t, "the mail server's answer is not IMAP, or too long");
        if (k) { t->gone = (size_t)k; return 1; }
        if (ms >= 0) {
            int w = t->net->wait(t->conn, ms);
            if (w <= 0) return w < 0 ? why(t, "the mail server closed the connection") : 0;
        }
        if (t->cap - t->n < 4096) {
            size_t cap = t->cap ? t->cap * 2 : 16384;
            char *g = cap <= 2 * (size_t)BUF_MAX_ ? realloc(t->b, cap) : NULL;
            if (!g) return why(t, "out of memory");
            t->b = g;
            t->cap = cap;
        }
        long got = t->net->read(t->conn, t->b + t->n, t->cap - t->n);
        if (got <= 0) return why(t, "the mail server closed the connection");
        t->n += (size_t)got;
    }
}

static int begins(const ocd_imap_resp *r, const char *s) { size_t n = strlen(s); return r->line_len >= n && strncasecmp(r->line, s, n) == 0; }
/* Is `w` one of the words of the answer's line? */
static int has(const ocd_imap_resp *r, const char *w) {
    size_t n = strlen(w);
    for (size_t i = 0; i + n <= r->line_len; i++)
        if ((!i || strchr(" [", r->line[i - 1])) && strncasecmp(r->line + i, w, n) == 0 && (i + n == r->line_len || strchr(" ]", r->line[i + n]))) return 1;
    return 0;
}
static void offers(talk *t, const ocd_imap_resp *r) {
    if (!has(r, "CAPABILITY")) return;
    t->idle = has(r, "IDLE"); t->move = has(r, "MOVE"); t->uidplus = has(r, "UIDPLUS");
    t->plain = !has(r, "LOGINDISABLED");
}

/* A command, to its end: 0 for OK, 1 for NO or BAD, -1 gone. `each` sees every answer
 * before it. A continuation asked for is given `more`, or an empty line. */
static int command(talk *t, int (*each)(talk *, const ocd_imap_resp *, void *), void *arg, const char *more, const char *cmd) {
    char tag[16];
    ocd_imap_resp r;
    snprintf(tag, sizeof tag, "A%d ", ++t->tag);
    if (say(t, "%s%s", tag, cmd) != 0) return -1;
    for (;;) {
        if (next(t, &r, -1) != 1) return -1;
        if (begins(&r, tag)) {
            offers(t, &r);
            return strncasecmp(r.line + strlen(tag), "OK", 2) == 0 ? 0 : 1;
        }
        if (r.line[0] == '+') { if (say(t, "%s", more ? more : "") != 0) return -1; more = NULL; continue; }
        if (begins(&r, "* BYE")) return why(t, "the mail server ended the session");
        offers(t, &r);
        if (each && each(t, &r, arg) != 0) return -1;
    }
}

/* `s` as a quoted string, into `out`: 0, or -1 when it cannot be one. */
static int quoted(const char *s, char *out, size_t cap) {
    size_t o = 0;
    if (cap < 3) return -1;
    out[o++] = '"';
    for (; *s; s++) {
        if ((unsigned char)*s < 0x20 || o + 4 > cap) return -1;
        if (*s == '"' || *s == '\\') out[o++] = '\\';
        out[o++] = *s;
    }
    out[o++] = '"';
    out[o] = '\0';
    return 0;
}

static void wipe(void *p, size_t n) { for (volatile char *z = p; n--; z++) *z = 0; }

static int sign_in(talk *t) {
    char cmd[8000], a[600], b[600];
    int rc;
    if (t->o->token) {
        char tok[4096], raw[4600], why_[160] = "", enc[6200];
        size_t n = 0;
        if (t->o->token(t->o->token_ctx, tok, sizeof tok, why_, sizeof why_) != 0) { snprintf(t->err, t->errcap, "the mail account's sign-in: %s", why_); return -1; }
        int k = snprintf(raw, sizeof raw, "user=%s\001auth=Bearer %s\001\001", t->o->user, tok);
        rc = k < 0 || k >= (int)sizeof raw || mbedtls_base64_encode((unsigned char *)enc, sizeof enc, &n, (const unsigned char *)raw, (size_t)k) != 0 ? -1 : 0;
        enc[rc ? 0 : n] = '\0';
        wipe(tok, sizeof tok); wipe(raw, sizeof raw);
        if (rc) return why(t, "the token is too long");
        rc = command(t, NULL, NULL, enc, "AUTHENTICATE XOAUTH2");      /* a refusal's own continuation is answered empty */
        wipe(enc, sizeof enc);
    } else {
        if (!t->plain) return why(t, "the mail server takes no password");
        if (quoted(t->o->user, a, sizeof a) != 0 || quoted(t->o->password, b, sizeof b) != 0) return why(t, "the user or password cannot be sent");
        snprintf(cmd, sizeof cmd, "LOGIN %s %s", a, b);
        rc = command(t, NULL, NULL, NULL, cmd);
        wipe(cmd, sizeof cmd); wipe(b, sizeof b);
    }
    if (rc > 0) return why(t, "the mail server refused the sign-in");
    return rc;
}

typedef struct { uint32_t uid[UIDS]; int n; } found;
static int on_search(talk *t, const ocd_imap_resp *r, void *arg) {
    found *f = arg;
    (void)t;
    if (!begins(r, "* SEARCH")) return 0;
    for (size_t i = 8; i < r->line_len && f->n < UIDS; ) {
        while (i < r->line_len && !isdigit((unsigned char)r->line[i])) i++;
        uint64_t v = 0;
        size_t s = i;
        for (; i < r->line_len && isdigit((unsigned char)r->line[i]) && v < 1ull << 33; i++) v = v * 10 + (uint64_t)(r->line[i] - '0');
        if (i > s && v && v <= 0xFFFFFFFFull) f->uid[f->n++] = (uint32_t)v;
        while (i < r->line_len && isdigit((unsigned char)r->line[i])) i++;
    }
    return 0;
}
static int on_size(talk *t, const ocd_imap_resp *r, void *arg) {
    (void)t;
    if (!has(r, "FETCH")) return 0;
    for (size_t i = 0; i + 12 < r->line_len; i++)
        if (strncasecmp(r->line + i, "RFC822.SIZE ", 12) == 0) {
            uint64_t v = 0;
            for (i += 12; i < r->line_len && isdigit((unsigned char)r->line[i]) && v < 1ull << 40; i++) v = v * 10 + (uint64_t)(r->line[i] - '0');
            *(uint64_t *)arg = v;
            break;
        }
    return 0;
}
typedef struct { ocd_imap_take take; void *ctx; int got, handled; } taking;
static int on_body(talk *t, const ocd_imap_resp *r, void *arg) {
    taking *k = arg;
    (void)t;
    if (!k->got && r->lit && has(r, "FETCH")) { k->got = 1; k->handled = k->take(k->ctx, r->lit, r->lit_len); }
    return 0;
}

/* Message `uid` out of the folder: 0, or -1 gone. A server that will not is an error,
 * or the same mail would be posted again and again. */
static int put_away(talk *t, uint32_t uid) {
    char cmd[900], q[600];
    int rc;
    if (t->o->done && t->o->done[0]) {
        if (quoted(t->o->done, q, sizeof q) != 0) return why(t, "the folder for handled mail has no such name");
        snprintf(cmd, sizeof cmd, t->move ? "UID MOVE %u %s" : "UID COPY %u %s", uid, q);
        rc = command(t, NULL, NULL, NULL, cmd);
        if (rc > 0) return why(t, "the mail server would not move a message to the folder for handled mail");
        if (rc || t->move) return rc;
    }
    snprintf(cmd, sizeof cmd, "UID STORE %u +FLAGS.SILENT (\\Deleted)", uid);
    if ((rc = command(t, NULL, NULL, NULL, cmd)) == 0) {
        if (t->uidplus) snprintf(cmd, sizeof cmd, "UID EXPUNGE %u", uid);
        else snprintf(cmd, sizeof cmd, "EXPUNGE");
        rc = command(t, NULL, NULL, NULL, cmd);
    }
    return rc > 0 ? why(t, "the mail server would not delete a message") : rc;
}

/* Every message in the folder handed over: 0, or -1 gone. */
static int round_(talk *t, ocd_imap_take take) {
    uint32_t after = 0;
    for (;;) {
        found f = { .n = 0 };
        char cmd[100];
        snprintf(cmd, sizeof cmd, "UID SEARCH UNDELETED UID %u:*", after + 1);
        int rc = command(t, on_search, &f, NULL, cmd);
        if (rc) return rc < 0 ? -1 : why(t, "the mail server would not list the folder");
        int went = 0;
        for (int i = 0; i < f.n && !t->stopping(t->ctx); i++) {
            if (f.uid[i] <= after) continue;                     /* "n:*" always answers the last one */
            uint64_t size = 0;
            taking k = { take, t->ctx, 0, 0 };
            snprintf(cmd, sizeof cmd, "UID FETCH %u (RFC822.SIZE)", f.uid[i]);
            if (command(t, on_size, &size, NULL, cmd) < 0) return -1;
            if (size > OCD_IMAP_MSG_MAX) k.handled = take(t->ctx, NULL, (size_t)size);
            else {
                snprintf(cmd, sizeof cmd, "UID FETCH %u (BODY.PEEK[])", f.uid[i]);
                if (command(t, on_body, &k, NULL, cmd) < 0) return -1;
            }
            if (k.handled && put_away(t, f.uid[i]) != 0) return -1;
            after = f.uid[i];
            went = 1;
        }
        if (!went || f.n < UIDS || t->stopping(t->ctx)) return 0;
    }
}

/* Until something may have come: 0, or -1 gone. */
static int wait_mail(talk *t) {
    uint64_t until = ocs_clock_mono_ms() + (t->idle ? OCD_IMAP_IDLE_MS : OCD_IMAP_POLL_MS);
    char tag[16];
    ocd_imap_resp r;
    int came = 0;
    if (!t->idle) {
        while (!t->stopping(t->ctx) && ocs_clock_mono_ms() < until) if (t->net->wait(t->conn, 1000) != 0) { if (next(t, &r, 0) < 0) return -1; }
        return 0;
    }
    snprintf(tag, sizeof tag, "A%d ", ++t->tag);
    if (say(t, "%sIDLE", tag) != 0) return -1;
    while (!came && !t->stopping(t->ctx) && ocs_clock_mono_ms() < until) {
        int n = next(t, &r, 1000);
        if (n < 0) return -1;
        if (n && begins(&r, tag)) { t->idle = 0; return 0; }          /* offered, and refused: polled from now on */
        if (n && begins(&r, "* BYE")) return why(t, "the mail server ended the session");
        came = n && r.line[0] == '*' && has(&r, "EXISTS");
    }
    if (say(t, "DONE") != 0) return -1;
    while (next(t, &r, -1) == 1) if (begins(&r, tag)) return 0;
    return -1;
}

int ocd_imap_watch(const ocd_imap_opts *o, ocd_imap_take take, int (*stopping)(void *ctx), void *ctx, int *was_ready, char *err, size_t cap) {
    talk t = { .o = o, .net = o->net ? o->net : &ocd_mail_net_tcp, .stopping = stopping, .ctx = ctx, .err = err, .errcap = cap };
    ocd_imap_resp r;
    char cmd[700], q[600];
    int rc = -1;
    err[0] = '\0';
    t.conn = t.net->dial(t.net->ctx, o->host, o->port, !o->starttls, err, cap);
    if (!t.conn) return -1;
    if (next(&t, &r, -1) != 1) goto out;
    if (!begins(&r, "* OK")) { why(&t, "the mail server's greeting was not OK"); goto out; }
    if (o->starttls) {
        /* Nothing more is said, the sign-in least of all, until it is encrypted. */
        int s = command(&t, NULL, NULL, NULL, "STARTTLS");
        if (s) { if (s > 0) why(&t, "the mail server offers no STARTTLS"); goto out; }
        if (t.n != t.gone) { why(&t, "the mail server spoke before the handshake"); goto out; }
        t.n = t.gone = 0;
        if (t.net->starttls(t.conn, o->host, err, cap) != 0) goto out;
    }
    t.idle = t.move = t.uidplus = 0;
    t.plain = 1;
    if (command(&t, NULL, NULL, NULL, "CAPABILITY") < 0 || sign_in(&t) != 0 || command(&t, NULL, NULL, NULL, "CAPABILITY") < 0) goto out;
    if (quoted(o->folder && o->folder[0] ? o->folder : "INBOX", q, sizeof q) != 0) { why(&t, "the folder has no such name"); goto out; }
    snprintf(cmd, sizeof cmd, "SELECT %s", q);
    int s = command(&t, NULL, NULL, NULL, cmd);
    if (s) { if (s > 0) why(&t, "the mail server has no such folder"); goto out; }
    while (!stopping(ctx)) {
        if (round_(&t, take) != 0) goto out;
        if (was_ready) *was_ready = 1;
        if (!stopping(ctx) && wait_mail(&t) != 0) goto out;
    }
    command(&t, NULL, NULL, NULL, "LOGOUT");
    err[0] = '\0';
    rc = 0;
out:
    t.net->close(t.conn);
    free(t.b);
    return rc;
}
