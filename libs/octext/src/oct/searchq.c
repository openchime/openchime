/*
 * Search query parsing (REQ-081). See searchq.h.
 */

#include "oct/searchq.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

static int sq_lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

/* Case-insensitive prefix test; returns the length matched, else 0. */
static size_t sq_prefix(const char *s, const char *pfx) {
    size_t i = 0;
    while (pfx[i]) {
        if (!s[i] || sq_lower((unsigned char)s[i]) != sq_lower((unsigned char)pfx[i])) return 0;
        i++;
    }
    return i;
}

/* Copy one token's value into `dst`, stopping at whitespace. Quotes are honoured so
 * `in:"design docs"` works — a channel cannot contain a space today, but a display
 * name can, and the parser should not be the thing that forbids it. */
static const char *sq_take(const char *p, char *dst, size_t cap) {
    size_t n = 0;
    if (*p == '"') {
        p++;
        while (*p && *p != '"') { if (n + 1 < cap) dst[n++] = *p; p++; }
        if (*p == '"') p++;
    } else {
        while (*p && *p != ' ' && *p != '\t') { if (n + 1 < cap) dst[n++] = *p; p++; }
    }
    dst[n] = '\0';
    return p;
}

/* `during:`'s value: YYYY, YYYY-MM or YYYY-MM-DD, into its first and last day
 * (YYYY-MM-DD). 1, or 0 for anything else. */
/* A date into a 16-byte field, through a wider one: the year is checked to be
 * 1970..9999 first, so it always fits; the compiler cannot see that. */
#define SQ_DAY(dst, ...) do { char t_[48]; snprintf(t_, sizeof t_, __VA_ARGS__); snprintf((dst), 16, "%.10s", t_); } while (0)
static int sq_during(const char *v, char *first, char *last) {
    size_t n = strlen(v);
    for (size_t i = 0; i < n; i++)
        if (!((i == 4 || i == 7) ? v[i] == '-' : (v[i] >= '0' && v[i] <= '9'))) return 0;
    int y = n >= 4 ? atoi(v) : 0;
    if (y > 9999) return 0;
    if (n == 4 && y >= 1970) {
        SQ_DAY(first, "%04d-01-01", y); SQ_DAY(last, "%04d-12-31", y);
        return 1;
    }
    if ((n == 7 || n == 10) && y >= 1970) {
        int mo = atoi(v + 5);
        if (mo < 1 || mo > 12) return 0;
        static const int DAYS[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
        int dm = DAYS[mo - 1] + (mo == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0));
        if (n == 7) {
            SQ_DAY(first, "%04d-%02d-01", y, mo); SQ_DAY(last, "%04d-%02d-%02d", y, mo, dm);
            return 1;
        }
        int d = atoi(v + 8);
        if (d < 1 || d > dm) return 0;
        SQ_DAY(first, "%s", v); SQ_DAY(last, "%s", v);
        return 1;
    }
    return 0;
}

