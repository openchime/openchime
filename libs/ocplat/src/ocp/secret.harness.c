/* The harness's credential store (secret.h). The harness and test builds only:
 * the driven client's keyring is a file in its own home, never the desktop's. */
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
#include "ocp/secret.h"

#include <stdio.h>
#include <string.h>

typedef struct { char path[1024]; } hs_ctx;

static int    g_unavailable, g_refuse_writes;
static char  *g_log;
static size_t g_len, g_cap;

void ocp_secret_harness_unavailable(int on) { g_unavailable = on ? 1 : 0; }
void ocp_secret_harness_refuse_writes(int on) { g_refuse_writes = on ? 1 : 0; }

static void record(const char *what, const char *account, int outcome) {
    char a[600], ev[800];
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)(account ? account : ""); *p && o + 7 < sizeof a; p++) {
        if (*p == '"' || *p == '\\') { a[o++] = '\\'; a[o++] = (char)*p; }
        else if (*p < 0x20) o += (size_t)snprintf(a + o, sizeof a - o, "\\u%04x", *p);
        else a[o++] = (char)*p;
    }
    a[o] = '\0';
    snprintf(ev, sizeof ev, "{\"what\":\"%s\",\"account\":\"%s\",\"ok\":%d}", what, a, outcome);
    size_t n = strlen(ev), need = g_len + n + 2;
    if (need > g_cap) {
        size_t cap = g_cap ? g_cap : 4096;
        while (cap < need) cap *= 2;
        char *q = realloc(g_log, cap);
        if (!q) return;
        g_log = q; g_cap = cap;
    }
    if (g_len) g_log[g_len++] = ',';
    memcpy(g_log + g_len, ev, n);
    g_len += n;
    g_log[g_len] = '\0';
}

int ocp_secret_harness_events(char *out, size_t cap) {
    if (!out || cap < g_len + 3) return -1;
    out[0] = '[';
    if (g_len) memcpy(out + 1, g_log, g_len);
    out[g_len + 1] = ']';
    out[g_len + 2] = '\0';
    return (int)(g_len + 2);
}

void ocp_secret_harness_clear(void) { g_len = 0; if (g_log) g_log[0] = '\0'; }

/* The file: one entry a line, "<account>\t<hex of the value>". */
static char *slurp(const char *path, size_t *n) {
    *n = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *b = NULL;
    size_t cap = 0;
    for (;;) {
        if (*n + 4096 + 1 > cap) {
            cap = cap ? cap * 2 : 8192;
            char *q = realloc(b, cap);
            if (!q) { free(b); fclose(f); return NULL; }
            b = q;
        }
        size_t r = fread(b + *n, 1, 4096, f);
        *n += r;
        if (r < 4096) break;
    }
    fclose(f);
    b[*n] = '\0';
    return b;
}

static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }

/* The line for `account` in `b`: its start, and its value's start in `*val`. */
static char *find(char *b, const char *account, char **val) {
    size_t al = strlen(account);
    for (char *l = b; l && *l; ) {
        char *nl = strchr(l, '\n');
        if (!strncmp(l, account, al) && l[al] == '\t') { *val = l + al + 1; return l; }
        l = nl ? nl + 1 : NULL;
    }
    return NULL;
}

static int hs_get(void *ctx, const char *account, uint8_t *out, size_t cap, size_t *len) {
    hs_ctx *c = ctx;
    size_t n;
    char *b = slurp(c->path, &n), *v = NULL;
    int ok = 0;
    if (b && find(b, account, &v)) {
        size_t o = 0;
        while (v[0] && v[0] != '\n' && v[1] && o < cap) {
            int h = hexv(v[0]), l = hexv(v[1]);
            if (h < 0 || l < 0) break;
            out[o++] = (uint8_t)(h * 16 + l);
            v += 2;
        }
        ok = v[0] == '\n' || v[0] == '\0';
        if (ok) *len = o;
    }
    free(b);
    record("secret_get", account, ok);
    return ok;
}

/* The file again, without `account`'s line and, when `val` is set, with its new one. */
static int rewrite(hs_ctx *c, const char *account, const uint8_t *val, size_t vn) {
    size_t n;
    char *b = slurp(c->path, &n), *v = NULL;
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.new", c->path);
    FILE *f = fopen(tmp, "wb");
    if (!f) { free(b); return 0; }
    char *skip = b ? find(b, account, &v) : NULL;
    for (char *l = b; l && *l; ) {
        char *nl = strchr(l, '\n');
        size_t ll = nl ? (size_t)(nl - l) + 1 : strlen(l);
        if (l != skip) fwrite(l, 1, ll, f);
        l = nl ? nl + 1 : NULL;
    }
    if (val) {
        fprintf(f, "%s\t", account);
        for (size_t i = 0; i < vn; i++) fprintf(f, "%02x", val[i]);
        fputc('\n', f);
    }
    free(b);
    int ok = fclose(f) == 0 && rename(tmp, c->path) == 0;
    return ok;
}

static int hs_put(void *ctx, const char *account, const uint8_t *val, size_t n) {
    int ok = !g_refuse_writes && rewrite(ctx, account, val, n);
    record("secret_put", account, ok);
    return ok;
}

static void hs_del(void *ctx, const char *account) {
    int ok = rewrite(ctx, account, NULL, 0);
    record("secret_del", account, ok);
}

static int hs_each(void *ctx, ocp_secret_each_cb cb, void *ud) {
    hs_ctx *c = ctx;
    size_t n;
    char *b = slurp(c->path, &n);
    for (char *l = b; l && *l; ) {
        char *nl = strchr(l, '\n'), *tab = strchr(l, '\t');
        if (tab && (!nl || tab < nl)) {
            char acct[512];
            snprintf(acct, sizeof acct, "%.*s", (int)(tab - l), l);
            cb(ud, acct);
        }
        l = nl ? nl + 1 : NULL;
    }
    free(b);
    record("secret_each", "", 1);
    return 1;
}

static void hs_close(void *ctx) { free(ctx); }

ocp_secret *ocp_secret_open_harness(const char *path) {
    if (g_unavailable || !path || !*path) { record("secret_open", "", 0); return NULL; }
    hs_ctx *c = calloc(1, sizeof *c);
    ocp_secret *s = calloc(1, sizeof *s);
    if (!c || !s) { free(c); free(s); return NULL; }
    snprintf(c->path, sizeof c->path, "%s", path);
    s->get = hs_get; s->put = hs_put; s->del = hs_del; s->each = hs_each;
    s->close = hs_close; s->ctx = c;
    record("secret_open", "", 1);
    return s;
}
#endif
