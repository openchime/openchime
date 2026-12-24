/* HTML as plain Markdown text (html.h). */
#include "oct/html.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* `what` in the `n` bytes at `p`, or NULL. (memmem is not everywhere this is built.) */
static const char *find(const char *p, size_t n, const char *what, size_t wn) {
    for (; wn && n >= wn; p++, n--) if (*p == *what && memcmp(p, what, wn) == 0) return p;
    return NULL;
}

typedef struct {
    char *p;
    size_t n, cap;
    int bad, quote, pre;
    int space;                /* a space is owed before the next word */
    int lines;                /* line ends owed before it: 1 a new line, 2 a paragraph */
} out;

static void raw(out *o, const char *s, size_t n) {
    if (o->bad) return;
    if (o->n + n + 1 > o->cap) {
        size_t cap = (o->n + n + 1) * 2;
        char *g = realloc(o->p, cap);
        if (!g) { o->bad = 1; return; }
        o->p = g;
        o->cap = cap;
    }
    memcpy(o->p + o->n, s, n);
    o->n += n;
    o->p[o->n] = '\0';
}
static void start(out *o) {
    if (o->n && o->lines) {
        for (int i = 0; i < o->lines; i++) {
            raw(o, "\n", 1);
            if (i + 1 < o->lines) for (int q = 0; q < o->quote; q++) raw(o, ">", 1);
        }
    }
    if (!o->n || o->lines) for (int q = 0; q < o->quote; q++) raw(o, "> ", 2);
    else if (o->space) raw(o, " ", 1);
    o->lines = o->space = 0;
}
static void put(out *o, const char *s, size_t n) { if (n) { start(o); raw(o, s, n); } }
static void brk(out *o, int lines) { if (o->lines < lines) o->lines = lines; o->space = 0; }

static const struct { const char *name; uint32_t c; } ENT[] = {
    { "amp", '&' }, { "lt", '<' }, { "gt", '>' }, { "quot", '"' }, { "apos", '\'' }, { "nbsp", ' ' }, { "ndash", 0x2013 }, { "mdash", 0x2014 },
    { "lsquo", 0x2018 }, { "rsquo", 0x2019 }, { "ldquo", 0x201C }, { "rdquo", 0x201D }, { "hellip", 0x2026 }, { "bull", 0x2022 }, { "middot", 0xB7 },
    { "copy", 0xA9 }, { "reg", 0xAE }, { "trade", 0x2122 }, { "euro", 0x20AC }, { "pound", 0xA3 }, { "laquo", 0xAB }, { "raquo", 0xBB },
    { "eacute", 0xE9 }, { "egrave", 0xE8 }, { "agrave", 0xE0 }, { "ccedil", 0xE7 }, { "ouml", 0xF6 }, { "uuml", 0xFC }, { "auml", 0xE4 }, { "szlig", 0xDF },
    { "Ouml", 0xD6 }, { "Uuml", 0xDC }, { "Auml", 0xC4 }, { "zwnj", 0 }, { "zwj", 0 }, { "shy", 0 },
};

