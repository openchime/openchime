/*
 * The addresses mail comes in at (mailaddr.h).
 */

#include "ocd/mailaddr.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include <mbedtls/md.h>

#include "ocd/auth.h"           /* ocd_sha256 */
#include "oct/json.h"

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_key[32];
static int     g_have_key;
static char    g_format[256];

void ocd_mailaddr_set(const uint8_t key[32], const char *format) {
    pthread_mutex_lock(&g_mu);
    if (key) { memcpy(g_key, key, sizeof g_key); g_have_key = 1; }
    if (format) snprintf(g_format, sizeof g_format, "%s", ocd_mailaddr_format_ok(format) ? format : "");
    pthread_mutex_unlock(&g_mu);
}

int ocd_mailaddr_central_format(const char *ready_json, size_t len, char *out, size_t cap) {
    oct_json d;
    char alias[100] = "", domain[160] = "";
    if (!cap) return -1;
    out[0] = '\0';
    if (!ready_json || oct_json_parse(&d, ready_json, len) != 0) return -1;
    int ok = d.t[0].type == JSMN_OBJECT && oct_json_get_str(&d, 0, "mail_alias", alias, sizeof alias) == 0 &&
             oct_json_get_str(&d, 0, "mail_domain", domain, sizeof domain) == 0 && alias[0] && domain[0];
    oct_json_free(&d);
    int n = ok ? snprintf(out, cap, "%s.{token}@%s", alias, domain) : -1;
    if (n < 0 || (size_t)n >= cap || !ocd_mailaddr_format_ok(out)) { out[0] = '\0'; return -1; }
    return 0;
}

int ocd_mailaddr_format_ok(const char *f) {
    const char *t = strstr(f, "{token}"), *at = strchr(f, '@');
    if (!t || !at || t == f || at != t + 7 || !strchr(".+-", t[-1]) || !at[1] || strchr(at + 1, '@') || strlen(f) > 200) return 0;
    for (const char *p = f; *p; p++) if ((unsigned char)*p <= 0x20 || strchr("<>(),;:\\\"[]", *p) || *p == 0x7F) return 0;
    return 1;
}

int ocd_mailaddr_token(const uint8_t nonce[OCD_MAIL_NONCE_LEN], char out[OCD_MAIL_TOKEN_LEN + 1]) {
    static const char A[] = "abcdefghijklmnopqrstuvwxyz234567";
    uint8_t said[19 + OCD_MAIL_NONCE_LEN], mac[32];
    int rc = -1;
    memcpy(said, "openchime-mail-in|", 18);
    said[18] = 1;
    memcpy(said + 19, nonce, OCD_MAIL_NONCE_LEN);
    pthread_mutex_lock(&g_mu);
    if (g_have_key) rc = mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), g_key, 32, said, sizeof said, mac) ? -1 : 0;
    pthread_mutex_unlock(&g_mu);
    out[0] = '\0';
    if (rc) return -1;
    uint32_t v = 0;
    int bits = 0, o = 0;
    for (int i = 0; i < 16; i++) { v = v << 8 | mac[i]; for (bits += 8; bits >= 5; bits -= 5) out[o++] = A[v >> (bits - 5) & 31]; }
    out[o++] = A[v << (5 - bits) & 31];
    out[o] = '\0';
    return 0;
}

int ocd_mailaddr_write(const char *token, char *out, size_t cap) {
    pthread_mutex_lock(&g_mu);
    const char *t = strstr(g_format, "{token}");
    int n = t ? snprintf(out, cap, "%.*s%s%s", (int)(t - g_format), g_format, token, t + 7) : -1;
    pthread_mutex_unlock(&g_mu);
    if (n < 0 || (size_t)n >= cap) { if (cap) out[0] = '\0'; return -1; }
    return 0;
}

void ocd_mailaddr_hash(const char *token, uint8_t out[32]) {
    char t[OCD_MAIL_TOKEN_LEN + 1];
    size_t n = 0;
    for (; token[n] && n < OCD_MAIL_TOKEN_LEN; n++) t[n] = (char)tolower((unsigned char)token[n]);
    memset(out, 0, 32);
    ocd_sha256(t, n, out);
}

int ocd_mailaddr_find(const char *address, char out[OCD_MAIL_TOKEN_LEN + 1]) {
    const char *at = strchr(address, '@');
    out[0] = '\0';
    if (!at || at - address < OCD_MAIL_TOKEN_LEN + 1) return 0;
    const char *t = at - OCD_MAIL_TOKEN_LEN;
    if (!strchr(".+-", t[-1])) return 0;
    for (int i = 0; i < OCD_MAIL_TOKEN_LEN; i++) {
        int c = tolower((unsigned char)t[i]);
        if (!((c >= 'a' && c <= 'z') || (c >= '2' && c <= '7'))) { out[0] = '\0'; return 0; }
        out[i] = (char)c;
    }
    out[OCD_MAIL_TOKEN_LEN] = '\0';
    return 1;
}
