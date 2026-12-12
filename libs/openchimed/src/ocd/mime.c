/*
 * A received email, read (mime.h).
 */

#include "ocd/mime.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "oct/html.h"

typedef struct { const char *p; size_t n; } span;

/* --- headers ------------------------------------------------------------------------------- */

/* The header block of `m`, and the body after its blank line. */
static void split(span m, span *head, span *body) {
    size_t at = 0;
    while (at < m.n) {
        const char *nl = memchr(m.p + at, '\n', m.n - at);
        size_t end = nl ? (size_t)(nl - m.p) : m.n, len = end - at;
        if (len && m.p[end - 1] == '\r') len--;
        if (!len) {
            *head = (span){ m.p, at };
            *body = nl ? (span){ nl + 1, m.n - end - 1 } : (span){ m.p + m.n, 0 };
            return;
        }
        at = nl ? end + 1 : m.n;
    }
    *head = m;
    *body = (span){ m.p + m.n, 0 };
}

/* Header `nth` called `name` in `head`, unfolded, heap. */
static char *header(span head, const char *name, int nth) {
    size_t at = 0, nl_ = strlen(name);
    while (at < head.n) {
        /* One field: its line, and each after it that starts with a space. */
        size_t end = at;
        for (;;) {
            const char *nl = memchr(head.p + end, '\n', head.n - end);
            end = nl ? (size_t)(nl - head.p) + 1 : head.n;
            if (end >= head.n || (head.p[end] != ' ' && head.p[end] != '\t')) break;
        }
        size_t c = at + nl_;
        if (end - at > nl_ && strncasecmp(head.p + at, name, nl_) == 0) {
            while (c < end && (head.p[c] == ' ' || head.p[c] == '\t')) c++;
            if (c < end && head.p[c] == ':' && nth-- == 0) {
                char *out = malloc(end - c + 1);
                size_t o = 0;
                if (!out) return NULL;
                for (c++; c < end; c++) if (head.p[c] != '\r' && head.p[c] != '\n' && head.p[c] != '\0') out[o++] = head.p[c] == '\t' ? ' ' : head.p[c];
                while (o && out[o - 1] == ' ') o--;
                out[o] = '\0';
                size_t s = strspn(out, " ");
                memmove(out, out + s, o - s + 1);
                return out;
            }
        }
        at = end;
    }
    return NULL;
}

char *ocd_mime_header(const char *raw, size_t len, const char *name, int nth) {
    span head, body;
    split((span){ raw, len }, &head, &body);
    return header(head, name, nth);
}

/* --- the two encodings ------------------------------------------------------------------------ */

static int b64v(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    return c == '+' || c == '-' ? 62 : c == '/' || c == '_' ? 63 : -1;
}
/* What is not of the alphabet is passed over, as RFC 2045 has it. */
static size_t from_b64(const char *in, size_t n, uint8_t *out) {
    uint32_t v = 0;
    int bits = 0;
    size_t o = 0;
    for (size_t i = 0; i < n && in[i] != '='; i++) {
        int d = b64v((unsigned char)in[i]);
        if (d < 0) continue;
        v = v << 6 | (uint32_t)d;
        if ((bits += 6) >= 8) { bits -= 8; out[o++] = (uint8_t)(v >> bits); v &= (1u << bits) - 1; }
    }
    return o;
}
static int hex(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }
/* `word`: an encoded word's Q, where "_" is a space; else a body's, where "=" at a
 * line's end joins it to the next and a line's own trailing spaces are dropped. */
static size_t from_qp(const char *in, size_t n, uint8_t *out, int word) {
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        if (in[i] == '=' && i + 2 < n && hex(in[i + 1]) >= 0 && hex(in[i + 2]) >= 0) {
            out[o++] = (uint8_t)(hex(in[i + 1]) << 4 | hex(in[i + 2]));
            i += 2;
        } else if (in[i] == '=' && !word) {
            size_t k = i + 1;
            while (k < n && (in[k] == ' ' || in[k] == '\t' || in[k] == '\r')) k++;
            if (k < n && in[k] == '\n') i = k;
            else if (k >= n) i = n;
            else out[o++] = '=';
        } else if (in[i] == '\n' && !word) {
            while (o && (out[o - 1] == ' ' || out[o - 1] == '\t' || out[o - 1] == '\r')) o--;
            out[o++] = '\n';
        } else out[o++] = word && in[i] == '_' ? ' ' : (uint8_t)in[i];
    }
    return o;
}

