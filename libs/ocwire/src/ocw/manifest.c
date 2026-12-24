/* An app's manifest -- see manifest.h. */

#include "ocw/manifest.h"
#include "ocw/scopes.h"

#define JSMN_HEADER
#include "jsmn.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- The event catalog ------------------------------------------------- */

/* Each event with the scopes any one of which lets it through, by the kind of
 * conversation it comes from ('*' for all kinds); NULL scopes: always. */
static const struct {
    const char *name;
    const char *pub, *priv, *dm;   /* the scope for 'C', 'G', 'D' */
} EVENTS[] = {
    { "message",               "channels:history",  "groups:history",    "im:history" },
    { "app_mention",           "app_mentions:read", "app_mentions:read", "app_mentions:read" },
    { "reaction_added",        "reactions:read",    "reactions:read",    "reactions:read" },
    { "reaction_removed",      "reactions:read",    "reactions:read",    "reactions:read" },
    { "member_joined_channel", "channels:read",     "groups:read",       NULL },
    { "member_left_channel",   "channels:read",     "groups:read",       NULL },
    { "channel_rename",        "channels:read",     "groups:read",       NULL },
    { "channel_archive",       "channels:read",     "groups:read",       NULL },
    { "channel_unarchive",     "channels:read",     "groups:read",       NULL },
    { "user_change",           "users:read",        "users:read",        "users:read" },
    { "link_shared",           "links:read",        "links:read",        "links:read" },
    { "channel_created",       "channels:read",     NULL,                NULL },
    { "team_join",             "users:read",        "users:read",        "users:read" },
    { "pin_added",             "pins:read",         "pins:read",         "pins:read" },
    { "pin_removed",           "pins:read",         "pins:read",         "pins:read" },
    { "emoji_changed",         "emoji:read",        "emoji:read",        "emoji:read" },
    { "file_shared",           "files:read",        "files:read",        "files:read" },
    { "subteam_created",       "usergroups:read",   "usergroups:read",   "usergroups:read" },
    { "subteam_updated",       "usergroups:read",   "usergroups:read",   "usergroups:read" },
    { "subteam_members_changed", "usergroups:read", "usergroups:read",   "usergroups:read" },
    { "subteam_self_added",    "usergroups:read",   "usergroups:read",   "usergroups:read" },
    { "subteam_self_removed",  "usergroups:read",   "usergroups:read",   "usergroups:read" },
    { "app_home_opened",       NULL, NULL, NULL },
    { "app_uninstalled",       NULL, NULL, NULL },
    { "tokens_revoked",        NULL, NULL, NULL },
};
enum { N_EVENTS = sizeof EVENTS / sizeof EVENTS[0] };

size_t ocw_app_event_count(void) { return N_EVENTS; }
const char *ocw_app_event_at(size_t i) { return i < N_EVENTS ? EVENTS[i].name : NULL; }

static int event_index(const char *name) {
    for (int i = 0; i < N_EVENTS; i++)
        if (strcmp(EVENTS[i].name, name) == 0) return i;
    return -1;
}

int ocw_app_event_known(const char *name) { return name && event_index(name) >= 0; }

/* Whether the event at `i` needs no scope at all. */
static int event_free(int i) { return !EVENTS[i].pub && !EVENTS[i].priv && !EVENTS[i].dm; }

int ocw_app_event_allowed(const char *event, char kind, const char *scopes) {
    int i = event ? event_index(event) : -1;
    if (i < 0) return 0;
    if (event_free(i)) return 1;
    const char *need[3] = { EVENTS[i].pub, EVENTS[i].priv, EVENTS[i].dm };
    int lo = 0, hi = 2;
    if (kind == 'C') lo = hi = 0;
    else if (kind == 'G') lo = hi = 1;
    else if (kind == 'D') lo = hi = 2;
    for (int k = lo; k <= hi; k++)
        if (need[k] && ocw_scopes_has(scopes ? scopes : "", need[k])) return 1;
    return 0;
}

/* ---- Calendar expressions ---------------------------------------------- */

static int cron_num(const char **p, int *v) {
    const char *s = *p;
    if (*s < '0' || *s > '9') return 0;
    int n = 0;
    while (*s >= '0' && *s <= '9') { n = n * 10 + (*s - '0'); if (n > 1000) return 0; s++; }
    *v = n; *p = s;
    return 1;
}

/* One field, `lo`..`hi`: a list of `*`, N or N-M, each optionally `/` step. */
static int cron_field(const char *s, size_t len, int lo, int hi) {
    char f[64];
    if (len == 0 || len >= sizeof f) return 0;
    memcpy(f, s, len); f[len] = '\0';
    const char *p = f;
    for (;;) {
        int a = lo, b = hi;
        if (*p == '*') p++;
        else {
            if (!cron_num(&p, &a) || a < lo || a > hi) return 0;
            b = a;
            if (*p == '-') { p++; if (!cron_num(&p, &b) || b < a || b > hi) return 0; }
        }
        if (*p == '/') { int st; p++; if (!cron_num(&p, &st) || st < 1 || st > hi) return 0; }
        if (*p == ',') { p++; continue; }
        return *p == '\0';
    }
}

int ocw_cron_valid(const char *expr) {
    static const int LO[5] = { 0, 0, 1, 1, 0 }, HI[5] = { 59, 23, 31, 12, 7 };
    if (!expr) return 0;
    const char *p = expr;
    for (int k = 0; k < 5; k++) {
        if (k > 0) { if (*p != ' ') return 0; p++; }
        const char *e = p;
        while (*e && *e != ' ') e++;
        if (!cron_field(p, (size_t)(e - p), LO[k], HI[k])) return 0;
        p = e;
    }
    return *p == '\0';
}

/* ---- The reader -------------------------------------------------------- */

typedef struct {
    const char *js;
    jsmntok_t  *t;
    int         n;
    char       *err;
    size_t      errcap;
    int         strict;   /* 1: brought in, by ocw_manifest_check; 0: stored already */
} rd;

static int fail(rd *r, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->err, r->errcap, fmt, ap);
    va_end(ap);
    return -1;
}

/* The index just past the value at token `i`, or -1 when the tokens do not
 * form one: jsmn, not built strict, tokenizes text that is not JSON (a key
 * with no value, a value given a key inside an array), and the counts it
 * gives then promise tokens that are not there. Every key is a string with
 * one value; nesting stops at 256. */