/* The reference at `s` ("&amp;", "&#39;", "&#x2019;"): its length and its UTF-8 in `u`; 0 when it is none. */
static size_t entity(const char *s, const char *end, char u[5]) {
    const char *semi = memchr(s, ';', (size_t)(end - s) < 12 ? (size_t)(end - s) : 12);
    uint32_t c = 0xFFFFFFFF;
    u[0] = '\0';
    if (!semi || semi == s + 1) return 0;
    if (s[1] == '#') {
        int hx = s[2] == 'x' || s[2] == 'X';
        char *e = NULL;
        unsigned long v = strtoul(s + 2 + hx, &e, hx ? 16 : 10);
        if (e != semi || !isalnum((unsigned char)s[2 + hx])) return 0;
        c = v == 0xA0 ? ' ' : v < 0x20 || v == 0x7F ? ' ' : v > 0x10FFFF || (v >= 0xD800 && v < 0xE000) ? 0xFFFD : (uint32_t)v;
    } else {
        for (size_t i = 0; i < sizeof ENT / sizeof ENT[0]; i++)
            if (strlen(ENT[i].name) == (size_t)(semi - s - 1) && memcmp(ENT[i].name, s + 1, (size_t)(semi - s - 1)) == 0) c = ENT[i].c;
        if (c == 0xFFFFFFFF) return 0;
    }
    size_t n = 0;
    if (!c) n = 0;
    else if (c < 0x80) u[n++] = (char)c;
    else if (c < 0x800) { u[n++] = (char)(0xC0 | c >> 6); u[n++] = (char)(0x80 | (c & 0x3F)); }
    else if (c < 0x10000) { u[n++] = (char)(0xE0 | c >> 12); u[n++] = (char)(0x80 | (c >> 6 & 0x3F)); u[n++] = (char)(0x80 | (c & 0x3F)); }
    else { u[n++] = (char)(0xF0 | c >> 18); u[n++] = (char)(0x80 | (c >> 12 & 0x3F)); u[n++] = (char)(0x80 | (c >> 6 & 0x3F)); u[n++] = (char)(0x80 | (c & 0x3F)); }
    u[n] = '\0';
    return (size_t)(semi + 1 - s);
}

/* Attribute `name` in the tag `t`..`e`, its references read, into `v`. */
static int attr(const char *t, const char *e, const char *name, char *v, size_t cap) {
    size_t nl = strlen(name), o = 0;
    v[0] = '\0';
    while (t < e && !isspace((unsigned char)*t)) t++;
    while (t < e) {
        while (t < e && (isspace((unsigned char)*t) || *t == '/')) t++;
        const char *k = t;
        while (t < e && *t != '=' && !isspace((unsigned char)*t)) t++;
        size_t kn = (size_t)(t - k);
        while (t < e && isspace((unsigned char)*t)) t++;
        if (t >= e || *t != '=') { if (!kn && t < e) t++; continue; }
        for (t++; t < e && isspace((unsigned char)*t); t++) {}
        char q = t < e && (*t == '"' || *t == '\'') ? *t++ : 0;
        const char *s = t;
        while (t < e && (q ? *t != q : !isspace((unsigned char)*t))) t++;
        if (kn == nl && strncasecmp(k, name, nl) == 0) {
            while (s < t && o + 5 < cap) {
                char u[5];
                size_t n = *s == '&' ? entity(s, t, u) : 0;
                if (n) { memcpy(v + o, u, strlen(u)); o += strlen(u); s += n; }
                else v[o++] = *s++;
            }
            v[o] = '\0';
            return 1;
        }
        if (q && t < e) t++;
    }
    return 0;
}

static int is(const char *t, size_t n, const char *name) { return strlen(name) == n && strncasecmp(t, name, n) == 0; }
static int one_of(const char *t, size_t n, const char *const *names) { for (; *names; names++) if (is(t, n, *names)) return 1; return 0; }

