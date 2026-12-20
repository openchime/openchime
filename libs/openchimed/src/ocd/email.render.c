/*
 * The `smtp` provider's messages (docs/details/EMAIL.md §3): what central says
 * for `openchime`, said here in plain text. Names, counts and links to the
 * workspace's own address; never anything from a message (REQ-369).
 */

#include "ocd/email.smtp.h"
#include "oct/json.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <mbedtls/base64.h>
#include <mbedtls/md.h>

#include "oct/json.h"

/* --- links ------------------------------------------------------------------------------------ */

void ocd_email_link_sign(const uint8_t key[32], int what, const char *address, char out[48]) {
    unsigned char mac[32], enc[48];
    char said[OCD_EMAIL_ADDRESS_MAX + 24];
    size_t n = 0;
    snprintf(said, sizeof said, "openchime-mail|%c|%s", what, address);
    out[0] = '\0';
    if (mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, 32, (const unsigned char *)said, strlen(said), mac) != 0 ||
        mbedtls_base64_encode(enc, sizeof enc, &n, mac, sizeof mac) != 0) return;
    size_t k = 0;
    for (size_t i = 0; i < n && enc[i] != '='; i++) out[k++] = enc[i] == '+' ? '-' : enc[i] == '/' ? '_' : (char)enc[i];
    out[k] = '\0';
}

int ocd_email_link_ok(const uint8_t key[32], int what, const char *address, const char *sig) {
    char want[48];
    ocd_email_link_sign(key, what, address, want);
    size_t n = strlen(want);
    if (!n || !sig || strlen(sig) != n) return 0;
    unsigned char d = 0;
    for (size_t i = 0; i < n; i++) d |= (unsigned char)(want[i] ^ sig[i]);
    return d == 0;
}

/* --- reading the fields --------------------------------------------------------------------------- */

typedef struct { const char *s; jsmntok_t *t; int n; } doc;

/* The token after `i` and all that is in it. */
static int past(const doc *d, int i) {
    int end = d->t[i].end;
    for (i++; i < d->n && d->t[i].start < end; i++) {}
    return i;
}
/* Object `o`'s member `name`, or -1. */
static int at(const doc *d, int o, const char *name) {
    if (o < 0 || o >= d->n || d->t[o].type != JSMN_OBJECT) return -1;
    for (int i = o + 1, k = 0; k < d->t[o].size && i + 1 < d->n; k++) {
        size_t len = (size_t)(d->t[i].end - d->t[i].start);
        if (strlen(name) == len && memcmp(d->s + d->t[i].start, name, len) == 0) return i + 1;
        i = past(d, i + 1);
    }
    return -1;
}
/* String or number `i` as text, its escapes undone; "" for none. */
static const char *text(const doc *d, int i, char *out, size_t cap) {
    size_t k = 0;
    out[0] = '\0';
    if (i < 0 || (d->t[i].type != JSMN_STRING && d->t[i].type != JSMN_PRIMITIVE)) return out;
    for (int p = d->t[i].start; p < d->t[i].end && k + 1 < cap; p++) {
        if (d->s[p] == '\\' && p + 1 < d->t[i].end) p++;
        out[k++] = d->s[p];
    }
    out[k] = '\0';
    return out;
}
static long number(const doc *d, int i) { char b[24]; return strtol(text(d, i, b, sizeof b), NULL, 10); }

/* --- writing --------------------------------------------------------------------------------------- */

typedef struct { char *p; size_t n, cap; int bad; } out;
static void put(out *o, const char *s) {
    size_t n = strlen(s);
    if (o->bad) return;
    if (o->n + n + 1 > o->cap) {
        size_t cap = (o->n + n + 1) * 2;
        char *g = realloc(o->p, cap);
        if (!g) { o->bad = 1; return; }
        o->p = g;
        o->cap = cap;
    }
    memcpy(o->p + o->n, s, n + 1);
    o->n += n;
}
__attribute__((format(printf, 2, 3))) static void putf(out *o, const char *fmt, ...) {
    char b[4000];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    put(o, b);
}

/* A header's text: as it is when plain, else one or more encoded words (RFC
 * 2047), each whole characters and short enough for a line. */