void oct_searchq_parse(const char *q, oct_searchq *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!q) return;

    size_t tn = 0;
    const char *p = q;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;

        size_t k;
        if ((k = sq_prefix(p, "from:"))) {
            p = sq_take(p + k, out->from, sizeof out->from);
            /* A bare "from:" is not a filter — it constrains nothing, so leaving it
             * counted would make the client claim it understood something. */
            if (out->from[0]) out->n_filters++;
            continue;
        }
        if ((k = sq_prefix(p, "in:"))) {
            /* "#design" and "design" mean the same channel; strip the sigil so the
             * caller does not have to know which the user typed. */
            p = sq_take(p + k, out->in, sizeof out->in);
            if (out->in[0] == '#') memmove(out->in, out->in + 1, strlen(out->in));
            if (out->in[0]) out->n_filters++;
            continue;
        }
        if ((k = sq_prefix(p, "has:"))) {
            char v[24];
            p = sq_take(p + k, v, sizeof v);
            unsigned bit = 0;
            if      (!strcmp(v, "file") || !strcmp(v, "files")) bit = OCT_SQ_HAS_FILE;
            else if (!strcmp(v, "link") || !strcmp(v, "links")) bit = OCT_SQ_HAS_LINK;
            else if (!strcmp(v, "image") || !strcmp(v, "images") ||
                     !strcmp(v, "pic") || !strcmp(v, "pics"))   bit = OCT_SQ_HAS_IMAGE;
            else if (!strcmp(v, "video") || !strcmp(v, "videos")) bit = OCT_SQ_HAS_VIDEO;
            else if (!strcmp(v, "reaction") || !strcmp(v, "reactions")) bit = OCT_SQ_HAS_REACTION;
            else if (!strcmp(v, "pin") || !strcmp(v, "pins") || !strcmp(v, "pinned")) bit = OCT_SQ_HAS_PIN;
            if (bit) { out->has |= bit; out->n_filters++; }
            else {
                /* An unknown has: value is kept as TEXT rather than dropped: silently
                 * ignoring part of a query is how a search lies about its results. */
                if (tn && tn + 1 < sizeof out->text) out->text[tn++] = ' ';
                int w = snprintf(out->text + tn, sizeof out->text - tn, "has:%s", v);
                if (w > 0) tn += (size_t)w;
            }
            continue;
        }
        if ((k = sq_prefix(p, "is:"))) {
            char v[24];
            p = sq_take(p + k, v, sizeof v);
            unsigned bit = !strcmp(v, "thread") ? OCT_SQ_IS_THREAD : !strcmp(v, "saved") ? OCT_SQ_IS_SAVED : 0;
            if (bit) { out->has |= bit; out->n_filters++; }
            else {   /* unknown: kept as text, as has: is */
                if (tn && tn + 1 < sizeof out->text) out->text[tn++] = ' ';
                int w = snprintf(out->text + tn, sizeof out->text - tn, "is:%s", v);
                if (w > 0) tn += (size_t)w;
            }
            continue;
        }
        if ((k = sq_prefix(p, "during:"))) {
            /* A year, a month or a day: its first and last day, as before: and
             * after: would hold them, so the caller needs no new case. */
            char v[16];
            p = sq_take(p + k, v, sizeof v);
            char first[16], last[16];
            if (sq_during(v, first, last)) {
                snprintf(out->after, sizeof out->after, "%s", first);
                snprintf(out->before, sizeof out->before, "%s", last);
                snprintf(out->during, sizeof out->during, "%s", v);
                out->n_filters++;
            } else {
                if (tn && tn + 1 < sizeof out->text) out->text[tn++] = ' ';
                int w = snprintf(out->text + tn, sizeof out->text - tn, "during:%s", v);
                if (w > 0) tn += (size_t)w;
            }
            continue;
        }
        if ((k = sq_prefix(p, "before:"))) {
            p = sq_take(p + k, out->before, sizeof out->before);
            if (out->before[0]) out->n_filters++;
            continue;
        }
        if ((k = sq_prefix(p, "after:"))) {
            p = sq_take(p + k, out->after, sizeof out->after);
            if (out->after[0]) out->n_filters++;
            continue;
        }
        if ((k = sq_prefix(p, "on:"))) {
            /* A single day is "after this midnight AND before that one" — one
             * filter, expressed as the same date in both fields, so the caller
             * (libs/ocapp/src/oca/net.c) needs no third case beyond before:/after:. */
            char v[16];
            p = sq_take(p + k, v, sizeof v);
            if (v[0]) {
                snprintf(out->before, sizeof out->before, "%s", v);
                snprintf(out->after,  sizeof out->after,  "%s", v);
                out->n_filters++;
            }
            continue;
        }

        /* Not an operator: it is search text. */
        {
            char word[OCT_SQ_TEXT_MAX];
            p = sq_take(p, word, sizeof word);
            if (word[0]) {
                if (tn && tn + 1 < sizeof out->text) out->text[tn++] = ' ';
                int w = snprintf(out->text + tn, sizeof out->text - tn, "%s", word);
                if (w > 0) tn += (size_t)w;
            }
        }
    }
    out->text[tn < sizeof out->text ? tn : sizeof out->text - 1] = '\0';
}

