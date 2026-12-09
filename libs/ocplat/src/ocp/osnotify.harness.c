/* The harness's notification server (osnotify.h). The harness and test builds
 * only: what the driven client raises is recorded here, never shown. */
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
#include "ocp/osnotify.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int               g_on;
static unsigned          g_caps = OCP_OSN_CAP_ACTIONS | OCP_OSN_CAP_REPLACE | OCP_OSN_CAP_WITHDRAW | OCP_OSN_CAP_SOUND;
static ocp_osn_action_cb g_cb;
static char             *g_log;
static size_t            g_len, g_cap;

void     ocp_osn_harness_on(int on) { g_on = on ? 1 : 0; }
int      ocp_osn_harness_active(void) { return g_on; }
void     ocp_osn_harness_caps(unsigned caps) { g_caps = caps; }
unsigned ocp_osn_harness_caps_now(void) { return g_caps; }
int      ocp_osn_harness_init(ocp_osn_action_cb cb) { g_cb = cb; return 1; }

static void esc(const char *s, char *out, size_t cap) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p && o + 7 < cap; p++) {
        if (*p == '"' || *p == '\\') { out[o++] = '\\'; out[o++] = (char)*p; }
        else if (*p == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (*p < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", *p);
        else out[o++] = (char)*p;
    }
    out[o] = '\0';
}

static void record(const char *ev) {
    size_t n = strlen(ev), need = g_len + n + 2;
    if (need > g_cap) {
        size_t cap = g_cap ? g_cap : 4096;
        while (cap < need) cap *= 2;
        char *p = realloc(g_log, cap);
        if (!p) return;
        g_log = p; g_cap = cap;
    }
    if (g_len) g_log[g_len++] = ',';
    memcpy(g_log + g_len, ev, n);
    g_len += n;
    g_log[g_len] = '\0';
}

int ocp_osn_harness_show(const ocp_osn *n) {
    if (!n) return OCP_OSN_NOT_SHOWN;
    char t[1024], b[4096], src[512], k[512], g[512], u[2048], rp[512], btn[2048] = "";
    esc(n->title, t, sizeof t); esc(n->body, b, sizeof b); esc(n->source, src, sizeof src);
    esc(n->key, k, sizeof k); esc(n->group, g, sizeof g); esc(n->open_url, u, sizeof u);
    esc(n->reply_placeholder, rp, sizeof rp);
    size_t o = 0;
    for (int i = 0; i < n->n_btn && o + 300 < sizeof btn; i++) {
        char l[128], a[128];
        esc(n->btn_label ? n->btn_label[i] : "", l, sizeof l);
        esc(n->btn_arg ? n->btn_arg[i] : "", a, sizeof a);
        o += (size_t)snprintf(btn + o, sizeof btn - o, "%s{\"label\":\"%s\",\"arg\":\"%s\"}", i ? "," : "", l, a);
    }
    size_t cap = strlen(t) + strlen(b) + strlen(src) + strlen(k) + strlen(g) + strlen(u) + strlen(rp) + strlen(btn) + 256;
    char *ev = malloc(cap);
    if (!ev) return OCP_OSN_NOT_SHOWN;
    snprintf(ev, cap,
             "{\"what\":\"notify\",\"title\":\"%s\",\"body\":\"%s\",\"source\":%s%s%s,\"key\":\"%s\",\"group\":\"%s\","
             "\"url\":\"%s\",\"sound\":%d,\"reply\":%s%s%s,\"buttons\":[%s]}",
             t, b, n->source ? "\"" : "", n->source ? src : "null", n->source ? "\"" : "", k, g, u, n->sound,
             n->reply_placeholder ? "\"" : "", n->reply_placeholder ? rp : "null", n->reply_placeholder ? "\"" : "", btn);
    record(ev);
    free(ev);
    return (g_caps & OCP_OSN_CAP_SOUND) ? OCP_OSN_SHOWN : OCP_OSN_SHOWN_SILENT;
}

int ocp_osn_harness_withdraw(const char *key, const char *group) {
    char k[512], g[512], ev[1200];
    esc(key, k, sizeof k); esc(group, g, sizeof g);
    snprintf(ev, sizeof ev, "{\"what\":\"withdraw\",\"key\":%s%s%s,\"group\":\"%s\"}",
             key ? "\"" : "", key ? k : "null", key ? "\"" : "", g);
    record(ev);
    return (g_caps & OCP_OSN_CAP_WITHDRAW) ? 1 : 0;
}

int ocp_osn_harness_events(char *out, size_t cap) {
    if (!out || cap < g_len + 3) return -1;
    out[0] = '[';
    if (g_len) memcpy(out + 1, g_log, g_len);
    out[g_len + 1] = ']';
    out[g_len + 2] = '\0';
    return (int)(g_len + 2);
}

void ocp_osn_harness_clear(void) { g_len = 0; if (g_log) g_log[0] = '\0'; }

int ocp_osn_harness_act(const char *arg, const char *reply) {
    if (!g_cb) return -1;
    g_cb(arg ? arg : "", reply ? reply : "");
    return 0;
}
#endif