/* --- text in a header ------------------------------------------------------------------------------ */

typedef struct { char *p; size_t n, cap; int bad; } buf;
static void add(buf *b, const char *s, size_t n) {
    if (b->bad) return;
    if (b->n + n + 1 > b->cap) {
        size_t cap = (b->n + n + 1) * 2;
        char *g = realloc(b->p, cap);
        if (!g) { b->bad = 1; return; }
        b->p = g;
        b->cap = cap;
    }
    if (n) memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}
static char *done(buf *b) { if (b->bad) { free(b->p); return NULL; } if (!b->p) return strdup(""); return b->p; }

/* One encoded word at `s` ("=?charset?B?...?="): its length, its text added; 0 when it is none. */
static size_t word(const char *s, buf *out) {
    if (s[0] != '=' || s[1] != '?') return 0;
    const char *cs = s + 2, *q = strchr(cs, '?');
    if (!q || q == cs || q - cs > 60 || (toupper((unsigned char)q[1]) != 'B' && toupper((unsigned char)q[1]) != 'Q') || q[2] != '?') return 0;
    const char *t = q + 3, *e = strstr(t, "?=");
    if (!e || memchr(t, ' ', (size_t)(e - t))) return 0;
    char set[64];
    snprintf(set, sizeof set, "%.*s", (int)strcspn(cs, "?*"), cs);       /* RFC 2231's "*lang" dropped */
    uint8_t *raw = malloc((size_t)(e - t) + 1);
    if (!raw) { out->bad = 1; return 0; }
    size_t n = toupper((unsigned char)q[1]) == 'B' ? from_b64(t, (size_t)(e - t), raw) : from_qp(t, (size_t)(e - t), raw, 1), ul = 0;
    char *u = ocd_mime_to_utf8(set, raw, n, &ul);
    free(raw);
    if (!u) { out->bad = 1; return 0; }
    add(out, u, strlen(u));
    free(u);
    return (size_t)(e + 2 - s);
}

/* A header's text: its encoded words read, the space between two of them gone, and
 * every control character a space. Heap. */
static char *text_of(const char *v) {
    buf b = { 0 };
    int last = 0;
    char *u = ocd_mime_to_utf8("utf-8", (const uint8_t *)v, strlen(v), NULL);
    if (!u) return NULL;
    for (const char *p = u; *p; ) {
        size_t sp = strspn(p, " ");
        if (last && sp && p[sp] == '=' && p[sp + 1] == '?') {
            buf peek = { 0 };
            size_t k = word(p + sp, &peek);
            free(peek.p);
            if (k) p += sp;
        }
        size_t k = word(p, &b);
        if (k) { p += k; last = 1; continue; }
        add(&b, p, 1);
        p++;
        last = 0;
    }
    free(u);
    char *out = done(&b);
    for (char *p = out; p && *p; p++) if ((unsigned char)*p < 0x20 || *p == 0x7F) *p = ' ';
    return out;
}

/* --- addresses --------------------------------------------------------------------------------------- */

static int addr_ok(const char *s) {
    const char *at = strchr(s, '@');
    if (!at || at == s || !at[1] || strchr(at + 1, '@') || strlen(s) > 254) return 0;
    for (const char *p = s; *p; p++) if ((unsigned char)*p <= 0x20 || strchr("<>(),;:\\\"[]", *p) || *p == 0x7F) return 0;
    return 1;
}

