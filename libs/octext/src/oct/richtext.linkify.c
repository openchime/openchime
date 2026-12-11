/* Workspace linkifiers (richtext.h, MARKDOWN.md §4). */
#include "oct/richtext.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const oct_linkifier *g_list;
static size_t               g_n;

void oct_rt_linkifiers_set(const oct_linkifier *list, size_t n) { g_list = list; g_n = list ? n : 0; }

int oct_linkifier_check(const char *pattern, const char *tmpl, char *why, size_t why_cap) {
    char rw[128];
    oct_re *re = oct_re_compile(pattern, rw, sizeof rw);
    if (!re) { if (why && why_cap) snprintf(why, why_cap, "the pattern: %s", rw); return 0; }
    int groups = oct_re_groups(re);
    oct_re_free(re);
    size_t tl = tmpl ? strlen(tmpl) : 0;
    const char *bad = NULL;
    if (tl < 9 || strncmp(tmpl, "https://", 8)) bad = "the address must start https://";
    else if (tl > OCT_LINKIFY_TEMPLATE_MAX) bad = "the address is longer than 300 bytes";
    for (size_t i = 0; !bad && i < tl; i++) {
        if (tmpl[i] == ' ' || tmpl[i] == '\n' || tmpl[i] == '\t') bad = "the address has a space in it";
        else if (tmpl[i] == '{') {
            if (i + 2 >= tl || tmpl[i + 2] != '}' || tmpl[i + 1] < '1' || tmpl[i + 1] > '9') bad = "a { in the address must be {1} to {9}";
            else if (tmpl[i + 1] - '0' > groups) bad = "the address names a group the pattern does not have";
            else i += 2;
        } else if (tmpl[i] == '}') bad = "a } in the address with no {";
    }
    if (bad) { if (why && why_cap) snprintf(why, why_cap, "%s", bad); return 0; }
    return 1;
}

/* Spans no match may overlap: code, links, time tokens, tables, and the
 * delimiters of everything. */
static int blocks(const oct_rt_span *s) {
    return (s->style & (OCT_RT_CODE | OCT_RT_CODEBLOCK | OCT_RT_LINK | OCT_RT_LABELLED | OCT_RT_TIME | OCT_RT_TABLE |
                        OCT_RT_DELIM)) != 0;
}

static int overlaps(const oct_rt_span *sp, size_t n, size_t a, size_t b) {
    for (size_t i = 0; i < n; i++)
        if (blocks(&sp[i]) && sp[i].start < b && a < sp[i].start + sp[i].len) return 1;
    return 0;
}

size_t oct_rt_linkify(const char *body, size_t len, oct_rt_span *spans, size_t n, size_t max) {
    if (!g_n || !body || !len) return n;
    size_t caps[2 * (OCT_RE_GROUPS_MAX + 1)];
    for (size_t k = 0; k < g_n; k++) {
        if (!g_list[k].re) continue;
        size_t from = 0;
        while (from < len && oct_re_search(g_list[k].re, body, len, from, caps)) {
            size_t a = caps[0], b = caps[1];
            from = b > a ? b : a + 1;
            if (overlaps(spans, n, a, b)) continue;
            if (n >= max) return n;
            /* Sorted by start: in at its place. */
            size_t at = n;
            while (at > 0 && spans[at - 1].start > a) at--;
            memmove(&spans[at + 1], &spans[at], (n - at) * sizeof *spans);
            spans[at].start = a; spans[at].len = b - a; spans[at].style = OCT_RT_LABELLED;
            n++;
        }
    }
    return n;
}

static int unreserved(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
           c == '_' || c == '~';
}

int oct_rt_target_url(const char *body, size_t len, const oct_rt_span *span, char *out, size_t cap) {
    if (!body || !span || !out || !cap) return 0;
    size_t off, tl;
    if (span->style == OCT_RT_LINK || oct_rt_target(body, len, span, &off, &tl)) {
        if (span->style == OCT_RT_LINK) { off = span->start; tl = span->len; }
        if (tl + 1 > cap || off + tl > len) return 0;
        memcpy(out, body + off, tl); out[tl] = '\0';
        return 1;
    }
    if (span->style != OCT_RT_LABELLED) return 0;
    /* A linkified span: the first linkifier that matches exactly it. */
    size_t caps[2 * (OCT_RE_GROUPS_MAX + 1)];
    for (size_t k = 0; k < g_n; k++) {
        if (!g_list[k].re || !oct_re_search(g_list[k].re, body, len, span->start, caps)) continue;
        if (caps[0] != span->start || caps[1] != span->start + span->len) continue;
        size_t o = 0;
        const char *t = g_list[k].tmpl;
        for (size_t i = 0; t[i]; i++) {
            if (t[i] == '{' && t[i + 1] >= '1' && t[i + 1] <= '9' && t[i + 2] == '}') {
                int g = t[i + 1] - '0';
                size_t ga = caps[2 * g], gb = caps[2 * g + 1];
                if (ga != (size_t)-1 && gb >= ga)
                    for (size_t q = ga; q < gb; q++) {   /* what the reader wrote, escaped */
                        unsigned char c = (unsigned char)body[q];
                        if (unreserved(c)) { if (o + 1 >= cap) return 0; out[o++] = (char)c; }
                        else { if (o + 3 >= cap) return 0; o += (size_t)snprintf(out + o, cap - o, "%%%02X", c); }
                    }
                i += 2;
                continue;
            }
            if (o + 1 >= cap) return 0;
            out[o++] = t[i];
        }
        out[o] = '\0';
        return 1;
    }
    return 0;
}

char *oct_rt_linkified_text(const char *body, size_t len) {
    if (!g_n || !body || !len) return NULL;
    oct_rt_span sp[OCT_RT_MAX];
    size_t n = oct_rt_scan(body, len, sp, OCT_RT_MAX);
    if (n > OCT_RT_MAX) n = OCT_RT_MAX;
    size_t cap = len + 1, o = 0, at = 0;
    char *out = NULL;
    for (size_t i = 0; i < n; i++) {
        size_t off, tl;
        char url[OCT_LINKIFY_TEMPLATE_MAX * 3 + 1];
        if (sp[i].style != OCT_RT_LABELLED || oct_rt_target(body, len, &sp[i], &off, &tl)) continue;   /* a linkifier's alone */
        if (!oct_rt_target_url(body, len, &sp[i], url, sizeof url)) continue;
        size_t end = sp[i].start + sp[i].len, need = (end - at) + strlen(url) + 3;
        if (!out || o + need + (len - end) + 1 > cap) {
            cap = o + need + (len - end) + 64 + cap;
            char *g = realloc(out, cap);
            if (!g) { free(out); return NULL; }
            out = g;
        }
        memcpy(out + o, body + at, end - at); o += end - at;
        o += (size_t)snprintf(out + o, cap - o, " <%s>", url);
        at = end;
    }
    if (!out) return NULL;
    if (o + (len - at) + 1 > cap) {
        char *g = realloc(out, o + (len - at) + 1);
        if (!g) { free(out); return NULL; }
        out = g;
    }
    memcpy(out + o, body + at, len - at); o += len - at;
    out[o] = '\0';
    return out;
}