static int well_formed(const jsmntok_t *t, int n, int i, int depth) {
    if (i < 0 || i >= n || depth > 256) return -1;
    int j = i + 1;
    switch (t[i].type) {
    case JSMN_OBJECT:
        for (int k = 0; k < t[i].size; k++) {
            if (j >= n || t[j].type != JSMN_STRING || t[j].size != 1) return -1;
            if ((j = well_formed(t, n, j + 1, depth + 1)) < 0) return -1;
        }
        return j;
    case JSMN_ARRAY:
        for (int k = 0; k < t[i].size; k++)
            if ((j = well_formed(t, n, j, depth + 1)) < 0) return -1;
        return j;
    case JSMN_STRING:
    case JSMN_PRIMITIVE:
        return t[i].size == 0 ? j : -1;
    default:
        return -1;
    }
}

static int skip(const rd *r, int i) {
    int end = i + 1;
    if (r->t[i].type == JSMN_OBJECT || r->t[i].type == JSMN_ARRAY) {
        int kids = r->t[i].size * (r->t[i].type == JSMN_OBJECT ? 2 : 1);
        for (int k = 0; k < kids && end < r->n; k++) end = skip(r, end);
    }
    return end;
}

static int tok_is(const rd *r, int i, const char *s) {
    size_t l = strlen(s);
    return r->t[i].type == JSMN_STRING && (size_t)(r->t[i].end - r->t[i].start) == l &&
           memcmp(r->js + r->t[i].start, s, l) == 0;
}

static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int hex4(const char *p, unsigned *v) {
    *v = 0;
    for (int i = 0; i < 4; i++) { int h = hexv(p[i]); if (h < 0) return 0; *v = (*v << 4) | (unsigned)h; }
    return 1;
}

static size_t put_utf8(char *o, unsigned cp) {
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | (cp >> 6)); o[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) {
        o[0] = (char)(0xE0 | (cp >> 12)); o[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        o[2] = (char)(0x80 | (cp & 0x3F)); return 3;
    }
    o[0] = (char)(0xF0 | (cp >> 18)); o[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); o[3] = (char)(0x80 | (cp & 0x3F)); return 4;
}

/* Whether `s` is well-formed UTF-8 with no control character. */
static int text_ok(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned c = *p;
        int n = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
        if (n < 0 || (n == 1 && c < 0xC2) || c > 0xF4) return 0;
        if (n == 0 && (c < 0x20 || c == 0x7F)) return 0;
        for (int k = 1; k <= n; k++) if ((p[k] & 0xC0) != 0x80) return 0;
        p += n + 1;
    }
    return 1;
}

/* Characters, not bytes, in well-formed UTF-8. */
static size_t chars(const char *s) {
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) n += (*p & 0xC0) != 0x80;
    return n;
}

/* The string at `i`, unescaped into a new allocation; NULL if it is not a
 * string or its escapes are bad (the caller says which field). */
static char *str_dup(const rd *r, int i) {
    if (r->t[i].type != JSMN_STRING) return NULL;
    const char *s = r->js + r->t[i].start;
    size_t n = (size_t)(r->t[i].end - r->t[i].start);
    char *o = malloc(n + 1);
    if (!o) return NULL;
    size_t k = 0;
    for (size_t j = 0; j < n; j++) {
        if (s[j] != '\\') { o[k++] = s[j]; continue; }
        if (++j >= n) goto bad;
        unsigned cp;
        switch (s[j]) {
        case '"': o[k++] = '"'; break;
        case '\\': o[k++] = '\\'; break;
        case '/': o[k++] = '/'; break;
        case 'b': o[k++] = '\b'; break;
        case 'f': o[k++] = '\f'; break;
        case 'n': o[k++] = '\n'; break;
        case 'r': o[k++] = '\r'; break;
        case 't': o[k++] = '\t'; break;
        case 'u':
            if (j + 4 >= n || !hex4(s + j + 1, &cp)) goto bad;
            j += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                unsigned lo;
                if (j + 6 >= n || s[j + 1] != '\\' || s[j + 2] != 'u' || !hex4(s + j + 3, &lo) ||
                    lo < 0xDC00 || lo > 0xDFFF) goto bad;
                j += 6;
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) goto bad;
            if (cp == 0) goto bad;
            k += put_utf8(o + k, cp);   /* a \uXXXX is 6 bytes; its UTF-8 at most 4 */
            break;
        default: goto bad;
        }
    }
    o[k] = '\0';
    if (memchr(o, 0, k)) goto bad;
    return o;
bad:
    free(o);
    return NULL;
}

/* A string field: present, a string, well-formed text of 1..max characters
 * (0..max with `empty_ok`). 0 with *out set, or -1 with the reason. */
static int get_text(rd *r, int i, const char *path, size_t max, int empty_ok, char **out) {
    if (r->t[i].type != JSMN_STRING) return fail(r, "`%s` must be a string", path);
    char *s = str_dup(r, i);
    if (!s || !text_ok(s)) { free(s); return fail(r, "`%s` must be text without control characters", path); }
    size_t c = chars(s);
    if ((!empty_ok && c == 0) || c > max) {
        free(s);
        return empty_ok ? fail(r, "`%s` must be at most %zu characters", path, max)
                        : fail(r, "`%s` must be 1 to %zu characters", path, max);
    }
    *out = s;
    return 0;
}

static int all_of(const char *s, const char *set) {
    for (; *s; s++) if (!strchr(set, *s)) return 0;
    return 1;
}

#define LOWER_DIGITS_DASH "abcdefghijklmnopqrstuvwxyz0123456789-"

/* ---- A manifest being brought in --------------------------------------- */

/* Whether text is JSON (RFC 8259), asked before its tokens are read: jsmn, not
 * built strict, takes some that is not (a comma missing, doubled or left
 * over). Each reads what starts at `p`, before `e`, and gives the place just
 * past it, or NULL when it is not there. */