/* Mailbox number `nth` in `v`: its name's extent and its address. 1, or 0 past the last. */
static int mailbox(const char *v, int nth, char *name, size_t ncap, char *addr, size_t acap) {
    while (*v) {
        char nm[512] = "", ad[512] = "", bare[512] = "";
        size_t n = 0, a = 0, b = 0;
        int angle = 0, quoted = 0, paren = 0, had = 0;
        for (; *v; v++) {
            if (quoted) {
                if (*v == '\\' && v[1]) v++;
                else if (*v == '"') { quoted = 0; continue; }
                if (n + 1 < sizeof nm) nm[n++] = *v;
                continue;
            }
            if (paren) { if (*v == '\\' && v[1]) v++; else if (*v == '(') paren++; else if (*v == ')') paren--; continue; }
            if (angle == 1) { if (*v == '>') angle = 2; else if (a + 1 < sizeof ad) ad[a++] = *v; continue; }
            if (*v == '"') { quoted = 1; had = 1; continue; }
            if (*v == '(') { paren = 1; continue; }
            if (*v == '<') { angle = 1; continue; }
            if (*v == ',' || *v == ';') { v++; break; }
            if (*v == ':' && !angle) { n = b = 0; continue; }          /* a group's name */
            if (n + 1 < sizeof nm) nm[n++] = *v;
            if (!isspace((unsigned char)*v) && b + 1 < sizeof bare) bare[b++] = *v;
        }
        nm[n] = ad[a] = bare[b] = '\0';
        if (!angle && !b && !had) continue;                             /* an empty one, ",," */
        if (nth-- > 0) continue;
        if (addr) snprintf(addr, acap, "%s", angle ? ad : bare);
        if (name) {
            char *s = nm;
            while (*s == ' ') s++;
            for (n = strlen(s); n && s[n - 1] == ' '; n--) s[n - 1] = '\0';
            snprintf(name, ncap, "%s", angle ? s : "");
        }
        return 1;
    }
    return 0;
}

int ocd_mime_address(const char *value, int nth, char *out, size_t cap) {
    char a[512];
    if (!mailbox(value, nth, NULL, 0, a, sizeof a)) return 0;
    snprintf(out, cap, "%s", addr_ok(a) && strlen(a) < cap ? a : "");
    return 1;
}

/* --- a type and its parameters (RFC 2045, RFC 2231) ------------------------------------------------------- */

/* Parameter `name` of header value `v`, in UTF-8, heap; NULL when it has none. */
static char *param(const char *v, const char *name) {
    buf b = { 0 };
    char set[64] = "", *out = NULL;
    size_t nl = strlen(name);
    int got = 0, ext = 0, want = 0;
    for (const char *p = strchr(v, ';'); p; ) {
        p++;
        while (*p == ' ') p++;
        const char *eq = p + strcspn(p, "=;");
        if (*eq != '=') { p = *eq ? eq : NULL; continue; }
        size_t kn = (size_t)(eq - p);
        while (kn && p[kn - 1] == ' ') kn--;
        const char *key = p, *q = eq + 1;
        while (*q == ' ') q++;
        char *val = malloc(strlen(q) + 1);
        size_t o = 0;
        if (!val) { b.bad = 1; break; }
        if (*q == '"') {
            for (q++; *q && *q != '"'; q++) { if (*q == '\\' && q[1]) q++; val[o++] = *q; }
            if (*q) q++;
            q += strcspn(q, ";");
        } else {
            size_t n = strcspn(q, ";");
            memcpy(val, q, n);
            o = n;
            while (o && val[o - 1] == ' ') o--;
            q += n;
        }
        val[o] = '\0';
        p = *q ? q : NULL;
        if (kn >= nl && strncasecmp(key, name, nl) == 0) {
            const char *k = key + nl, *ke = key + kn;
            if (k == ke) {                                              /* name=value; some write encoded words in it */
                if (!got) { free(out); out = text_of(val); }
            } else if (*k == '*') {                                     /* name*=, name*0=, name*0*= */
                int part = 0, enc = ke[-1] == '*';
                if (k + 1 < ke && isdigit((unsigned char)k[1])) { for (k++; k < ke && isdigit((unsigned char)*k) && part < 1000; k++) part = part * 10 + (*k - '0'); }
                else enc = 1;
                if (part == want) {
                    const char *s = val;
                    if (enc && part == 0) {
                        const char *q1 = strchr(s, '\''), *q2 = q1 ? strchr(q1 + 1, '\'') : NULL;
                        if (q2) { snprintf(set, sizeof set, "%.*s", (int)(q1 - s), s); s = q2 + 1; ext = 1; }
                    }
                    for (; *s; s++) {
                        char c = *s;
                        if (enc && c == '%' && hex(s[1]) >= 0 && hex(s[2]) >= 0) { c = (char)(hex(s[1]) << 4 | hex(s[2])); s += 2; }
                        add(&b, &c, 1);
                    }
                    got = 1;
                    want++;
                }
            }
        }
        free(val);
    }
    if (got && !b.bad && b.p) { free(out); out = ocd_mime_to_utf8(ext ? set : "utf-8", (const uint8_t *)b.p, b.n, NULL); }
    free(b.p);
    return out;
}

