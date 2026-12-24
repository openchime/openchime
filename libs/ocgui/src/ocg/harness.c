/* The test harness's commands (harness.h): the JSON a line carries. The line
 * itself is the platform's (harness.<platform>.c). */
#ifdef OC_HARNESS   /* the harness build only (harness.h) */
#include "ocg/harness.h"
#include "oct/json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* jsmn's implementation, private to this file, as libs/ocapp/src/oca/releasenotes.c
 * keeps its own: the test program links the daemon's copy too. */
#define JSMN_HEADER
#include "jsmn.h"

/* ---- the command's JSON ---------------------------------------------------- */

struct ocg_harness_cmd {
    char      *js;
    jsmntok_t  t[96];
    int        n;
};

ocg_harness_cmd *ocg_harness_cmd_parse(const char *json) {
    ocg_harness_cmd *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->js = strdup(json ? json : "");
    if (!c->js) { free(c); return NULL; }
    jsmn_parser p;
    jsmn_init(&p);
    c->n = jsmn_parse(&p, c->js, strlen(c->js), c->t, 96);
    if (c->n < 1 || oct_json_well_formed(c->t, c->n) != 0 || c->t[0].type != JSMN_OBJECT) { ocg_harness_cmd_free(c); return NULL; }
    return c;
}

void ocg_harness_cmd_free(ocg_harness_cmd *c) {
    if (!c) return;
    free(c->js);
    free(c);
}

/* The value token of top-level member `key`, or -1. Members are flat: every
 * command's values are strings and numbers. */
static int hc_find(const ocg_harness_cmd *c, const char *key) {
    size_t kl = strlen(key);
    for (int i = 1; i + 1 < c->n; i += 2) {
        const jsmntok_t *k = &c->t[i];
        if (k->type == JSMN_STRING && (size_t)(k->end - k->start) == kl &&
            !memcmp(c->js + k->start, key, kl))
            return i + 1;
    }
    return -1;
}

int ocg_harness_cmd_str(const ocg_harness_cmd *c, const char *key, char *out, size_t cap) {
    int i = c ? hc_find(c, key) : -1;
    if (i < 0 || !cap) return 0;
    const jsmntok_t *v = &c->t[i];
    size_t o = 0;
    for (int k = v->start; k < v->end && o + 1 < cap; k++) {
        char ch = c->js[k];
        if (ch == '\\' && k + 1 < v->end) {                /* the escapes a driver writes */
            char e = c->js[++k];
            if (e == 'u' && k + 4 < v->end) {
                /* \uXXXX, as a JSON writer gives a control character or any
                 * other: written back as its UTF-8 (a surrogate half stays out). */
                char hex[5] = { c->js[k + 1], c->js[k + 2], c->js[k + 3], c->js[k + 4], 0 };
                char *end = NULL;
                unsigned long u = strtoul(hex, &end, 16);
                if (end == hex + 4) {
                    k += 4;
                    if (u < 0x80) { out[o++] = (char)u; }
                    else if (u < 0x800) { if (o + 3 >= cap) break; out[o++] = (char)(0xC0 | (u >> 6)); out[o++] = (char)(0x80 | (u & 0x3F)); }
                    else if (u < 0xD800 || u > 0xDFFF) {
                        if (o + 4 >= cap) break;
                        out[o++] = (char)(0xE0 | (u >> 12)); out[o++] = (char)(0x80 | ((u >> 6) & 0x3F)); out[o++] = (char)(0x80 | (u & 0x3F));
                    }
                    continue;
                }
            }
            ch = e == 'n' ? '\n' : e == 't' ? '\t' : e == 'r' ? '\r' : e == 'b' ? '\b' : e == 'f' ? '\f' : e;
        }
        out[o++] = ch;
    }
    out[o] = '\0';
    return 1;
}

int ocg_harness_cmd_num(const ocg_harness_cmd *c, const char *key, double *out) {
    int i = c ? hc_find(c, key) : -1;
    if (i < 0) return 0;
    char tmp[48];
    int len = c->t[i].end - c->t[i].start;
    if (len <= 0 || len >= (int)sizeof tmp) return 0;
    memcpy(tmp, c->js + c->t[i].start, (size_t)len);
    tmp[len] = '\0';
    char *end = NULL;
    double v = strtod(tmp, &end);
    if (end == tmp) return 0;
    *out = v;
    return 1;
}

void ocg_harness_json_escape(const char *s, char *out, size_t cap) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p && o + 7 < cap; p++) {
        if (*p == '"' || *p == '\\') { out[o++] = '\\'; out[o++] = (char)*p; }
        else if (*p == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (*p < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", *p);
        else out[o++] = (char)*p;
    }
    out[o] = '\0';
}
#endif /* OC_HARNESS */