static const char *json_space(const char *p, const char *e) {
    while (p < e && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

static const char *json_string(const char *p, const char *e) {
    if (p == e || *p++ != '"') return NULL;
    while (p < e && *p != '"') {
        unsigned u;
        if ((unsigned char)*p < 0x20) return NULL;
        if (*p++ != '\\') continue;
        if (p == e || !strchr("\"\\/bfnrtu", *p)) return NULL;
        if (*p++ != 'u') continue;
        if (e - p < 4 || !hex4(p, &u)) return NULL;
        p += 4;
    }
    return p < e ? p + 1 : NULL;
}

static const char *json_digits(const char *p, const char *e) {
    const char *s = p;
    while (p < e && *p >= '0' && *p <= '9') p++;
    return p > s ? p : NULL;
}

static const char *json_number(const char *p, const char *e) {
    if (p < e && *p == '-') p++;
    if (p < e && *p == '0') p++;
    else if (!(p = json_digits(p, e))) return NULL;
    if (p < e && *p == '.' && !(p = json_digits(p + 1, e))) return NULL;
    if (p < e && (*p == 'e' || *p == 'E')) {
        p++;
        if (p < e && (*p == '+' || *p == '-')) p++;
        p = json_digits(p, e);
    }
    return p;
}

static const char *json_word(const char *p, const char *e, const char *w) {
    size_t n = strlen(w);
    return (size_t)(e - p) >= n && memcmp(p, w, n) == 0 ? p + n : NULL;
}

/* A value and the white space before it, nested as deep as well_formed reads. */
static const char *json_value(const char *p, const char *e, int depth) {
    p = json_space(p, e);
    if (p == e || depth > 256) return NULL;
    if (*p == '"') return json_string(p, e);
    if (*p == 't') return json_word(p, e, "true");
    if (*p == 'f') return json_word(p, e, "false");
    if (*p == 'n') return json_word(p, e, "null");
    if (*p != '{' && *p != '[') return json_number(p, e);
    char close = *p == '{' ? '}' : ']';
    p = json_space(p + 1, e);
    if (p < e && *p == close) return p + 1;
    for (;;) {
        if (close == '}') {
            if (!(p = json_string(json_space(p, e), e))) return NULL;
            p = json_space(p, e);
            if (p == e || *p++ != ':') return NULL;
        }
        if (!(p = json_value(p, e, depth + 1))) return NULL;
        p = json_space(p, e);
        if (p == e) return NULL;
        if (*p == close) return p + 1;
        if (*p++ != ',') return NULL;
    }
}

static int is_json(const char *js, size_t len) {
    const char *e = js + len, *p = json_value(js, e, 0);
    return p && json_space(p, e) == e;
}

static int letter_digit(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

/* Whether `h`..`e`, an address between `https://` and its path, is a host name
 * in ASCII or an IP address (version 6 in brackets), then at most a port of
 * one to five digits. */
static int host_and_port(const char *h, const char *e) {
    const char *p = h;
    if (*p == '[') {
        for (p++; p < e && (hexv(*p) >= 0 || *p == ':' || *p == '.'); p++) {}
        if (p == h + 1 || p == e || *p++ != ']') return 0;
    } else {
        while (p < e && (letter_digit(*p) || *p == '-' || *p == '.')) p++;
        if (p == h || !letter_digit(h[0]) || !letter_digit(p[-1])) return 0;
    }
    if (p == e) return 1;
    return *p == ':' && e - p <= 6 && json_digits(p + 1, e) == e;
}

/* Whether `d` is an email's domain: two labels or more of ASCII letters,
 * digits and `-`, none of them empty or with `-` at an end. */
static int email_domain(const char *d) {
    for (int labels = 1;; labels++) {
        size_t n = strcspn(d, ".");
        if (n == 0 || !letter_digit(d[0]) || !letter_digit(d[n - 1])) return 0;
        for (size_t i = 0; i < n; i++) if (!letter_digit(d[i]) && d[i] != '-') return 0;
        if (!d[n]) return labels >= 2;
        d += n + 1;
    }
}

/* An https URL with a host and nothing a manifest should carry (no
 * credentials, no fragment, no space); read strictly, the host is a name or
 * an IP address. */
static int https_url(const rd *r, const char *u) {
    if (strncmp(u, "https://", 8) != 0) return 0;
    const char *h = u + 8, *e = h;
    while (*e && *e != '/' && *e != '?' && *e != '#') e++;
    if (e == h) return 0;
    for (const char *p = h; p < e; p++) if (*p == '@') return 0;
    for (const char *p = u; *p; p++) if (*p == '#' || *p == ' ' || (unsigned char)*p < 0x21) return 0;
    return !r->strict || host_and_port(h, e);
}

/* A DNS name: labels of letters, digits and `-`, lowercase, at least two. */
static int domain_name(const char *d) {
    size_t n = strlen(d), lab = 0;
    int labels = 1;
    if (n == 0 || n > 253 || d[0] == '.' || d[n - 1] == '.') return 0;
    for (size_t i = 0; i < n; i++) {
        if (d[i] == '.') {
            if (lab == 0 || d[i - 1] == '-') return 0;
            labels++; lab = 0; continue;
        }
        if (!strchr(LOWER_DIGITS_DASH, d[i]) || (lab == 0 && d[i] == '-') || ++lab > 63) return 0;
    }
    return labels >= 2 && d[n - 1] != '-';
}

/* A relative path inside the package: no leading `/`, no `..`, no `\`. */
static int package_path(const char *p) {
    if (!*p || *p == '/' || strchr(p, '\\') || strlen(p) > 200) return 0;
    for (const char *s = p; *s; ) {
        const char *e = strchr(s, '/');
        size_t l = e ? (size_t)(e - s) : strlen(s);
        if (l == 0 || s[0] == '.') return 0;   /* no empty part, no `.`, `..` or hidden file */
        s += l + (e ? 1 : 0);
        if (!e) break;
    }
    return all_of(p, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-/");
}

static int ends_with(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcmp(s + a - b, suf) == 0;
}

/* Walks the object at `obj`, refusing a key outside `keys` (NULL-ended) and a
 * key given twice; for each known key the value's token is in `at`, -1 when
 * absent. */
static int fields(rd *r, int obj, const char *path, const char *const *keys, int *at) {
    int nk = 0;
    while (keys[nk]) at[nk++] = -1;
    if (r->t[obj].type != JSMN_OBJECT)
        return path[0] ? fail(r, "`%s` must be an object", path) : fail(r, "the manifest must be a JSON object");
    int i = obj + 1;
    for (int k = 0; k < r->t[obj].size; k++) {
        int kt = i, vt = i + 1, hit = -1;
        for (int j = 0; j < nk; j++) if (tok_is(r, kt, keys[j])) { hit = j; break; }
        if (hit < 0) {
            char name[48];
            int l = r->t[kt].end - r->t[kt].start;
            snprintf(name, sizeof name, "%.*s", l > 40 ? 40 : l, r->js + r->t[kt].start);
            for (char *c = name; *c; c++) if ((unsigned char)*c < 0x20 || *c == '`') *c = '?';
            return path[0] ? fail(r, "`%s` has a field the schema does not know: `%s`", path, name)
                           : fail(r, "the schema does not know the field `%s`", name);
        }
        if (at[hit] >= 0)
            return path[0] ? fail(r, "`%s.%s` is given twice", path, keys[hit])
                           : fail(r, "`%s` is given twice", keys[hit]);
        at[hit] = vt;
        i = skip(r, vt);
    }
    return 0;
}

static int need(rd *r, int at, const char *path) {
    return at < 0 ? fail(r, "`%s` is required", path) : 0;
}

/* An array of at most `max` elements at `at`, its first element's token in *first. */
static int array(rd *r, int at, const char *path, int max, int *first) {
    if (r->t[at].type != JSMN_ARRAY) return fail(r, "`%s` must be an array", path);
    if (r->t[at].size > max) return fail(r, "`%s` may hold at most %d entries", path, max);
    *first = at + 1;
    return 0;
}

static int boolean(rd *r, int at, const char *path, int *out) {
    if (r->t[at].type == JSMN_PRIMITIVE) {
        int l = r->t[at].end - r->t[at].start;
        const char *s = r->js + r->t[at].start;
        if (l == 4 && memcmp(s, "true", 4) == 0) { *out = 1; return 0; }
        if (l == 5 && memcmp(s, "false", 5) == 0) { *out = 0; return 0; }
    }
    return fail(r, "`%s` must be true or false", path);
}

/* A whole number, 0..max, written without sign, fraction or exponent. */
static int whole(rd *r, int at, const char *path, uint64_t max, uint64_t *out) {
    if (r->t[at].type == JSMN_PRIMITIVE) {
        const char *s = r->js + r->t[at].start;
        int l = r->t[at].end - r->t[at].start;
        uint64_t v = 0;
        int ok = l > 0 && l <= 19 && !(l > 1 && s[0] == '0');
        for (int k = 0; ok && k < l; k++) {
            if (s[k] < '0' || s[k] > '9') ok = 0;
            else v = v * 10 + (uint64_t)(s[k] - '0');
        }
        if (ok && v <= max) { *out = v; return 0; }
    }
    return fail(r, "`%s` must be a whole number from 0 to %llu", path, (unsigned long long)max);
}

static int one_of(rd *r, int at, const char *path, const char *a, const char *b, int *which) {
    if (tok_is(r, at, a)) { *which = 0; return 0; }
    if (tok_is(r, at, b)) { *which = 1; return 0; }
    return fail(r, "`%s` must be \"%s\" or \"%s\"", path, a, b);
}

/* ---- The fields -------------------------------------------------------- */

static int read_developer(rd *r, int at, ocw_manifest *m) {
    static const char *const K[] = { "name", "url", "email", NULL };
    int f[3];
    if (fields(r, at, "developer", K, f)) return -1;
    if (need(r, f[0], "developer.name") || get_text(r, f[0], "developer.name", 64, 0, &m->dev_name)) return -1;
    if (f[1] < 0 && f[2] < 0) return fail(r, "`developer` needs a `url` or an `email`");
    if (f[1] >= 0) {
        if (get_text(r, f[1], "developer.url", 200, 0, &m->dev_url)) return -1;
        if (!https_url(r, m->dev_url)) return fail(r, "`developer.url` must be an https address");
    }
    if (f[2] >= 0) {
        if (get_text(r, f[2], "developer.email", 254, 0, &m->dev_email)) return -1;
        const char *at_sign = strchr(m->dev_email, '@');
        if (!at_sign || at_sign == m->dev_email || strchr(at_sign + 1, '@') || strchr(m->dev_email, ' ') ||
            !strchr(at_sign + 1, '.') || (r->strict && !email_domain(at_sign + 1)))
            return fail(r, "`developer.email` must be an email address");
    }
    return 0;
}

/* A list of scopes at `at`, named `path` in what is said of it, normalized
 * into *out. A bot's list (`user` 0) may not hold a user token's scope; a
 * person's (`user` 1) may hold any. */
static int read_scope_list(rd *r, int at, const char *path, int user, char **out) {
    int e = 0;
    char list[1024] = "", item[64];
    size_t used = 0;
    if (array(r, at, path, OCW_SCOPES_MAX, &e)) return -1;
    for (int k = 0; k < r->t[at].size; k++, e = skip(r, e)) {
        snprintf(item, sizeof item, "%s[%d]", path, k);
        if (r->t[e].type != JSMN_STRING) return fail(r, "`%s` must be a string", item);
        const char *s = r->js + r->t[e].start;
        size_t l = (size_t)(r->t[e].end - r->t[e].start);
        if (!ocw_scope_find(s, l))
            return fail(r, "`%s` is not a scope: \"%.*s\"", item, (int)(l > 40 ? 40 : l), s);
        char one[64];
        snprintf(one, sizeof one, "%.*s", (int)l, s);
        if (!user && ocw_scope_user_only(s, l))
            return fail(r, "`%s` is \"%s\", which only a person grants: ask for it under `oauth_config.scopes.user`",
                        item, one);
        if (ocw_scopes_has(list, one)) return fail(r, "`%s` repeats \"%s\"", item, one);
        if (used + l + 2 >= sizeof list) return fail(r, "`%s` is too long", path);
        used += (size_t)snprintf(list + used, sizeof list - used, "%s%s", used ? " " : "", one);
    }
    char norm[1024];
    if (ocw_scopes_normalize(list, used, norm, sizeof norm) != 0) return fail(r, "`%s` could not be read", path);
    *out = strdup(norm);
    return *out ? 0 : fail(r, "out of memory");
}

static int read_scopes(rd *r, int at, ocw_manifest *m) { return read_scope_list(r, at, "scopes", 0, &m->scopes); }

/* `oauth_config`: `scopes`, and in it `user`, the scopes an app asks of the
 * person who approves it, as the chat platform's manifest names them. */
static int read_oauth_config(rd *r, int at, ocw_manifest *m) {
    static const char *const K[] = { "scopes", NULL }, *const S[] = { "user", NULL };
    int f[1], g[1];
    if (fields(r, at, "oauth_config", K, f)) return -1;
    if (need(r, f[0], "oauth_config.scopes") || fields(r, f[0], "oauth_config.scopes", S, g)) return -1;
    if (need(r, g[0], "oauth_config.scopes.user")) return -1;
    return read_scope_list(r, g[0], "oauth_config.scopes.user", 1, &m->user_scopes);
}

static int has_scope(const ocw_manifest *m, const char *s) { return ocw_scopes_has(m->scopes ? m->scopes : "", s); }

static int read_commands(rd *r, int at, ocw_manifest *m) {
    static const char *const K[] = { "name", "description", "usage_hint", "scope", NULL };
    int e = 0;
    char path[48];
    if (array(r, at, "commands", OCW_APP_MAX_COMMANDS, &e)) return -1;
    for (int k = 0; k < r->t[at].size; k++, e = skip(r, e)) {
        ocw_app_command *c = &m->commands[m->n_commands++];
        int f[4];
        snprintf(path, sizeof path, "commands[%d]", k);
        if (fields(r, e, path, K, f)) return -1;
        snprintf(path, sizeof path, "commands[%d].name", k);
        if (need(r, f[0], path) || get_text(r, f[0], path, 32, 0, &c->name)) return -1;
        if (!all_of(c->name, "abcdefghijklmnopqrstuvwxyz0123456789-_"))
            return fail(r, "`%s` may hold only lowercase letters, digits, `-` and `_`", path);
        for (int j = 0; j < m->n_commands - 1; j++)
            if (strcmp(m->commands[j].name, c->name) == 0) return fail(r, "`%s` repeats \"/%s\"", path, c->name);
        snprintf(path, sizeof path, "commands[%d].description", k);
        if (need(r, f[1], path) || get_text(r, f[1], path, 100, 0, &c->description)) return -1;
        snprintf(path, sizeof path, "commands[%d].usage_hint", k);
        if (f[2] >= 0 ? get_text(r, f[2], path, 100, 1, &c->usage_hint) : !(c->usage_hint = strdup(""))) return -1;
        snprintf(path, sizeof path, "commands[%d].scope", k);
        if (need(r, f[3], path) || one_of(r, f[3], path, "workspace", "channel", &c->channel)) return -1;
    }
    if (m->n_commands && !has_scope(m, "commands")) return fail(r, "`commands` needs the scope \"commands\"");
    return 0;
}

static int read_shortcuts(rd *r, int at, ocw_manifest *m) {
    static const char *const K[] = { "callback_id", "name", "description", "type", NULL };
    int e = 0;
    char path[48];
    if (array(r, at, "shortcuts", OCW_APP_MAX_SHORTCUTS, &e)) return -1;
    for (int k = 0; k < r->t[at].size; k++, e = skip(r, e)) {
        ocw_app_shortcut *s = &m->shortcuts[m->n_shortcuts++];
        int f[4];
        snprintf(path, sizeof path, "shortcuts[%d]", k);
        if (fields(r, e, path, K, f)) return -1;
        snprintf(path, sizeof path, "shortcuts[%d].callback_id", k);
        if (need(r, f[0], path) || get_text(r, f[0], path, 255, 0, &s->callback_id)) return -1;
        for (int j = 0; j < m->n_shortcuts - 1; j++)
            if (strcmp(m->shortcuts[j].callback_id, s->callback_id) == 0)
                return fail(r, "`%s` repeats \"%s\"", path, s->callback_id);
        snprintf(path, sizeof path, "shortcuts[%d].name", k);
        if (need(r, f[1], path) || get_text(r, f[1], path, 64, 0, &s->name)) return -1;
        snprintf(path, sizeof path, "shortcuts[%d].description", k);
        if (need(r, f[2], path) || get_text(r, f[2], path, 150, 0, &s->description)) return -1;
        snprintf(path, sizeof path, "shortcuts[%d].type", k);
        if (need(r, f[3], path) || one_of(r, f[3], path, "global", "message", &s->message)) return -1;
    }
    if (m->n_shortcuts && !has_scope(m, "commands")) return fail(r, "`shortcuts` needs the scope \"commands\"");
    return 0;
}

static int read_events(rd *r, int at, ocw_manifest *m) {
    int e = 0;
    char path[32];
    if (array(r, at, "events", OCW_APP_MAX_EVENTS, &e)) return -1;
    for (int k = 0; k < r->t[at].size; k++, e = skip(r, e)) {
        snprintf(path, sizeof path, "events[%d]", k);
        char *ev = NULL;
        if (get_text(r, e, path, 40, 0, &ev)) return -1;
        m->events[m->n_events++] = ev;
        int i = event_index(ev);
        if (i < 0) return fail(r, "`%s` is not an event: \"%s\"", path, ev);
        for (int j = 0; j < m->n_events - 1; j++)
            if (strcmp(m->events[j], ev) == 0) return fail(r, "`%s` repeats \"%s\"", path, ev);
        if (!ocw_app_event_allowed(ev, 0, m->scopes)) {
            const char *s = EVENTS[i].pub ? EVENTS[i].pub : EVENTS[i].priv ? EVENTS[i].priv : EVENTS[i].dm;
            return fail(r, "`%s` needs the scope \"%s\"%s", path, s,
                        EVENTS[i].pub && EVENTS[i].priv && strcmp(EVENTS[i].pub, EVENTS[i].priv) ? " or another of its kind" : "");
        }
    }
    return 0;
}

static int read_urls(rd *r, int at, ocw_manifest *m) {
    static const char *const K[] = { "events", "interactivity", "commands", "redirect", NULL };
    int f[4];
    char path[40];
    char **one[3] = { &m->url_events, &m->url_interactivity, &m->url_commands };
    if (fields(r, at, "urls", K, f)) return -1;
    for (int k = 0; k < 3; k++) {
        if (f[k] < 0) continue;
        snprintf(path, sizeof path, "urls.%s", K[k]);
        if (get_text(r, f[k], path, 500, 0, one[k])) return -1;
        if (!https_url(r, *one[k])) return fail(r, "`%s` must be an https address", path);
    }
    if (f[3] >= 0) {
        int e = 0;
        if (array(r, f[3], "urls.redirect", OCW_APP_MAX_REDIRECTS, &e)) return -1;
        for (int k = 0; k < r->t[f[3]].size; k++, e = skip(r, e)) {
            snprintf(path, sizeof path, "urls.redirect[%d]", k);
            char *u = NULL;
            if (get_text(r, e, path, 500, 0, &u)) return -1;
            m->redirects[m->n_redirects++] = u;
            if (!https_url(r, u) || strchr(u, '?')) return fail(r, "`%s` must be an https address without a query", path);
        }
    }
    return 0;
}

static int read_hosts(rd *r, int at, ocw_manifest *m) {
    int e = 0;
    char path[40];
    if (array(r, at, "outbound_hosts", OCW_APP_MAX_HOSTS, &e)) return -1;
    for (int k = 0; k < r->t[at].size; k++, e = skip(r, e)) {
        snprintf(path, sizeof path, "outbound_hosts[%d]", k);
        char *h = NULL;
        if (get_text(r, e, path, 255, 0, &h)) return -1;
        m->hosts[m->n_hosts++] = h;
        const char *d = strncmp(h, "*.", 2) == 0 ? h + 2 : h;
        if (!domain_name(d)) return fail(r, "`%s` must be a host name, or `*.` and a domain, in lowercase", path);
    }
    return 0;
}

static int read_secrets(rd *r, int at, ocw_manifest *m) {
    static const char *const K[] = { "name", "description", NULL };
    int e = 0;
    char path[40];
    if (array(r, at, "secrets", OCW_APP_MAX_SECRETS, &e)) return -1;
    for (int k = 0; k < r->t[at].size; k++, e = skip(r, e)) {
        ocw_app_secret *s = &m->secrets[m->n_secrets++];
        int f[2];
        snprintf(path, sizeof path, "secrets[%d]", k);
        if (fields(r, e, path, K, f)) return -1;
        snprintf(path, sizeof path, "secrets[%d].name", k);
        if (need(r, f[0], path) || get_text(r, f[0], path, 64, 0, &s->name)) return -1;
        if (!all_of(s->name, "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_"))
            return fail(r, "`%s` may hold only capital letters, digits and `_`", path);
        for (int j = 0; j < m->n_secrets - 1; j++)
            if (strcmp(m->secrets[j].name, s->name) == 0) return fail(r, "`%s` repeats \"%s\"", path, s->name);
        snprintf(path, sizeof path, "secrets[%d].description", k);
        if (need(r, f[1], path) || get_text(r, f[1], path, 200, 0, &s->description)) return -1;
    }
    return 0;
}

static int read_schedules(rd *r, int at, ocw_manifest *m) {
    static const char *const K[] = { "name", "every", "cron", NULL };
    int e = 0;
    char path[40];
    if (array(r, at, "schedules", OCW_APP_MAX_SCHEDULES, &e)) return -1;
    for (int k = 0; k < r->t[at].size; k++, e = skip(r, e)) {
        ocw_app_schedule *s = &m->schedules[m->n_schedules++];
        int f[3];
        snprintf(path, sizeof path, "schedules[%d]", k);
        if (fields(r, e, path, K, f)) return -1;
        snprintf(path, sizeof path, "schedules[%d].name", k);
        if (need(r, f[0], path) || get_text(r, f[0], path, 64, 0, &s->name)) return -1;
        if (!all_of(s->name, LOWER_DIGITS_DASH "_"))
            return fail(r, "`%s` may hold only lowercase letters, digits, `-` and `_`", path);
        for (int j = 0; j < m->n_schedules - 1; j++)
            if (strcmp(m->schedules[j].name, s->name) == 0) return fail(r, "`%s` repeats \"%s\"", path, s->name);
        if ((f[1] < 0) == (f[2] < 0))
            return fail(r, "`schedules[%d]` needs exactly one of `every` and `cron`", k);
        if (f[1] >= 0) {
            uint64_t v = 0;
            snprintf(path, sizeof path, "schedules[%d].every", k);
            if (whole(r, f[1], path, 366u * 86400u, &v)) return -1;
            if (v < OCW_APP_SCHEDULE_MIN_S) return fail(r, "`%s` must be at least %u seconds", path, OCW_APP_SCHEDULE_MIN_S);
            s->every_s = (uint32_t)v;
        } else {
            snprintf(path, sizeof path, "schedules[%d].cron", k);
            if (get_text(r, f[2], path, 100, 0, &s->cron)) return -1;
            if (!ocw_cron_valid(s->cron))
                return fail(r, "`%s` must be five fields: minute hour day month weekday", path);
        }
    }
    return 0;
}

static int read_providers(rd *r, int at, ocw_manifest *m) {
    static const char *const K[] = { "id", "name", "authorize_url", "token_url", "scopes", NULL };
    int e = 0;
    char path[48];
    if (array(r, at, "auth_providers", OCW_APP_MAX_PROVIDERS, &e)) return -1;
    for (int k = 0; k < r->t[at].size; k++, e = skip(r, e)) {
        ocw_app_provider *p = &m->providers[m->n_providers++];
        int f[5];
        snprintf(path, sizeof path, "auth_providers[%d]", k);
        if (fields(r, e, path, K, f)) return -1;
        snprintf(path, sizeof path, "auth_providers[%d].id", k);
        if (need(r, f[0], path) || get_text(r, f[0], path, OCW_APP_ID_MAX, 0, &p->id)) return -1;
        if (!all_of(p->id, LOWER_DIGITS_DASH)) return fail(r, "`%s` may hold only lowercase letters, digits and `-`", path);
        for (int j = 0; j < m->n_providers - 1; j++)
            if (strcmp(m->providers[j].id, p->id) == 0) return fail(r, "`%s` repeats \"%s\"", path, p->id);
        snprintf(path, sizeof path, "auth_providers[%d].name", k);
        if (need(r, f[1], path) || get_text(r, f[1], path, 64, 0, &p->name)) return -1;
        snprintf(path, sizeof path, "auth_providers[%d].authorize_url", k);
        if (need(r, f[2], path) || get_text(r, f[2], path, 500, 0, &p->authorize_url)) return -1;
        if (!https_url(r, p->authorize_url)) return fail(r, "`%s` must be an https address", path);
        snprintf(path, sizeof path, "auth_providers[%d].token_url", k);
        if (need(r, f[3], path) || get_text(r, f[3], path, 500, 0, &p->token_url)) return -1;
        if (!https_url(r, p->token_url)) return fail(r, "`%s` must be an https address", path);
        char list[512] = "";
        size_t used = 0;
        if (f[4] >= 0) {
            int s = 0;
            snprintf(path, sizeof path, "auth_providers[%d].scopes", k);
            if (array(r, f[4], path, 32, &s)) return -1;
            for (int j = 0; j < r->t[f[4]].size; j++, s = skip(r, s)) {
                char *one = NULL;
                snprintf(path, sizeof path, "auth_providers[%d].scopes[%d]", k, j);
                if (get_text(r, s, path, 100, 0, &one)) return -1;
                int bad = strchr(one, ' ') != NULL || used + strlen(one) + 2 >= sizeof list;
                if (!bad) used += (size_t)snprintf(list + used, sizeof list - used, "%s%s", used ? " " : "", one);
                free(one);
                if (bad) return fail(r, "`%s` must be one word, and the list short", path);
            }
        }
        if (!(p->scopes = strdup(list))) return fail(r, "out of memory");
    }
    return 0;
}

static int read_domains(rd *r, int at, ocw_manifest *m) {
    int e = 0;
    char path[40];
    if (array(r, at, "unfurl_domains", OCW_APP_MAX_DOMAINS, &e)) return -1;
    for (int k = 0; k < r->t[at].size; k++, e = skip(r, e)) {
        snprintf(path, sizeof path, "unfurl_domains[%d]", k);
        char *d = NULL;
        if (get_text(r, e, path, 253, 0, &d)) return -1;
        m->domains[m->n_domains++] = d;
        if (!domain_name(d)) return fail(r, "`%s` must be a domain name, in lowercase", path);
    }
    if (m->n_domains && !has_scope(m, "links:read")) return fail(r, "`unfurl_domains` needs the scope \"links:read\"");
    return 0;
}

/* A version as MAJOR.MINOR.PATCH, each a number without a leading zero. */
static int semver(const char *v) {
    int parts = 0;
    const char *p = v;
    for (;;) {
        const char *s = p;
        while (*p >= '0' && *p <= '9') p++;
        if (p == s || p - s > 9 || (p - s > 1 && *s == '0')) return 0;
        parts++;
        if (*p == '\0') return parts == 3;
        if (*p != '.' || parts == 3) return 0;
        p++;
    }
}

enum {
    F_SCHEMA, F_ID, F_NAME, F_DESCRIPTION, F_ICON, F_VERSION, F_DEVELOPER, F_TYPE, F_SCOPES, F_COMMANDS,
    F_SHORTCUTS, F_EVENTS, F_DELIVERY, F_URLS, F_ENTRY, F_HOSTS, F_SECRETS, F_SCHEDULES, F_INBOUND,
    F_PROVIDERS, F_DOMAINS, F_BLOCKS, F_ROTATION, F_OAUTH, F_N
};
static const char *const TOP[F_N + 1] = {
    "schema", "id", "name", "description", "icon", "version", "developer", "type", "scopes", "commands",
    "shortcuts", "events", "delivery", "urls", "entry", "outbound_hosts", "secrets", "schedules",
    "inbound_webhook", "auth_providers", "unfurl_domains", "blocks", "token_rotation", "oauth_config", NULL
};

static int read_all(rd *r, ocw_manifest *m) {
    int f[F_N];
    if (fields(r, 0, "", TOP, f)) return -1;
    uint64_t schema = 0;
    if (need(r, f[F_SCHEMA], "schema") || whole(r, f[F_SCHEMA], "schema", 1000, &schema)) return -1;
    if (schema != OCW_MANIFEST_SCHEMA)
        return fail(r, "`schema` is %llu; this daemon reads version %d", (unsigned long long)schema, OCW_MANIFEST_SCHEMA);
    m->schema = (int)schema;

    if (need(r, f[F_ID], "id") || get_text(r, f[F_ID], "id", OCW_APP_ID_MAX, 0, &m->id)) return -1;
    if (strlen(m->id) < 2 || !all_of(m->id, LOWER_DIGITS_DASH) || m->id[0] == '-')
        return fail(r, "`id` must be 2 to 32 lowercase letters, digits and `-`, starting with a letter or digit");
    if (need(r, f[F_NAME], "name") || get_text(r, f[F_NAME], "name", 64, 0, &m->name)) return -1;
    if (need(r, f[F_DESCRIPTION], "description") ||
        get_text(r, f[F_DESCRIPTION], "description", 500, 0, &m->description)) return -1;
    if (f[F_ICON] >= 0) {
        if (get_text(r, f[F_ICON], "icon", 200, 0, &m->icon)) return -1;
        if (!package_path(m->icon) || !ends_with(m->icon, ".png"))
            return fail(r, "`icon` must be the path of a .png file inside the package");
    }
    if (need(r, f[F_VERSION], "version") || get_text(r, f[F_VERSION], "version", 32, 0, &m->version)) return -1;
    if (!semver(m->version)) return fail(r, "`version` must be MAJOR.MINOR.PATCH, as 1.4.0");
    if (need(r, f[F_DEVELOPER], "developer") || read_developer(r, f[F_DEVELOPER], m)) return -1;
    int inws = 0;
    if (need(r, f[F_TYPE], "type") || one_of(r, f[F_TYPE], "type", "external", "in-workspace", &inws)) return -1;
    m->type = inws ? OCW_APP_IN_WORKSPACE : OCW_APP_EXTERNAL;
    if (need(r, f[F_SCOPES], "scopes") || read_scopes(r, f[F_SCOPES], m)) return -1;
    if (f[F_COMMANDS] >= 0 && read_commands(r, f[F_COMMANDS], m)) return -1;
    if (f[F_SHORTCUTS] >= 0 && read_shortcuts(r, f[F_SHORTCUTS], m)) return -1;
    if (f[F_EVENTS] >= 0 && read_events(r, f[F_EVENTS], m)) return -1;
    if (f[F_URLS] >= 0 && read_urls(r, f[F_URLS], m)) return -1;
    if (f[F_HOSTS] >= 0 && read_hosts(r, f[F_HOSTS], m)) return -1;
    if (f[F_SECRETS] >= 0 && read_secrets(r, f[F_SECRETS], m)) return -1;
    if (f[F_SCHEDULES] >= 0 && read_schedules(r, f[F_SCHEDULES], m)) return -1;
    if (f[F_INBOUND] >= 0 && boolean(r, f[F_INBOUND], "inbound_webhook", &m->inbound_webhook)) return -1;
    if (f[F_PROVIDERS] >= 0 && read_providers(r, f[F_PROVIDERS], m)) return -1;
    if (f[F_DOMAINS] >= 0 && read_domains(r, f[F_DOMAINS], m)) return -1;
    if (f[F_ROTATION] >= 0 && boolean(r, f[F_ROTATION], "token_rotation", &m->token_rotation)) return -1;
    if (f[F_OAUTH] >= 0) { if (read_oauth_config(r, f[F_OAUTH], m)) return -1; }
    else if (!(m->user_scopes = strdup(""))) return fail(r, "out of memory");
    if (f[F_BLOCKS] >= 0) {
        if (get_text(r, f[F_BLOCKS], "blocks", 7, 0, &m->blocks)) return -1;
        const char *b = m->blocks;
        if (strlen(b) != 7 || b[4] != '-' || !all_of((char[]){ b[0], b[1], b[2], b[3], b[5], b[6], 0 }, "0123456789") ||
            ((b[5] - '0') * 10 + (b[6] - '0')) < 1 || ((b[5] - '0') * 10 + (b[6] - '0')) > 12)
            return fail(r, "`blocks` must be a spec version, YYYY-MM");
    }

    if (m->type != OCW_APP_EXTERNAL && f[F_ROTATION] >= 0) return fail(r, "`token_rotation` is for an external app only");
    /* A person approves a user token at the OAuth page, which only an
     * external app's install goes through (APPS.md §9.2). */
    if (m->type != OCW_APP_EXTERNAL && f[F_OAUTH] >= 0) return fail(r, "`oauth_config` is for an external app only");
    if (m->type == OCW_APP_EXTERNAL) {
        static const int INWS_ONLY[] = { F_ENTRY, F_HOSTS, F_SCHEDULES, F_INBOUND };
        for (size_t k = 0; k < sizeof INWS_ONLY / sizeof *INWS_ONLY; k++)
            if (f[INWS_ONLY[k]] >= 0) return fail(r, "`%s` is for an in-workspace app only", TOP[INWS_ONLY[k]]);
        int sock = 0;
        if (need(r, f[F_DELIVERY], "delivery") || one_of(r, f[F_DELIVERY], "delivery", "http", "socket", &sock)) return -1;
        m->delivery = sock ? OCW_DELIVERY_SOCKET : OCW_DELIVERY_HTTP;
        if (sock) {
            if (m->url_events || m->url_interactivity || m->url_commands)
                return fail(r, "`urls` may hold only `redirect` with socket delivery");
        } else {
            if (m->n_events && !m->url_events) return fail(r, "`urls.events` is required for `events` with http delivery");
            if (m->n_commands && !m->url_commands)
                return fail(r, "`urls.commands` is required for `commands` with http delivery");
            if (m->n_shortcuts && !m->url_interactivity)
                return fail(r, "`urls.interactivity` is required for `shortcuts` with http delivery");
        }
    } else {
        if (f[F_DELIVERY] >= 0) return fail(r, "`delivery` is for an external app only");
        if (f[F_URLS] >= 0) return fail(r, "`urls` is for an external app only");
        if (need(r, f[F_ENTRY], "entry") || get_text(r, f[F_ENTRY], "entry", 200, 0, &m->entry)) return -1;
        if (!package_path(m->entry) || !(ends_with(m->entry, ".js") || ends_with(m->entry, ".py") || ends_with(m->entry, ".wasm")))
            return fail(r, "`entry` must be the path of a .js, .py or .wasm file inside the package");
    }
    return 0;
}

static int read_manifest(const char *js, size_t len, int strict, ocw_manifest *m, char *err, size_t errcap) {
    static char scratch[OCW_MANIFEST_ERR_MAX];
    memset(m, 0, sizeof *m);
    rd r = { js, NULL, 0, err ? err : scratch, err ? errcap : sizeof scratch, strict };
    if (r.errcap) r.err[0] = '\0';
    if (!js || len == 0) return fail(&r, "the manifest is empty");
    if (len > OCW_MANIFEST_MAX_BYTES) return fail(&r, "the manifest is larger than %u KiB", OCW_MANIFEST_MAX_BYTES / 1024);
    if (memchr(js, 0, len) || (strict && !is_json(js, len))) return fail(&r, "the manifest is not JSON");
    unsigned cap = 512;
    jsmn_parser p;
    int n;
    for (;;) {
        jsmntok_t *t = realloc(r.t, cap * sizeof *t);
        if (!t) { free(r.t); return fail(&r, "out of memory"); }
        r.t = t;
        jsmn_init(&p);
        n = jsmn_parse(&p, js, len, r.t, cap);
        if (n == JSMN_ERROR_NOMEM && cap < 16384) { cap *= 4; continue; }
        break;
    }
    if (n <= 0 || well_formed(r.t, n, 0, 0) != n) { free(r.t); return fail(&r, "the manifest is not JSON"); }
    r.n = n;
    /* Nothing after the one value but white space. */
    for (size_t k = (size_t)r.t[0].end; k < len; k++)
        if (!strchr(" \t\r\n", js[k])) { free(r.t); return fail(&r, "the manifest is not JSON"); }
    int rc = read_all(&r, m);
    free(r.t);
    if (rc != 0) ocw_manifest_free(m);
    return rc;
}

int ocw_manifest_check(const char *js, size_t len, ocw_manifest *m, char *err, size_t errcap) {
    return read_manifest(js, len, 1, m, err, errcap);
}

int ocw_manifest_parse(const char *js, size_t len, ocw_manifest *m, char *err, size_t errcap) {
    return read_manifest(js, len, 0, m, err, errcap);
}

void ocw_manifest_free(ocw_manifest *m) {
    if (!m) return;
    free(m->id); free(m->name); free(m->description); free(m->icon); free(m->version);
    free(m->dev_name); free(m->dev_url); free(m->dev_email); free(m->scopes); free(m->user_scopes);
    for (int i = 0; i < m->n_commands; i++) {
        free(m->commands[i].name); free(m->commands[i].description); free(m->commands[i].usage_hint);
    }
    for (int i = 0; i < m->n_shortcuts; i++) {
        free(m->shortcuts[i].callback_id); free(m->shortcuts[i].name); free(m->shortcuts[i].description);
    }
    for (int i = 0; i < m->n_events; i++) free(m->events[i]);
    free(m->url_events); free(m->url_interactivity); free(m->url_commands);
    for (int i = 0; i < m->n_redirects; i++) free(m->redirects[i]);
    free(m->entry);
    for (int i = 0; i < m->n_hosts; i++) free(m->hosts[i]);
    for (int i = 0; i < m->n_secrets; i++) { free(m->secrets[i].name); free(m->secrets[i].description); }
    for (int i = 0; i < m->n_schedules; i++) { free(m->schedules[i].name); free(m->schedules[i].cron); }
    for (int i = 0; i < m->n_providers; i++) {
        free(m->providers[i].id); free(m->providers[i].name); free(m->providers[i].authorize_url);
        free(m->providers[i].token_url); free(m->providers[i].scopes);
    }
    for (int i = 0; i < m->n_domains; i++) free(m->domains[i]);
    free(m->blocks);
    memset(m, 0, sizeof *m);
}