/* A file's name from a stranger: its last component, no control character, no more
 * than 200 bytes, and never empty or only dots. */
static char *safe_name(char *n, const char *type) {
    char *s = n;
    for (char *p = n; p && *p; p++) if (*p == '/' || *p == '\\') s = p + 1;
    char out[220];
    size_t o = 0;
    for (; s && *s && o < 200; s++) if ((unsigned char)*s >= 0x20 && *s != 0x7F) out[o++] = *s;
    while (o && ((unsigned char)out[o - 1] & 0xC0) == 0x80 && s && ((unsigned char)*s & 0xC0) == 0x80) o--;   /* not half a character */
    while (o && (out[o - 1] == ' ' || out[o - 1] == '.')) o--;
    out[o] = '\0';
    free(n);
    if (out[0] && strspn(out, ".") != strlen(out)) return strdup(out);
    return strdup(strncasecmp(type, "image/", 6) == 0 ? "image" : strcasecmp(type, "message/rfc822") == 0 ? "message.eml" : "attachment");
}

/* --- the parts -------------------------------------------------------------------------------------------- */

typedef struct { ocd_mail *m; buf text; int parts, max_files, over, bad; } walk;

/* Text with \r\n as \n and no NUL or other control but tab, its ends trimmed. */
static char *clean(char *s) {
    size_t o = 0;
    for (char *p = s; *p; p++) {
        if (*p == '\r') { if (p[1] != '\n') s[o++] = '\n'; continue; }
        if ((unsigned char)*p < 0x20 && *p != '\n' && *p != '\t') continue;
        s[o++] = *p;
    }
    while (o && isspace((unsigned char)s[o - 1])) o--;
    s[o] = '\0';
    size_t k = strspn(s, "\n\r");
    memmove(s, s + k, o - k + 1);
    return s;
}

static void add_text(walk *w, const uint8_t *data, size_t n, const char *charset, int html) {
    /* A NUL ends a string; mail has none in its text. */
    uint8_t *d = malloc(n + 1);
    size_t k = 0;
    if (!d) { w->bad = 1; return; }
    for (size_t i = 0; i < n; i++) if (data[i]) d[k++] = data[i];
    char *u = ocd_mime_to_utf8(charset, d, k, NULL);
    free(d);
    if (u && html) { char *t = oct_html_text(u, strlen(u)); free(u); u = t; }
    if (!u) { w->bad = 1; return; }
    clean(u);
    if (u[0]) { if (w->text.n) add(&w->text, "\n\n", 2); add(&w->text, u, strlen(u)); }
    free(u);
}

static void add_file(walk *w, char *name, const char *type, uint8_t *data, size_t n) {
    if (w->m->n_files >= w->max_files) { w->over = 1; free(name); free(data); return; }
    ocd_mime_file *g = realloc(w->m->files, (size_t)(w->m->n_files + 1) * sizeof *g);
    if (g) w->m->files = g;
    ocd_mime_file f = { safe_name(name, type), strdup(type), data, n };
    if (!g || !f.name || !f.type) { w->bad = 1; free(f.name); free(f.type); free(data); return; }
    w->m->files[w->m->n_files++] = f;
}

/* The next part between `bound`s from `*at` in `b`: 1 with it, or 0 past the last. A
 * part whose closing line never came runs to the end. */