static void put_header_text(out *o, const char *s) {
    int plain = 1;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) if (*p < 0x20 || *p > 0x7E) plain = 0;
    if (plain && strlen(s) < 70 && !strstr(s, "=?")) { put(o, s); return; }
    for (int first = 1; *s; first = 0) {
        size_t n = strlen(s) < 42 ? strlen(s) : 42;
        while (n && n < strlen(s) && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
        unsigned char enc[80];
        size_t el = 0;
        if (!n || mbedtls_base64_encode(enc, sizeof enc, &el, (const unsigned char *)s, n) != 0) return;
        putf(o, "%s=?UTF-8?B?%.*s?=", first ? "" : "\r\n ", (int)el, enc);
        s += n;
    }
}

/* "ana", "ana and bo", "ana, bo and 3 others". */
static void names(const doc *d, int arr, char *o, size_t cap) {
    int n = arr >= 0 && d->t[arr].type == JSMN_ARRAY ? d->t[arr].size : 0;
    size_t at_ = 0;
    o[0] = '\0';
    for (int i = arr + 1, k = 0; k < n && k < 3 && at_ < cap; k++, i = past(d, i)) {
        char nm[700];
        if (k == 2 && n > 3) { snprintf(o + at_, cap - at_, " and %d others", n - 2); return; }
        at_ += (size_t)snprintf(o + at_, cap - at_, "%s%s", !k ? "" : k == n - 1 ? " and " : ", ", text(d, i, nm, sizeof nm));
    }
}

/* A conversation as it is called: "#ops", "bo", "bo and cy". */
static void conv_name(const doc *d, int conv, char *o, size_t cap) {
    char k[16], nm[700];
    if (strcmp(text(d, at(d, conv, "kind"), k, sizeof k), "dm") == 0) names(d, at(d, conv, "names"), o, cap);
    else snprintf(o, cap, "#%s", text(d, at(d, conv, "name"), nm, sizeof nm));
}
static int is_dm(const doc *d, int conv) { char k[16]; return strcmp(text(d, at(d, conv, "kind"), k, sizeof k), "dm") == 0; }

/* A link to the destination in `o`, on the workspace's own address. */
static void put_link(out *o, const ocd_smtp_opts *s, const doc *d, int dest) {
    char c[32], m[32];
    putf(o, "%s/app/?open=openchime:///c/%s/m/%s", s->origin, text(d, at(d, dest, "conversationId"), c, sizeof c), text(d, at(d, dest, "messageId"), m, sizeof m));
}

/* `what`'s link for `to`, its address percent-encoded where it must be. */
static void put_ask(out *o, const ocd_smtp_opts *s, int what, const char *to) {
    char sig[48], e[3 * OCD_EMAIL_ADDRESS_MAX];
    size_t n = 0;
    ocd_email_link_sign(s->key, what, to, sig);
    for (const unsigned char *p = (const unsigned char *)to; *p && n + 4 < sizeof e; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr("-._~@", *p)) e[n++] = (char)*p;
        else n += (size_t)snprintf(e + n, sizeof e - n, "%%%02X", *p);
    }
    e[n] = '\0';
    putf(o, "%s/mail/%s?a=%s&s=%s", s->origin, what == OCD_EMAIL_LINK_CONFIRM ? "confirm" : "stop", e, sig);
}

