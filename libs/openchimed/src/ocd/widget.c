/* The web widget's pure parts (widget.h). */
#include "ocd/widget.h"
#include "oct/json.h"

#include <mbedtls/sha256.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int ocd_widget_origin_allowed(const char *list, const char *origin, size_t n) {
    if (!list || !origin || !n) return 0;
    const char *p = list;
    while (*p) {
        while (*p == ' ' || *p == ',' || *p == '\t') p++;
        const char *e = p;
        while (*e && *e != ' ' && *e != ',' && *e != '\t') e++;
        if ((size_t)(e - p) == n && memcmp(p, origin, n) == 0) return 1;
        p = e;
    }
    return 0;
}

/* Characters in UTF-8 text: its bytes that start one. */
static size_t chars(const char *s) {
    size_t c = 0;
    for (; *s; s++) if (((unsigned char)*s & 0xC0) != 0x80) c++;
    return c;
}

static int blank(const char *s) {
    for (; *s; s++) if (*s != ' ' && *s != '\t' && *s != '\n' && *s != '\r') return 0;
    return 1;
}

int ocd_widget_parse_frame(const char *js, size_t n, char **out) {
    *out = NULL;
    if (!js || n == 0 || n > OCD_WIDGET_BODY_MAX) return OCD_WIDGET_BAD;
    oct_json d;
    if (oct_json_parse(&d, js, n) != 0) return OCD_WIDGET_BAD;
    int kind = OCD_WIDGET_BAD;
    char type[16];
    if (d.n > 0 && d.t[0].type == JSMN_OBJECT && oct_json_get_str(&d, 0, "type", type, sizeof type) == 0) {
        if (!strcmp(type, "typing")) {
            kind = OCD_WIDGET_TYPING;
        } else if (!strcmp(type, "message") || !strcmp(type, "auth") || !strcmp(type, "email")) {
            int msg = type[0] == 'm', mail = type[0] == 'e';
            char *buf = malloc(OCD_WIDGET_BODY_MAX + 1);
            if (buf && oct_json_get_str(&d, 0, msg ? "text" : mail ? "email" : "token", buf, OCD_WIDGET_BODY_MAX + 1) == 0 &&
                (!msg || (!blank(buf) && chars(buf) <= OCD_WIDGET_TEXT_MAX)) && (!mail || ocd_widget_email_ok(buf))) {
                *out = buf;
                buf = NULL;
                kind = msg ? OCD_WIDGET_MESSAGE : mail ? OCD_WIDGET_EMAIL : OCD_WIDGET_AUTH;
            }
            free(buf);
        }
    }
    oct_json_free(&d);
    return kind;
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int ocd_widget_token_parse(const char *s, size_t n, uint8_t out[32]) {
    if (!s) return -1;
    if (n >= 7 && (memcmp(s, "Bearer ", 7) == 0 || memcmp(s, "bearer ", 7) == 0)) { s += 7; n -= 7; }
    while (n && s[n - 1] == ' ') n--;
    if (n != 64) return -1;
    for (size_t i = 0; i < 32; i++) {
        int hi = hexval(s[2 * i]), lo = hexval(s[2 * i + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (uint8_t)(hi << 4 | lo);
    }
    return 0;
}

void ocd_widget_token_hex(const uint8_t tok[32], char out[65]) {
    static const char HX[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; i++) { out[2 * i] = HX[tok[i] >> 4]; out[2 * i + 1] = HX[tok[i] & 15]; }
    out[64] = '\0';
}

void ocd_widget_token_hash(const uint8_t tok[32], uint8_t out[32]) {
    mbedtls_sha256(tok, 32, out, 0);
}

int ocd_widget_query_after(const char *path, size_t n, uint64_t *after) {
    *after = 0;
    const char *q = memchr(path, '?', n);
    if (!q) return 0;
    const char *end = path + n;
    for (const char *p = q + 1; p < end;) {
        const char *amp = memchr(p, '&', (size_t)(end - p));
        const char *e = amp ? amp : end;
        if (e - p > 6 && memcmp(p, "after=", 6) == 0) {
            uint64_t v = 0;
            for (const char *c = p + 6; c < e; c++) {
                if (*c < '0' || *c > '9' || v > (UINT64_MAX - 9) / 10) return -1;
                v = v * 10 + (uint64_t)(*c - '0');
            }
            *after = v;
        }
        p = amp ? amp + 1 : end;
    }
    return 0;
}

int ocd_widget_route(const char *path, size_t n) {
    static const struct { const char *name; int r; } R[] = {
        { "session", OCD_WIDGET_R_SESSION }, { "send", OCD_WIDGET_R_SEND },
        { "poll", OCD_WIDGET_R_POLL }, { "ws", OCD_WIDGET_R_WS },
    };
    size_t pl = sizeof OCD_WIDGET_PREFIX - 1;
    if (n < pl || memcmp(path, OCD_WIDGET_PREFIX, pl) != 0) return OCD_WIDGET_R_NONE;
    const char *q = memchr(path, '?', n);
    size_t len = (q ? (size_t)(q - path) : n) - pl;
    for (size_t i = 0; i < sizeof R / sizeof R[0]; i++)
        if (strlen(R[i].name) == len && memcmp(path + pl, R[i].name, len) == 0) return R[i].r;
    return OCD_WIDGET_R_NONE;
}

int ocd_widget_email_ok(const char *s) {
    size_t n = strlen(s);
    const char *at = strchr(s, '@');
    if (n > 254 || !at || at == s || strchr(at + 1, '@')) return 0;
    const char *dot = strrchr(at, '.');
    if (!dot || dot == at + 1 || !dot[1] || at[1] == '.' || strstr(at, "..")) return 0;
    for (const char *p = s; *p; p++)
        if ((unsigned char)*p <= ' ' || *p == 0x7F || strchr("<>()[],;:\\\"`", *p)) return 0;
    return 1;
}

/* A day of the week at *p ("Mon"), past it; -1 when it is none. */
static int day_of(const char **p) {
    static const char D[7][4] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    for (int d = 0; d < 7; d++) if (!strncmp(*p, D[d], 3)) { *p += 3; return d; }
    return -1;
}

/* A time of day at *p ("09:00", to "24:00"), past it, in minutes; or -1. */
static int time_at(const char **p) {
    const char *s = *p;
    for (int i = 0; i < 5; i++) if (i == 2 ? s[i] != ':' : (s[i] < '0' || s[i] > '9')) return -1;
    int h = (s[0] - '0') * 10 + s[1] - '0', m = (s[3] - '0') * 10 + s[4] - '0';
    if (m > 59 || h * 60 + m > 24 * 60) return -1;
    *p += 5;
    return h * 60 + m;
}

int ocd_widget_open_at(const char *hours, uint64_t now_ms, uint64_t *next_ms) {
    if (next_ms) *next_ms = 0;
    const char *p = hours ? hours : "";
    while (*p == ' ') p++;
    if (!*p) return 1;
    time_t now = (time_t)(now_ms / 1000), best = 0;
    struct tm lt;
    tzset();
    if (!localtime_r(&now, &lt)) return 1;
    int open = 0;
    for (;;) {
        while (*p == ' ') p++;
        int from = day_of(&p), to = from;
        if (from < 0) return -1;
        if (*p == '-') { p++; to = day_of(&p); if (to < 0) return -1; }
        if (*p != ' ') return -1;
        while (*p == ' ') p++;
        int s = time_at(&p);
        if (s < 0 || *p++ != '-') return -1;
        int e = time_at(&p);
        if (e <= s) return -1;
        while (*p == ' ') p++;
        if (*p && *p != ',') return -1;
        /* Today and the week after it: each day's opening and closing as the
         * clock on the wall says them, whichever side of a clock change. */
        for (int k = 0; k <= 7; k++) {
            int day = (lt.tm_wday + k) % 7;
            if ((day - from + 7) % 7 > (to - from + 7) % 7) continue;
            struct tm a = lt, b = lt;
            a.tm_mday += k; a.tm_hour = s / 60; a.tm_min = s % 60; a.tm_sec = 0; a.tm_isdst = -1;
            b.tm_mday += k; b.tm_hour = e / 60; b.tm_min = e % 60; b.tm_sec = 0; b.tm_isdst = -1;
            time_t ta = mktime(&a), tb = mktime(&b);
            if (now >= ta && now < tb) open = 1;
            if (ta > now && (!best || ta < best)) best = ta;
        }
        if (!*p) break;
        p++;
    }
    if (!open && next_ms) *next_ms = (uint64_t)best * 1000;
    return open;
}

int ocd_widget_landing(const char *v, const char **pattern) {
    if (pattern) *pattern = NULL;
    if (!v || !strcmp(v, "thread")) return 0;
    if (strncmp(v, "channel:", 8) != 0 || !strstr(v + 8, "{visitor}")) return -1;
    for (const char *p = v + 8; *p; p++) if ((unsigned char)*p <= ' ' || *p == '#' || *p == '@' || *p == 0x7F) return -1;
    char name[OCD_WIDGET_NAME_MAX + 1];
    if (ocd_widget_channel_name(v + 8, "00000000", 0, name, sizeof name) != 0 || strpbrk(name, "{}")) return -1;
    if (pattern) *pattern = v + 8;
    return 1;
}

int ocd_widget_channel_name(const char *pattern, const char *visitor, uint64_t now_ms, char *out, size_t cap) {
    time_t now = (time_t)(now_ms / 1000);
    struct tm lt;
    char date[32];
    tzset();
    if (!localtime_r(&now, &lt) || !strftime(date, sizeof date, "%Y%m%d", &lt)) return -1;
    size_t n = 0;
    for (const char *p = pattern; *p;) {
        const char *put = p;
        size_t len = 1, skip = 1;
        if (!strncmp(p, "{date}", 6)) { put = date; len = strlen(date); skip = 6; }
        else if (!strncmp(p, "{visitor}", 9)) { put = visitor; len = strlen(visitor); skip = 9; }
        if (n + len >= cap) return -1;
        memcpy(out + n, put, len);
        n += len;
        p += skip;
    }
    out[n] = '\0';
    return n ? 0 : -1;
}

/* ---- who a visitor is (WEB-WIDGET.md §3c) ---- */

int ocd_widget_name_ok(const char *s) {
    if (!s) return 0;
    size_t n = strlen(s), blank = 1;
    if (!n || n > OCD_WIDGET_GIVEN_MAX) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch < 0x20 || ch == 0x7f) return 0;
        if (ch != ' ') blank = 0;
    }
    return !blank;
}

int ocd_widget_identify(const char *token, size_t len, const char *jwks, const char *issuer, const char *audience,
                        uint64_t now_s, ocd_idt_claims *out) {
    if (!jwks || !issuer || !*issuer || !audience || !*audience) { memset(out, 0, sizeof *out); return OCD_IDT_FORMAT; }
    return ocd_idtoken_verify_unasked(token, len, jwks, strlen(jwks), issuer, audience, now_s, out);
}

void ocd_widget_subject(const char *issuer, const char *sub, char out[OCD_WIDGET_SUBJECT_LEN + 1]) {
    mbedtls_sha256_context h;
    unsigned char d[32];
    mbedtls_sha256_init(&h);
    mbedtls_sha256_starts(&h, 0);
    mbedtls_sha256_update(&h, (const unsigned char *)issuer, strlen(issuer));
    mbedtls_sha256_update(&h, (const unsigned char *)"\n", 1);
    mbedtls_sha256_update(&h, (const unsigned char *)sub, strlen(sub));
    mbedtls_sha256_finish(&h, d);
    mbedtls_sha256_free(&h);
    int n = snprintf(out, OCD_WIDGET_SUBJECT_LEN + 1, "visitor:");
    for (int i = 0; i < 16; i++) n += snprintf(out + n, (size_t)(OCD_WIDGET_SUBJECT_LEN + 1 - n), "%02x", d[i]);
}

/* `s` as a JSON string, quotes and all, at out[n..]; the new length, or cap when it does not fit. */
static size_t jstr(char *out, size_t cap, size_t n, const char *s) {
    if (n + 1 < cap) out[n++] = '"';
    for (; s && *s && n + 8 < cap; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') { out[n++] = '\\'; out[n++] = (char)ch; }
        else if (ch < 0x20) n += (size_t)snprintf(out + n, cap - n, "\\u%04x", ch);
        else out[n++] = (char)ch;
    }
    if (s && *s) return cap;
    if (n + 1 < cap) out[n++] = '"'; else return cap;
    out[n] = '\0';
    return n;
}

int ocd_widget_vouch_body(char *out, size_t cap, uint64_t visitor, const char *name, const char *email, const char *origin) {
    int k = snprintf(out, cap, "{\"type\":\"widget_visitor\",\"visitor\":\"U%llu\",\"name\":", (unsigned long long)visitor);
    if (k < 0 || (size_t)k >= cap) return -1;
    size_t n = jstr(out, cap, (size_t)k, name ? name : "");
    if (n >= cap || n + 10 >= cap) return -1;
    memcpy(out + n, ",\"email\":", 9); n += 9;
    n = jstr(out, cap, n, email ? email : "");
    if (n >= cap || n + 11 >= cap) return -1;
    memcpy(out + n, ",\"origin\":", 10); n += 10;
    n = jstr(out, cap, n, origin ? origin : "");
    if (n + 2 >= cap) return -1;
    out[n++] = '}';
    out[n] = '\0';
    return (int)n;
}

int ocd_widget_vouched(const char *body, size_t len) {
    if (!body || !len) return 0;
    oct_json d;
    if (oct_json_parse(&d, body, len) != 0) return 0;
    /* The literal true: no string, number or other word says yes. */
    int i = d.n > 0 && d.t[0].type == JSMN_OBJECT ? oct_json_get(&d, 0, "verified") : -1;
    int ok = i >= 0 && d.t[i].type == JSMN_PRIMITIVE && d.t[i].end - d.t[i].start == 4 && !memcmp(body + d.t[i].start, "true", 4);
    oct_json_free(&d);
    return ok;
}