static int next_part(span b, const char *bound, size_t *at, span *part) {
    size_t bl = strlen(bound), line = *at, start = 0;
    int in = 0;
    while (line < b.n) {
        const char *nl = memchr(b.p + line, '\n', b.n - line);
        size_t end = nl ? (size_t)(nl - b.p) + 1 : b.n;
        if (end - line >= bl + 2 && b.p[line] == '-' && b.p[line + 1] == '-' && memcmp(b.p + line + 2, bound, bl) == 0) {
            size_t k = line + 2 + bl;
            int last = end - k >= 2 && b.p[k] == '-' && b.p[k + 1] == '-';
            if (last) k += 2;
            while (k < end && isspace((unsigned char)b.p[k])) k++;
            if (k == end) {                                              /* a boundary's line has nothing else */
                if (in) {
                    size_t stop = line;
                    if (stop > start && b.p[stop - 1] == '\n') stop--;
                    if (stop > start && b.p[stop - 1] == '\r') stop--;
                    *part = (span){ b.p + start, stop - start };
                    *at = line;
                    return 1;
                }
                if (last) return 0;
                in = 1;
                start = end;
            }
        }
        line = end;
    }
    if (!in) return 0;
    *part = (span){ b.p + start, b.n - start };
    *at = b.n;
    return 1;
}

static void part(walk *w, span m, int depth, const char *type_if_none);

/* Does a part of type `t` hold something to read? */
static int is_type(span m, const char *t) {
    span h, b;
    split(m, &h, &b);
    char *ct = header(h, "Content-Type", 0);
    size_t n = strlen(t);
    int is = ct ? strncasecmp(ct, t, n) == 0 : strcasecmp(t, "text/plain") == 0;
    free(ct);
    return is;
}

static void multipart(walk *w, const char *type, const char *bound, span b, int depth) {
    size_t at = 0;
    span p;
    const char *none = strcasecmp(type, "multipart/digest") == 0 ? "message/rfc822" : "text/plain";
    if (strcasecmp(type, "multipart/alternative") == 0) {
        /* One of them: the plain text, else the last with something in it. Whatever of
         * the others is a file inside is not looked for. */
        span pick = { NULL, 0 }, last = { NULL, 0 };
        while (next_part(b, bound, &at, &p) && ++w->parts < OCD_MIME_PARTS) {
            if (!pick.p && is_type(p, "text/plain")) {
                span h, body;
                split(p, &h, &body);
                for (size_t i = 0; i < body.n && !pick.p; i++) if (!isspace((unsigned char)body.p[i])) pick = p;
            }
            if (!is_type(p, "text/plain") && (is_type(p, "text/html") || is_type(p, "multipart/") )) last = p;
        }
        if (pick.p) part(w, pick, depth + 1, none);
        else if (last.p) part(w, last, depth + 1, none);
        /* ...but a multipart/related or mixed beside the plain text may carry the files. */
        if (pick.p && last.p && is_type(last, "multipart/")) {
            size_t keep = w->text.n;
            part(w, last, depth + 1, none);
            if (!w->text.bad && w->text.p) { w->text.n = keep; w->text.p[keep] = '\0'; }
        }
        return;
    }
    while (next_part(b, bound, &at, &p) && ++w->parts < OCD_MIME_PARTS) part(w, p, depth + 1, none);
}

static void part(walk *w, span m, int depth, const char *type_if_none) {
    span head, body;
    char type[128], *ct, *cd, *cte, *name = NULL, *set = NULL, *bound = NULL;
    if (w->bad || w->over || depth > OCD_MIME_DEPTH) return;
    split(m, &head, &body);
    ct = header(head, "Content-Type", 0);
    cd = header(head, "Content-Disposition", 0);
    cte = header(head, "Content-Transfer-Encoding", 0);
    size_t tn = ct ? strcspn(ct, "; ") : 0;
    snprintf(type, sizeof type, "%.*s", (int)(tn < 127 ? tn : 127), ct ? ct : "");
    if (!strchr(type, '/')) snprintf(type, sizeof type, "%s", type_if_none);
    for (char *p = type; *p; p++) *p = (char)((unsigned char)*p < 0x21 || *p == 0x7F ? '-' : tolower((unsigned char)*p));
    if (strncmp(type, "multipart/", 10) == 0 && ct && (bound = param(ct, "boundary")) && bound[0]) {
        multipart(w, type, bound, body, depth);
        goto out;
    }
    if (cd) name = param(cd, "filename");
    if (!name && ct) name = param(ct, "name");
    int attached = cd && strncasecmp(cd, "attachment", 10) == 0;
    int html = strcmp(type, "text/html") == 0;
    uint8_t *data = malloc(body.n + 1);
    size_t n = 0;
    if (!data) { w->bad = 1; goto out; }
    if (cte && strncasecmp(cte, "base64", 6) == 0) n = from_b64(body.p, body.n, data);
    else if (cte && strncasecmp(cte, "quoted-printable", 16) == 0) n = from_qp(body.p, body.n, data, 0);
    else { if (body.n) memcpy(data, body.p, body.n); n = body.n; }
    if (!attached && !name && (html || strcmp(type, "text/plain") == 0)) {
        set = ct ? param(ct, "charset") : NULL;
        add_text(w, data, n, set ? set : "us-ascii", html);
        free(data);
    } else if (!attached && !name && strncmp(type, "text/", 5) != 0 && strncmp(type, "image/", 6) != 0 && !n) free(data);
    else { add_file(w, name, type, data, n); name = NULL; }
out:
    free(ct); free(cd); free(cte); free(name); free(set); free(bound);
}