char *ocd_email_render(const ocd_smtp_opts *s, const ocd_email_msg *m, int64_t now_s) {
    doc d = { NULL, NULL, 0 };
    size_t fl = strlen(m->fields);
    char *json = malloc(fl + 3);
    out sub = { 0 }, body = { 0 }, all = { 0 };
    if (!json) return NULL;
    snprintf(json, fl + 3, "{%s}", m->fields);
    jsmn_parser ps;
    jsmn_init(&ps);
    int n = jsmn_parse(&ps, json, fl + 2, NULL, 0);
    if (n > 0 && (d.t = calloc((size_t)n, sizeof *d.t))) { jsmn_init(&ps); d.n = jsmn_parse(&ps, json, fl + 2, d.t, (unsigned)n); if (oct_json_well_formed(d.t, d.n) != 0) d.n = 0; }
    d.s = json;
    const char *ws = s->workspace[0] ? s->workspace : "your OpenChime workspace";
    char a[1600], b[1600];
    int stop = 0;
    if (d.n < 1) body.bad = 1;
    else if (strcmp(m->kind, OCD_EMAIL_MENTION) == 0) {
        int conv = at(&d, 0, "conversation"), dm = is_dm(&d, conv);
        long c = number(&d, at(&d, 0, "count"));
        names(&d, at(&d, 0, "from"), a, sizeof a);
        conv_name(&d, conv, b, sizeof b);
        if (conv < 0 || c < 1 || !a[0]) body.bad = 1;
        if (dm) putf(&sub, "%s sent you %s in %s", a, c == 1 ? "a message" : "messages", ws);
        else    putf(&sub, "%s mentioned you in %s", a, b);
        if (dm) putf(&body, "%s sent you %ld unread message%s in %s.\r\n\r\n", a, c, c == 1 ? "" : "s", ws);
        else    putf(&body, "%s mentioned you in %s in %s: %ld unread.\r\n\r\n", a, b, ws, c);
        put(&body, "Open it:\r\n");
        put_link(&body, s, &d, at(&d, 0, "destination"));
        put(&body, "\r\n");
        stop = 1;
    } else if (strcmp(m->kind, OCD_EMAIL_DIGEST) == 0) {
        int cs = at(&d, 0, "conversations"), st = at(&d, 0, "starred");
        if (cs < 0 || st < 0 || d.t[cs].size + d.t[st].size == 0) body.bad = 1;
        putf(&sub, "What you have unread in %s", ws);
        if (cs >= 0 && d.t[cs].size) put(&body, "Mentions and direct messages\r\n\r\n");
        for (int i = cs + 1, k = 0; cs >= 0 && k < d.t[cs].size; k++, i = past(&d, i)) {
            long c = number(&d, at(&d, i, "count"));
            names(&d, at(&d, i, "from"), a, sizeof a);
            conv_name(&d, at(&d, i, "conversation"), b, sizeof b);
            if (is_dm(&d, at(&d, i, "conversation"))) putf(&body, "%s: %ld unread\r\n", b, c);
            else putf(&body, "%s: %ld from %s\r\n", b, c, a);
            put_link(&body, s, &d, at(&d, i, "destination"));
            put(&body, "\r\n\r\n");
        }
        if (st >= 0 && d.t[st].size) put(&body, "Channels you starred\r\n\r\n");
        for (int i = st + 1, k = 0; st >= 0 && k < d.t[st].size; k++, i = past(&d, i)) {
            putf(&body, "#%s: %ld unread\r\n", text(&d, at(&d, i, "name"), a, sizeof a), number(&d, at(&d, i, "count")));
            put_link(&body, s, &d, at(&d, i, "destination"));
            put(&body, "\r\n\r\n");
        }
        stop = 1;
    } else if (strcmp(m->kind, OCD_EMAIL_EXTERNAL) == 0) {
        int t = at(&d, 0, "text");
        char *said = t >= 0 ? malloc((size_t)(d.t[t].end - d.t[t].start) + 1) : NULL;
        if (!said) body.bad = 1;
        else {
            long n = oct_json_unescape(d.s + d.t[t].start, (size_t)(d.t[t].end - d.t[t].start), said, (size_t)(d.t[t].end - d.t[t].start) + 1);
            said[n > 0 ? n : 0] = '\0';
            for (char *p = said, *nl; p; p = nl ? nl + 1 : NULL) {
                if ((nl = strchr(p, '\n'))) *nl = '\0';
                put(&body, p);
                put(&body, "\r\n");
            }
            free(said);
        }
        putf(&sub, "%s at %s", text(&d, at(&d, 0, "from"), a, sizeof a), ws);
        putf(&body, "\r\n-- \r\n%s wrote to you from %s. Answer this email to reply.\r\nTo get no more:\r\n", a, ws);
        put_ask(&body, s, OCD_EMAIL_LINK_STOP, m->recipient);
        put(&body, "\r\n");
    } else if (strcmp(m->kind, OCD_EMAIL_SIGNIN) == 0) {
        char when[64] = "";
        time_t t = (time_t)number(&d, at(&d, 0, "at"));
        struct tm g;
        if (gmtime_r(&t, &g)) strftime(when, sizeof when, "%d %B %Y at %H:%M UTC", &g);
        if (at(&d, 0, "device") < 0) body.bad = 1;
        putf(&sub, "New sign-in to %s", ws);
        putf(&body, "Your account in %s was signed in on a device it has not used lately.\r\n\r\nDevice: %s\r\n", ws, text(&d, at(&d, 0, "device"), a, sizeof a));
        putf(&body, "When: %s\r\nFrom: %s\r\n\r\n", when, text(&d, at(&d, 0, "address"), a, sizeof a));
        putf(&body, "If this was you, there is nothing to do. If it was not, change your password and sign the device out:\r\n%s/account/security\r\n", s->origin);
    } else if (strcmp(m->kind, OCD_EMAIL_CONFIRM) == 0) {
        putf(&sub, "Email from %s", ws);
        putf(&body, "%s would like to email you when somebody mentions or messages you there and you have not read it, or a digest, "
                    "as your settings there say.\r\n\r\nTo agree:\r\n", ws);
        put_ask(&body, s, OCD_EMAIL_LINK_CONFIRM, m->recipient);
        put(&body, "\r\n\r\nIf you do nothing, nothing more is sent.\r\n");
    } else if (strcmp(m->kind, OCD_EMAIL_INVITE) == 0) {
        char when[64] = "";
        time_t t = (time_t)number(&d, at(&d, 0, "expiresAt"));
        struct tm g;
        if (gmtime_r(&t, &g)) strftime(when, sizeof when, "%d %B %Y", &g);
        putf(&sub, "You are invited to %s", ws);
        putf(&body, "You have been invited to join %s, a workspace on OpenChime.\r\n\r\nSign in with this address at:\r\n%s/app/\r\n\r\n", ws, s->origin);
        putf(&body, "The invitation ends on %s. If you were not expecting it, ignore it.\r\n", when);
    } else body.bad = 1;
    if (stop) { put(&body, "\r\n--\r\nTo stop these, open your notification settings, or:\r\n"); put_ask(&body, s, OCD_EMAIL_LINK_STOP, m->recipient); put(&body, "\r\n"); }

    if (!body.bad && !sub.bad) {
        char date[64];
        time_t t = (time_t)now_s;
        struct tm g;
        static const char *const DAY[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
        static const char *const MON[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
        memset(&g, 0, sizeof g);
        gmtime_r(&t, &g);
        snprintf(date, sizeof date, "%s, %02d %s %04d %02d:%02d:%02d +0000", DAY[g.tm_wday], g.tm_mday, MON[g.tm_mon], g.tm_year + 1900, g.tm_hour, g.tm_min, g.tm_sec);
        const char *lt = strrchr(s->from, '<'), *dom = strrchr(s->from, '@');
        put(&all, "From: ");
        if (lt && lt != s->from) {
            char nm[256];
            size_t k = (size_t)(lt - s->from);
            while (k && s->from[k - 1] == ' ') k--;
            snprintf(nm, sizeof nm, "%.*s", (int)k, s->from);
            put_header_text(&all, nm);
            putf(&all, " %s", lt);
        } else put(&all, s->from);
        putf(&all, "\r\nTo: %s\r\nSubject: ", m->recipient);
        put_header_text(&all, sub.p);
        putf(&all, "\r\nDate: %s\r\nMessage-ID: <%s@%.*s>\r\n", date, m->id, (int)strcspn(dom ? dom + 1 : "openchime", "> "), dom ? dom + 1 : "openchime");
        if (strcmp(m->kind, OCD_EMAIL_EXTERNAL) == 0 && text(&d, at(&d, 0, "replyTo"), a, sizeof a)[0]) putf(&all, "Reply-To: %s\r\n", a);
        if (stop) {        /* RFC 8058: the reader's own unsubscribe, one press */
            put(&all, "List-Unsubscribe: <");
            put_ask(&all, s, OCD_EMAIL_LINK_STOP, m->recipient);
            put(&all, ">\r\nList-Unsubscribe-Post: List-Unsubscribe=One-Click\r\n");
        }
        put(&all, "Auto-Submitted: auto-generated\r\nMIME-Version: 1.0\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Transfer-Encoding: 8bit\r\n\r\n");
        put(&all, body.p);
    } else all.bad = 1;
    free(sub.p); free(body.p); free(json); free(d.t);
    if (all.bad) { free(all.p); return NULL; }
    return all.p;
}