void oct_searchq_describe(const oct_searchq *sq, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!sq) return;
    size_t n = 0;
    #define SQ_ADD(...) do { \
        if (n < cap) { int w = snprintf(out + n, cap - n, __VA_ARGS__); if (w > 0) n += (size_t)w; } \
    } while (0)
    if (sq->from[0])   SQ_ADD("%sfrom:%s",   n ? " " : "", sq->from);
    if (sq->in[0])     SQ_ADD("%sin:%s",     n ? " " : "", sq->in);
    if (sq->has & OCT_SQ_HAS_FILE)  SQ_ADD("%shas:file",  n ? " " : "");
    if (sq->has & OCT_SQ_HAS_LINK)  SQ_ADD("%shas:link",  n ? " " : "");
    if (sq->has & OCT_SQ_HAS_IMAGE) SQ_ADD("%shas:image", n ? " " : "");
    if (sq->has & OCT_SQ_HAS_VIDEO) SQ_ADD("%shas:video", n ? " " : "");
    if (sq->has & OCT_SQ_HAS_REACTION) SQ_ADD("%shas:reaction", n ? " " : "");
    if (sq->has & OCT_SQ_HAS_PIN)      SQ_ADD("%shas:pin",      n ? " " : "");
    if (sq->has & OCT_SQ_IS_THREAD)    SQ_ADD("%sis:thread",    n ? " " : "");
    if (sq->has & OCT_SQ_IS_SAVED)     SQ_ADD("%sis:saved",     n ? " " : "");
    /* before == after is what on: parsed into; describe it back the way it was
     * typed rather than as two operators that happen to agree. during: too. */
    if (sq->during[0]) {
        SQ_ADD("%sduring:%s", n ? " " : "", sq->during);
    } else if (sq->after[0] && sq->before[0] && !strcmp(sq->after, sq->before)) {
        SQ_ADD("%son:%s", n ? " " : "", sq->after);
    } else {
        if (sq->after[0])  SQ_ADD("%safter:%s",  n ? " " : "", sq->after);
        if (sq->before[0]) SQ_ADD("%sbefore:%s", n ? " " : "", sq->before);
    }
    if (sq->text[0])   SQ_ADD("%s%s",        n ? " " : "", sq->text);
    #undef SQ_ADD
}

/* One operator and its value, quoted when it holds a space, as sq_take reads
 * it back. 0, or -1 when the value cannot be written. */
static int sq_put(char *out, size_t cap, size_t *n, const char *op, const char *v) {
    if (!v || !v[0]) return 0;
    if (strchr(v, '"')) return -1;
    int q = strchr(v, ' ') || strchr(v, '\t');
    int w = snprintf(out + *n, cap > *n ? cap - *n : 0, "%s%s:%s%s%s", *n ? " " : "", op,
                     q ? "\"" : "", v, q ? "\"" : "");
    if (w < 0 || (size_t)w >= (cap > *n ? cap - *n : 0)) return -1;
    *n += (size_t)w;
    return 0;
}