/* --- the message --------------------------------------------------------------------------------------------- */

int ocd_mime_parse(const char *raw, size_t len, int max_files, ocd_mail *out) {
    span m = { raw, len }, head, body;
    char name[512] = "", addr[512] = "", *v;
    memset(out, 0, sizeof *out);
    split(m, &head, &body);
    if (!head.n || !memchr(head.p, ':', head.n)) return OCD_MIME_BAD;
    v = header(head, "Subject", 0);
    out->subject = text_of(v ? v : "");
    free(v);
    v = header(head, "From", 0);
    if (v) mailbox(v, 0, name, sizeof name, addr, sizeof addr);
    free(v);
    out->from_name = text_of(name);
    out->from = strdup(addr_ok(addr) ? addr : "");
    if ((v = header(head, "Auto-Submitted", 0))) out->automatic = strncasecmp(v, "no", 2) != 0 || (v[2] && v[2] != ';' && v[2] != ' ');
    free(v);
    if ((v = header(head, "Precedence", 0))) out->automatic |= strcasecmp(v, "bulk") == 0 || strcasecmp(v, "list") == 0 || strcasecmp(v, "junk") == 0;
    free(v);
    walk w = { .m = out, .max_files = max_files };
    part(&w, m, 0, "text/plain");
    out->text = done(&w.text);
    if (w.over) return OCD_MIME_OVER;
    return w.bad || !out->subject || !out->from_name || !out->from || !out->text ? OCD_MIME_BAD : 0;
}

void ocd_mail_free(ocd_mail *m) {
    if (!m) return;
    for (int i = 0; i < m->n_files; i++) { free(m->files[i].name); free(m->files[i].type); free(m->files[i].data); }
    free(m->files);
    free(m->subject); free(m->from_name); free(m->from); free(m->text);
    memset(m, 0, sizeof *m);
}

/* --- a reply's own words ---------------------------------------------------------------------------------------- */

/* Does the line at `p` introduce what is quoted: "On ... wrote:", over one line or
 * two, or a rule an app puts above the message it answers? */
static int introduces(const char *p) {
    size_t n = strcspn(p, "\n");
    if (strncmp(p, "-----Original Message-----", 26) == 0 || strncmp(p, "________________________________", 32) == 0) return 1;
    if (strncmp(p, "On ", 3) != 0) return 0;
    for (int line = 0; line < 2; line++) {
        size_t e = n;
        while (e && (p[e - 1] == ' ' || p[e - 1] == '\r')) e--;
        if (e >= 6 && memcmp(p + e - 6, "wrote:", 6) == 0) return 1;
        if (!p[n]) return 0;
        n += 1 + strcspn(p + n + 1, "\n");
    }
    return 0;
}

void ocd_mail_unquote(char *t) {
    size_t o = 0;
    for (char *p = t; *p; ) {
        size_t n = strcspn(p, "\n");
        if (introduces(p)) break;
        int more = p[n] == '\n', keep = *p != '>';
        if (keep) { memmove(t + o, p, n); o += n; if (more) t[o++] = '\n'; }
        p += n + (size_t)more;
    }
    while (o && isspace((unsigned char)t[o - 1])) o--;
    t[o] = '\0';
}
