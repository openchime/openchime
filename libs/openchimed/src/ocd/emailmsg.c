/*
 * An email as the daemon writes it down (emailmsg.h).
 */

#include "ocd/emailmsg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- building fields ------------------------------------------------------------------------ */

static void put(ocd_email_buf *b, const char *s, size_t n) {
    if (b->bad) return;
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->n + n + 1) cap *= 2;
        char *g = realloc(b->p, cap);
        if (!g) { b->bad = 1; return; }
        b->p = g;
        b->cap = cap;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}

void ocd_email_put(ocd_email_buf *b, const char *raw) { put(b, raw, strlen(raw)); }

void ocd_email_put_text(ocd_email_buf *b, const char *s) {
    ocd_email_put(b, "\"");
    for (char e[8]; *s; s++) {
        if (*s == '"' || *s == '\\') snprintf(e, sizeof e, "\\%c", *s);
        else if (*s == '\n') snprintf(e, sizeof e, "\\n");
        else if ((unsigned char)*s < 0x20) snprintf(e, sizeof e, "\\u%04x", (unsigned char)*s);
        else snprintf(e, sizeof e, "%c", *s);
        ocd_email_put(b, e);
    }
    ocd_email_put(b, "\"");
}

void ocd_email_put_num(ocd_email_buf *b, uint64_t v) {
    char t[24];
    put(b, t, (size_t)snprintf(t, sizeof t, "%llu", (unsigned long long)v));
}

void ocd_email_put_name(ocd_email_buf *b, const char *s) {
    int chars = 0, seen = 0;
    put(b, "\"", 1);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; ) {
        size_t len = *p < 0x80 ? 1 : (*p & 0xE0) == 0xC0 ? 2 : (*p & 0xF0) == 0xE0 ? 3 : (*p & 0xF8) == 0xF0 ? 4 : 0;
        size_t have = 1;
        while (have < len && (p[have] & 0xC0) == 0x80) have++;
        if (!len || have < len) { p++; continue; }                     /* not a character: left out */
        /* UTF-16 units, which is how central counts: past the BMP is two. */
        if (chars + (len == 4 ? 2 : 1) > 200) break;
        if (*p < 0x20 || *p == 0x7F || (len == 2 && *p == 0xC2 && p[1] < 0xA0)) { if (seen) { put(b, " ", 1); chars++; } p += len; continue; }
        if (*p == '"' || *p == '\\') put(b, "\\", 1);
        put(b, (const char *)p, len);
        if (*p != ' ') seen = 1;
        chars += len == 4 ? 2 : 1;
        p += len;
    }
    if (!seen) put(b, "someone", 7);
    put(b, "\"", 1);
}

int ocd_email_address_ok(const char *s) {
    size_t n = s ? strlen(s) : 0;
    const char *at = n ? strrchr(s, '@') : NULL;
    if (n < 3 || n >= OCD_EMAIL_ADDRESS_MAX || !at || at == s || !at[1] || strchr(s, '@') != at) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p <= 0x20 || *p >= 0x7F || strchr("<>(),;:\\\"[]", *p)) return 0;
    return 1;
}