int oct_searchq_set(const char *q, const char *op, const char *value, char *out, size_t cap) {
    if (!op || !out || !cap) return -1;
    oct_searchq sq;
    oct_searchq_parse(q ? q : "", &sq);
    const char *v = value ? value : "";
    if (!strcmp(op, "from"))        snprintf(sq.from, sizeof sq.from, "%s", v);
    else if (!strcmp(op, "in"))     snprintf(sq.in, sizeof sq.in, "%s", v[0] == '#' ? v + 1 : v);
    else if (!strcmp(op, "has")) {
        unsigned mask = 0;
        for (const char *t = v; *t; ) {          /* "file,image": each kind once */
            while (*t == ',' || *t == ' ') t++;
            if (!*t) break;
            size_t k = strcspn(t, ", ");
            if      (k == 4 && !strncmp(t, "file", 4))  mask |= OCT_SQ_HAS_FILE;
            else if (k == 4 && !strncmp(t, "link", 4))  mask |= OCT_SQ_HAS_LINK;
            else if (k == 5 && !strncmp(t, "image", 5)) mask |= OCT_SQ_HAS_IMAGE;
            else if (k == 5 && !strncmp(t, "video", 5)) mask |= OCT_SQ_HAS_VIDEO;
            else return -1;
            t += k;
        }
        sq.has = mask | (sq.has & ~0x0Fu);   /* the panel sets the four kinds; the rest stay */
    } else if (!strcmp(op, "on")) {
        sq.during[0] = '\0';
        snprintf(sq.before, sizeof sq.before, "%s", v);
        snprintf(sq.after, sizeof sq.after, "%s", v);
    } else if (!strcmp(op, "before") || !strcmp(op, "after")) {
        if (sq.during[0]) { sq.during[0] = sq.before[0] = sq.after[0] = '\0'; }   /* a date replaces during: */
        if (sq.before[0] && !strcmp(sq.before, sq.after)) sq.before[0] = sq.after[0] = '\0';   /* on: goes */
        if (!strcmp(op, "before")) snprintf(sq.before, sizeof sq.before, "%s", v);
        else                       snprintf(sq.after, sizeof sq.after, "%s", v);
    } else {
        return -1;
    }
    char tmp[OCT_SQ_TEXT_MAX + 4 * OCT_SQ_NAME_MAX + 128];
    size_t n = 0;
    tmp[0] = '\0';
    if (sq_put(tmp, sizeof tmp, &n, "from", sq.from) || sq_put(tmp, sizeof tmp, &n, "in", sq.in)) return -1;
    static const struct { unsigned bit; const char *name; } H[4] = {
        { OCT_SQ_HAS_FILE, "file" }, { OCT_SQ_HAS_LINK, "link" }, { OCT_SQ_HAS_IMAGE, "image" }, { OCT_SQ_HAS_VIDEO, "video" } };
    for (int i = 0; i < 4; i++)
        if ((sq.has & H[i].bit) && sq_put(tmp, sizeof tmp, &n, "has", H[i].name)) return -1;
    if (((sq.has & OCT_SQ_HAS_REACTION) && sq_put(tmp, sizeof tmp, &n, "has", "reaction")) ||
        ((sq.has & OCT_SQ_HAS_PIN)      && sq_put(tmp, sizeof tmp, &n, "has", "pin")) ||
        ((sq.has & OCT_SQ_IS_THREAD)    && sq_put(tmp, sizeof tmp, &n, "is", "thread")) ||
        ((sq.has & OCT_SQ_IS_SAVED)     && sq_put(tmp, sizeof tmp, &n, "is", "saved"))) return -1;
    if (sq.during[0]) {
        if (sq_put(tmp, sizeof tmp, &n, "during", sq.during)) return -1;
    } else if (sq.after[0] && sq.before[0] && !strcmp(sq.after, sq.before)) {
        if (sq_put(tmp, sizeof tmp, &n, "on", sq.after)) return -1;
    } else if (sq_put(tmp, sizeof tmp, &n, "after", sq.after) || sq_put(tmp, sizeof tmp, &n, "before", sq.before)) {
        return -1;
    }
    if (sq.text[0]) {
        int w = snprintf(tmp + n, sizeof tmp - n, "%s%s", n ? " " : "", sq.text);
        if (w < 0 || (size_t)w >= sizeof tmp - n) return -1;
        n += (size_t)w;
    }
    if (n + 1 > cap) return -1;
    memcpy(out, tmp, n + 1);
    return 0;
}

/* Local midnight for a YYYY-MM-DD, as epoch ms. mktime interprets the struct tm in
 * LOCAL time, which is exactly the intent. */
static uint64_t sq_day_ms(const char *ymd, int end) {
    int y = 0, mo = 0, d = 0;
    if (!ymd || sscanf(ymd, "%d-%d-%d", &y, &mo, &d) != 3) return 0;
    if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
    struct tm tv;
    memset(&tv, 0, sizeof tv);
    tv.tm_year = y - 1900; tv.tm_mon = mo - 1; tv.tm_mday = d;
    tv.tm_hour = end ? 23 : 0;
    tv.tm_min  = end ? 59 : 0;
    tv.tm_sec  = end ? 59 : 0;
    tv.tm_isdst = -1;                      /* let the library decide, DST included */
    time_t t = mktime(&tv);
    if (t == (time_t)-1) return 0;
    return (uint64_t)t * 1000ull + (end ? 999ull : 0ull);
}

uint64_t oct_day_start_ms(const char *ymd) { return sq_day_ms(ymd, 0); }
uint64_t oct_day_end_ms(const char *ymd)   { return sq_day_ms(ymd, 1); }
