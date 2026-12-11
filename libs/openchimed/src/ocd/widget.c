/* The web widget's pure parts (widget.h). */
#include "ocd/widget.h"
#include "oct/json.h"

#include <mbedtls/sha256.h>
#include <stdlib.h>
#include <string.h>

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
        } else if (!strcmp(type, "message") || !strcmp(type, "auth")) {
            int msg = type[0] == 'm';
            char *buf = malloc(OCD_WIDGET_BODY_MAX + 1);
            if (buf && oct_json_get_str(&d, 0, msg ? "text" : "token", buf, OCD_WIDGET_BODY_MAX + 1) == 0 &&
                (!msg || (!blank(buf) && chars(buf) <= OCD_WIDGET_TEXT_MAX))) {
                *out = buf;
                buf = NULL;
                kind = msg ? OCD_WIDGET_MESSAGE : OCD_WIDGET_AUTH;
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