char *oct_html_text(const char *h, size_t n) {
    static const char *const PARA[] = { "p", "h1", "h2", "h3", "h4", "h5", "h6", "ul", "ol", "table", "pre", "blockquote", NULL };
    static const char *const LINE[] = { "div", "tr", "li", "dt", "dd", "section", "article", "header", "footer", "center", NULL };
    static const char *const GONE[] = { "head", "style", "script", "title", "template", "noscript", NULL };
    out o = { 0 };
    const char *end = h + n;
    char href[600] = "";
    size_t link_at = 0;
    int in_link = 0;
    for (const char *p = h; p < end; ) {
        if (*p == '<') {
            if (end - p >= 4 && memcmp(p, "<!--", 4) == 0) {
                const char *e = find(p + 4, (size_t)(end - p - 4), "-->", 3);
                p = e ? e + 3 : end;
                continue;
            }
            /* A tag ends at its ">", one inside a quoted attribute aside. */
            const char *t = p + 1, *e = t;
            char q = 0;
            int close = t < end && *t == '/';
            if (t >= end || (!isalpha((unsigned char)*t) && !close && *t != '!' && *t != '?')) { put(&o, p, 1); p++; continue; }
            for (; e < end && (q || *e != '>'); e++) if (q) { if (*e == q) q = 0; } else if (*e == '"' || *e == '\'') q = *e;
            t += close;
            size_t tn = 0;
            while (t + tn < e && (isalnum((unsigned char)t[tn]))) tn++;
            p = e < end ? e + 1 : end;
            if (!close && one_of(t, tn, GONE)) {                 /* past its closing tag, whatever is in it */
                char want[16];
                int wl = snprintf(want, sizeof want, "</%.*s", (int)tn, t);
                const char *s = p;
                while (s + wl <= end && strncasecmp(s, want, (size_t)wl) != 0) s++;
                if (s + wl > end) { p = is(t, tn, "head") ? p : end; continue; }
                p = memchr(s, '>', (size_t)(end - s));
                p = p ? p + 1 : end;
                continue;
            }
            if (is(t, tn, "br")) { if (o.lines < 2) o.lines++; o.space = 0; }
            else if (is(t, tn, "hr")) { brk(&o, 2); put(&o, "---", 3); brk(&o, 2); }
            else if (is(t, tn, "blockquote")) { brk(&o, 2); o.quote += close ? -(o.quote > 0) : o.quote < 8; }
            else if (is(t, tn, "b") || is(t, tn, "strong")) {
                if (close) { if (!o.bad && o.n >= 2 && memcmp(o.p + o.n - 2, "**", 2) == 0) o.n -= 2; else raw(&o, "**", o.n ? 2 : 0); }
                else put(&o, "**", 2);
            } else if (is(t, tn, "i") || is(t, tn, "em")) {
                if (close) { if (!o.bad && o.n && o.p[o.n - 1] == '_') o.n -= 1; else raw(&o, "_", o.n ? 1 : 0); }
                else put(&o, "_", 1);
            } else if (is(t, tn, "a")) {
                if (!close) { in_link = attr(t, e, "href", href, sizeof href) && (strncasecmp(href, "http", 4) == 0 || strncasecmp(href, "mailto:", 7) == 0); link_at = o.n; }
                else if (in_link) {
                    /* The address after the words, unless the words are the address. */
                    const char *bare = strncasecmp(href, "mailto:", 7) == 0 ? href + 7 : href;
                    if (!o.bad && o.n > link_at && !find(o.p + link_at, o.n - link_at, bare, strcspn(bare, "?") ? strcspn(bare, "?") : 1)) {
                        raw(&o, " (", 2); raw(&o, bare, strlen(bare)); raw(&o, ")", 1);
                    }
                    in_link = 0;
                }
            } else if (is(t, tn, "img") && !close) {
                char alt[200];
                if (attr(t, e, "alt", alt, sizeof alt) && alt[0]) put(&o, alt, strlen(alt));
            } else if (is(t, tn, "td") || is(t, tn, "th")) { if (close) o.space = 1; }
            else if (is(t, tn, "pre")) { brk(&o, 2); o.pre = !close; }
            else if (one_of(t, tn, PARA)) brk(&o, 2);
            else if (one_of(t, tn, LINE)) { brk(&o, 1); if (is(t, tn, "li") && !close) { put(&o, "-", 1); o.space = 1; } }
            continue;
        }
        if (isspace((unsigned char)*p)) {
            if (o.pre && *p == '\n') { if (o.lines < 2) o.lines++; }
            else if (o.pre && *p != '\r') { put(&o, " ", 1); }
            else o.space = 1;
            p++;
            continue;
        }
        char u[5];
        size_t k = *p == '&' ? entity(p, end, u) : 0;
        if (k) { if (u[0] == ' ') o.space = 1; else put(&o, u, strlen(u)); p += k; continue; }
        k = 1;
        while (p + k < end && p[k] != '<' && p[k] != '&' && !isspace((unsigned char)p[k])) k++;
        put(&o, p, k);
        p += k;
    }
    if (o.bad) { free(o.p); return NULL; }
    if (!o.p) return strdup("");
    o.p[o.n] = '\0';
    return o.p;
}
