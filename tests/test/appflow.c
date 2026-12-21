/* One listener-style app, start to finish (docs/details/APPS.md §15): the sample
 * of docs/plans/BOLT.md §2 -- a message answered with `say`, a mention
 * answered in its thread, a reaction, a slash command that opens a modal and
 * posts a button, the button answered through its response_url, and the
 * modal's submission refused once with `errors` and then taken, the app
 * posting what it was given, and an external select's options loaded. It runs three ways against a daemon of its own,
 * through the loop's test seam: as an external app over HTTP delivery, the app
 * a stub that reads each signed request and calls the Web API as Bolt would;
 * the same over Socket Mode; and as an in-workspace app, the same listeners
 * in JavaScript in the daemon's runtime. Each request is checked for the
 * shape Bolt reads, and each answer for what the person then sees. Every
 * answer the Web API gives and everything the app is sent, each way, is held
 * to the API's description (API.md §12): the schema it names. */
#include "check.h"
#include "testenv.h"
#include "testsignin.h"
#include "testpki.h"
#include "ocs/clock.h"
#include "ocd/activity.h"
#include "ocd/apppkg.h"
#include "ocd/apprt.h"
#include "ocd/config.h"
#include "ocd/dbwriter.h"
#include "ocd/netloop.h"
#include "ocd/tgz.h"
#include "ocd/totp.h"
#include "ocd/webapi.h"
#include "ocd/webhooks_out.h"
#include "ocw/protocol.h"
#include "oct/json.h"
#include "oct/jsonschema.h"
#include "sqlite3.h"
#include "wasm_mod.h"

#include <mbedtls/md.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PW_KIB 64
enum { MODE_HTTP, MODE_SOCKET, MODE_INWS, MODE_PYTHON, MODE_WASM };
static const char *const MODE_NAME[] = { "HTTP delivery", "Socket Mode", "in-workspace", "in-workspace, Python", "in-workspace, WebAssembly" };
/* The whole flow run by an app of the daemon's own. */
#define LISTENS_HERE(mode) ((mode) == MODE_INWS || (mode) == MODE_PYTHON)

static char g_dir[512];
static char g_db[700];
static ocd_dbwriter     *W;
static ocd_netloop_test *T;

/* ---- the daemon and a person's connection ---------------------------------- */

typedef struct {
    uint64_t id;
    uint8_t *in;
    size_t   len, off, cap;
} cl;

static void gather(cl *c) {
    size_t n = 0;
    const uint8_t *out = ocd_netloop_seam_output_of(T, c->id, &n);
    if (!n) return;
    if (c->off && c->off == c->len) c->off = c->len = 0;
    if (c->len + n > c->cap) {
        size_t nc = c->cap ? c->cap : 65536;
        while (nc < c->len + n) nc *= 2;
        uint8_t *g = realloc(c->in, nc);
        if (!g) return;
        c->in = g; c->cap = nc;
    }
    memcpy(c->in + c->len, out, n);
    c->len += n;
    ocd_netloop_seam_take_of(T, c->id);
}
static int read_frame(cl *c, ocw_header *hdr, ocw_rbuf *p) {
    for (int round = 0; round < 3; round++) {
        size_t have = c->len - c->off;
        if (have >= 4) {
            const uint8_t *f = c->in + c->off;
            size_t whole = 4 + ((size_t)f[0] << 24 | (size_t)f[1] << 16 | (size_t)f[2] << 8 | f[3]);
            if (whole <= have) {
                c->off += whole;
                return ocw_parse_frame(f, whole, hdr, p) == OCW_OK ? 0 : -1;
            }
        }
        if (round) ocd_netloop_seam_pump(T);
        gather(c);
    }
    return -1;
}
/* The next frame of `type`, those before it passed over. */
static int read_type(cl *c, uint16_t type, ocw_rbuf *p) {
    ocw_header hdr;
    for (int i = 0; i < 256; i++) {
        if (read_frame(c, &hdr, p) != 0) return -1;
        if (hdr.msg_type == type) return 0;
    }
    return -1;
}
static int send_bytes(cl *c, const uint8_t *b, size_t n) {
    if (!ocd_netloop_seam_is_open(T, c->id)) return -1;
    (void)ocd_netloop_seam_feed_to(T, c->id, b, n);
    return 0;
}

/* Signed in as `user`, through the handshake. */
static int sign_in(cl *c, const char *user, uint64_t uid) {
    memset(c, 0, sizeof *c);
    c->id = ocd_netloop_seam_open(T, "127.0.0.1");
    uint8_t buf[8192]; ocw_wbuf w; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_hello h = { OCW_PROTOCOL_VERSION, OCW_PROTOCOL_VERSION, ocw_slice_str("appflow") };
    if (!c->id || ocw_encode_hello(&w, &h) != OCW_OK || send_bytes(c, buf, w.len) != 0) return -1;
    if (read_type(c, OCW_MSG_AUTH_CHALLENGE, &p) != 0) return -1;
    char tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP];
    (void)user;
    if (oc_test_mint_signin(W, uid, tok, sizeof tok, ver, sizeof ver) != 0) return -1;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_auth a = { OCW_AUTH_OIDC, ocw_slice_str("local"), ocw_slice_str(tok), ocw_slice_str(ver), { NULL, 0 } };
    if (ocw_encode_auth(&w, OCW_PROTOCOL_VERSION, &a) != OCW_OK || send_bytes(c, buf, w.len) != 0) return -1;
    return read_type(c, OCW_MSG_AUTH_OK, &p);
}
static void cl_close(cl *c) {
    if (c->id) ocd_netloop_seam_hangup(T, c->id);
    free(c->in);
    memset(c, 0, sizeof *c);
}

static int db_int(const char *sql) {
    sqlite3 *db = NULL;
    int v = -1;
    ocd_netloop_seam_pump(T);
    if (sqlite3_open_v2(g_db, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return v;
}

static void pass_ms(uint64_t ms) { ocs_clock_advance(ms); ocd_netloop_seam_tick(T); }

/* ---- the description: what each answer and delivery must be ----------------- */

static void form_get(const char *body, const char *key, char *out, size_t cap);

static ocd_mcp_buf g_openapi, g_asyncapi;
static oct_json    g_oa, g_aa;
static int         g_answers, g_sent;   /* held to it in this run */

/* `json` checked against schema `name` of document `doc`; `what` says where. */
static void described(const oct_json *doc, const char *name, const char *json, size_t len, const char *what) {
    char ptr[128];
    snprintf(ptr, sizeof ptr, "#/components/schemas/%s", name);
    int s = oct_jsonschema_ref(doc, ptr, strlen(ptr));
    oct_json d;
    oct_jsonschema_err e = { "", "does not parse" };
    int ok = s >= 0 && oct_json_parse_max(&d, json, len, 1 << 18) == 0;
    if (ok) { ok = d.n > 0 && oct_jsonschema_check(doc, s, &d, 0, &e) == 0; oct_json_free(&d); }
    if (!ok) printf("  FAIL: %s is not %s: %s at %s, in %.*s\n", what, name, e.why, e.path, (int)(len > 300 ? 300 : len), json);
    CHECK(ok);
}
static void on_answered(const char *method, const char *body, size_t len, void *ctx) {
    (void)ctx;
    const ocd_webapi_method *m = method ? ocd_webapi_method_find(method, strlen(method)) : NULL;
    static const char OK[] = "{\"ok\":true";
    int ok = len >= sizeof OK - 1 && !strncmp(body, OK, sizeof OK - 1);
    described(&g_oa, !ok ? "Error" : m && m->answer ? m->answer : "Ok", body, len, method ? method : "an answer");
    g_answers++;
}
/* What an in-workspace app is handed, by its kind, as Socket Mode's envelope names it. */
static void on_sent(const char *kind, const char *body, void *ctx) {
    (void)ctx;
    described(&g_aa, !strcmp(kind, "event") ? "EventCallback" : !strcmp(kind, "slash_commands") ? "SlashCommand" : "Interaction",
              body, strlen(body), kind);
    g_sent++;
}
/* The length of the JSON object at `s`, which more may follow (a frame's). */
static size_t json_len(const char *s) {
    int depth = 0, in = 0;
    for (size_t i = 0; s[i]; i++) {
        if (in) { if (s[i] == '\\' && s[i + 1]) i++; else if (s[i] == '"') in = 0; continue; }
        if (s[i] == '"') in = 1;
        else if (s[i] == '{' || s[i] == '[') depth++;
        else if ((s[i] == '}' || s[i] == ']') && --depth == 0) return i + 1;
    }
    return strlen(s);
}
/* A form, as the JSON object of its fields (each a string). */
static char *form_json(const char *form) {
    ocd_mcp_buf b = { 0 };
    ocd_mcp_put(&b, "{");
    int n = 0;
    for (const char *p = form; p && *p; ) {
        size_t kl = strcspn(p, "=&"), vl = p[kl] == '=' ? strcspn(p + kl + 1, "&") : 0;
        char v[4096];
        size_t o = 0;
        for (size_t i = 0; p[kl] == '=' && i < vl && o + 1 < sizeof v; i++) {
            const char *q = p + kl + 1 + i;
            if (*q == '%' && i + 2 < vl) { char h[3] = { q[1], q[2], 0 }; v[o++] = (char)strtol(h, NULL, 16); i += 2; }
            else v[o++] = *q == '+' ? ' ' : *q;
        }
        if (n++) ocd_mcp_put(&b, ",");
        ocd_mcp_put_str(&b, p, kl);
        ocd_mcp_put(&b, ":");
        ocd_mcp_put_str(&b, v, o);
        p += kl + (p[kl] == '=' ? 1 + vl : 0);
        if (*p == '&') p++;
    }
    ocd_mcp_put(&b, "}");
    return b.failed ? (ocd_mcp_buf_free(&b), NULL) : b.p;
}
/* A request to the app's URL over HTTP delivery: an event's JSON, an
 * interaction's in the field `payload`, or a command's form. */
static void described_request(const char *body) {
    if (!strncmp(body, "payload=", 8)) {
        static char pl[16384];
        form_get(body, "payload", pl, sizeof pl);
        described(&g_aa, "Interaction", pl, strlen(pl), "an interaction");
    } else if (body[0] == '{') {
        described(&g_aa, strstr(body, "\"url_verification\"") ? "UrlVerification" : "EventCallback", body, strlen(body), "an event");
    } else {
        char *j = form_json(body);
        CHECK(j != NULL);
        if (j) described(&g_aa, "SlashCommand", j, strlen(j), "a command");
        free(j);
    }
    g_sent++;
}

/* ---- HTTP and WebSocket through the seam ----------------------------------- */

static int http(const char *verb, const char *path, const char *token, const char *ctype, const char *body, char *out, size_t cap) {
    static char req[65536];
    char auth[200] = "", ct[96] = "";
    if (token) snprintf(auth, sizeof auth, "Authorization: Bearer %s\r\n", token);
    if (ctype) snprintf(ct, sizeof ct, "Content-Type: %s\r\n", ctype);
    int rn = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: x\r\n%s%sContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                      verb, path, ct, auth, body ? strlen(body) : 0, body ? body : "");
    out[0] = '\0';
    uint64_t id = ocd_netloop_seam_open_http(T, "127.0.0.1", 0);
    if (!id || rn < 0 || (size_t)rn >= sizeof req) return -1;
    (void)ocd_netloop_seam_feed_to(T, id, (const uint8_t *)req, (size_t)rn);
    ocd_netloop_seam_pump(T);
    size_t n = 0;
    const uint8_t *o = ocd_netloop_seam_output_of(T, id, &n);
    if (n > cap - 1) n = cap - 1;
    if (n) memcpy(out, o, n);
    out[n] = '\0';
    ocd_netloop_seam_hangup(T, id);
    return strncmp(out, "HTTP/1.1 ", 9) == 0 ? atoi(out + 9) : -1;
}
#define FORM "application/x-www-form-urlencoded"

/* What a WebSocket was sent since it was last asked. */
static size_t heard(uint64_t ws, char *out, size_t cap) {
    ocd_netloop_seam_pump(T);
    size_t n = 0;
    const uint8_t *o = ocd_netloop_seam_output_of(T, ws, &n);
    if (n > cap - 1) n = cap - 1;
    if (n) memcpy(out, o, n);
    out[n] = '\0';
    ocd_netloop_seam_take_of(T, ws);
    return n;
}

/* The value after `key` in `s`, up to any of `stop`. */
static void take(const char *s, const char *key, const char *stop, char *out, size_t cap) {
    out[0] = '\0';
    const char *p = s ? strstr(s, key) : NULL;
    if (!p) return;
    p += strlen(key);
    size_t n = strcspn(p, stop);
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n);
    out[n] = '\0';
}
/* A form field, decoded. */
static void form_get(const char *body, const char *key, char *out, size_t cap) {
    out[0] = '\0';
    size_t kl = strlen(key);
    for (const char *p = body; p && *p; ) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            p += kl + 1;
            size_t o = 0;
            while (*p && *p != '&' && o + 1 < cap) {
                if (*p == '%' && p[1] && p[2]) { char h[3] = { p[1], p[2], 0 }; out[o++] = (char)strtol(h, NULL, 16); p += 3; }
                else { out[o++] = *p == '+' ? ' ' : *p; p++; }
            }
            out[o] = '\0';
            return;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
}
static void urlenc(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (; *in && o + 4 < cap; in++) {
        unsigned char ch = (unsigned char)*in;
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || strchr("-_.~", ch)) out[o++] = (char)ch;
        else o += (size_t)snprintf(out + o, cap - o, "%%%02X", ch);
    }
    out[o] = '\0';
}

/* ---- the stub app over HTTP delivery: each request kept, and answered ------ */

#define SEEN_MAX 32
static struct {
    int  n;
    char url[SEEN_MAX][200];
    char head[SEEN_MAX][400];
    char body[SEEN_MAX][8192];
} g_seen;
static const char *g_reply = "";   /* the next acknowledgement's body */
static char g_signing[80];

static int stub_send(void *ctx, const char *url, const char *headers, const char *body, size_t len, int timeout_ms, ocd_owh_reply *out) {
    (void)ctx; (void)timeout_ms;
    if (g_seen.n < SEEN_MAX) {
        int i = g_seen.n;
        snprintf(g_seen.url[i], sizeof g_seen.url[i], "%s", url);
        snprintf(g_seen.head[i], sizeof g_seen.head[i], "%s", headers);
        snprintf(g_seen.body[i], sizeof g_seen.body[i], "%.*s", (int)len, body);
    }
    g_seen.n++;
    out->status = 200;
    out->body = strdup(strstr(body, "payload=") == body && (strstr(body, "view_submission") || strstr(body, "block_suggestion")) ? g_reply : "");
    out->body_len = strlen(out->body);
    return 0;
}

/* Whether request `i` is signed as Bolt checks it: v0, its HMAC of
 * "v0:<timestamp>:<body>" under the signing secret, at the clock's time. */
static int signed_ok(int i) {
    const char *ts = strstr(g_seen.head[i], "X-Slack-Request-Timestamp: "), *sig = strstr(g_seen.head[i], "X-Slack-Signature: v0=");
    if (!ts || !sig) return 0;
    unsigned long long t = strtoull(ts + 27, NULL, 10);
    if (t != ocs_clock_wall_ms() / 1000u) return 0;
    char base[9000];
    int n = snprintf(base, sizeof base, "v0:%llu:%s", t, g_seen.body[i]);
    uint8_t mac[32];
    if (mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const uint8_t *)g_signing, strlen(g_signing),
                        (const uint8_t *)base, (size_t)n, mac) != 0) return 0;
    char hex[65];
    for (int k = 0; k < 32; k++) snprintf(hex + 2 * k, 3, "%02x", mac[k]);
    return strncmp(sig + 22, hex, 64) == 0;
}
/* The first request since `from` whose body has `has`; -1 if none. */
static int seen_with(int from, const char *has) {
    for (int i = from; i < g_seen.n && i < SEEN_MAX; i++)
        if (strstr(g_seen.body[i], has)) return i;
    return -1;
}

/* ---- one app, run one way ---------------------------------------------------- */

typedef struct {
    int      mode;
    cl       a;
    uint64_t ua, ch, bot, install, ws;
    char     bot_token[96], app_token[96], team[32];
    ocd_webhooks_out *o;
    char     wspath[200];
} flow;

/* What the app is asked, as Bolt receives it: the body, after the daemon's
 * delivery has run. For an event, the minute's take is waited for. Its body
 * (a payload's JSON, a command's form or an event's JSON) into `out`. */
static int app_heard(flow *f, int event, const char *has, char *out, size_t cap) {
    out[0] = '\0';
    if (event) pass_ms(1100);
    else ocd_netloop_seam_pump(T);
    if (f->mode == MODE_HTTP) {
        int from = g_seen.n;
        (void)ocd_webhooks_out_step(f->o, ocs_clock_wall_ms());
        ocd_netloop_seam_tick(T);
        int i = seen_with(from, has);
        if (i < 0) return 0;
        CHECK(signed_ok(i));
        described_request(g_seen.body[i]);
        CHECK(strstr(g_seen.url[i], "https://bolt.example/slack/events") == g_seen.url[i]);
        if (!strncmp(g_seen.body[i], "payload=", 8)) form_get(g_seen.body[i], "payload", out, cap);
        else snprintf(out, cap, "%s", g_seen.body[i]);
        return 1;
    }
    static char got[65536];
    if (!heard(f->ws, got, sizeof got)) return 0;
    /* Each envelope acknowledged; the one asked for kept. */
    int found = 0;
    for (const char *e = strstr(got, "{\"envelope_id\":\""); e; e = strstr(e + 1, "{\"envelope_id\":\"")) {
        char eid[64];
        take(e, "{\"envelope_id\":\"", "\"", eid, sizeof eid);
        const char *next = strstr(e + 1, "{\"envelope_id\":\"");
        size_t len = next ? (size_t)(next - e) : strlen(e);
        char *one = strndup(e, len);
        if (one) { described(&g_aa, "SocketEnvelope", one, strlen(one), "an envelope"); g_sent++; }
        if (!found && one && strstr(one, has)) {
            const char *pl = strstr(one, "\"payload\":");
            snprintf(out, cap, "%s", pl ? pl + 10 : one);
            found = 1;
            if (strstr(one, "\"type\":\"interactive\"") && (strstr(one, "view_submission") || strstr(one, "block_suggestion")) && g_reply[0]) {
                char ack[1200];
                int an = snprintf(ack, sizeof ack, "{\"envelope_id\":\"%s\",\"payload\":%s}", eid, g_reply);
                CHECK(send_bytes(&(cl){ .id = f->ws }, (const uint8_t *)ack, (size_t)an) == 0);
                free(one);
                continue;
            }
        }
        char ack[120];
        int an = snprintf(ack, sizeof ack, "{\"envelope_id\":\"%s\"}", eid);
        (void)send_bytes(&(cl){ .id = f->ws }, (const uint8_t *)ack, (size_t)an);
        free(one);
    }
    ocd_netloop_seam_pump(T);
    return found;
}

/* The app's Web API call as Bolt's client makes it: form-encoded, nested
 * objects as JSON in a field, team_id added, the bot token as bearer. */
static int bolt_call(flow *f, const char *method, const char *form, char *resp, size_t cap) {
    static char body[20000];
    char path[80];
    snprintf(path, sizeof path, "/api/%s", method);
    snprintf(body, sizeof body, "%s&team_id=%s", form, f->team);
    return http("POST", path, f->bot_token, FORM, body, resp, cap);
}

/* The in-workspace app's workers, until they are idle. */
static void rt_settle(void) {
    ocd_activity_snap a;
    for (int i = 0; i < 6000; i++) {
        ocd_activity_snapshot(&a);          /* a run's end is told before its job is over */
        if (!ocd_netloop_seam_apprt_wait(T, a.busy[OCD_BUSY_APP_JOBS] ? 10 : 0) && !a.busy[OCD_BUSY_APP_JOBS]) return;
    }
}

static uint64_t post(cl *c, uint64_t ch, const char *text, uint8_t tag) {
    uint8_t buf[512]; ocw_wbuf w; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0}; s.channel_id = ch; memset(s.idem, tag, OCW_IDEM_SIZE); s.body = ocw_slice_str(text);
    if (ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) != OCW_OK || send_bytes(c, buf, w.len) != 0) return 0;
    ocw_send_ack ack;
    return read_type(c, OCW_MSG_SEND_ACK, &p) == 0 && ocw_decode_send_ack(&p, &ack) == OCW_OK ? ack.message_id : 0;
}

/* Whether the bot wrote `text` in the channel (under `parent`, or not in a thread). */
static int bot_said(flow *f, const char *text, uint64_t parent) {
    char q[600];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE channel_id=%llu AND author_id=%llu AND CAST(body AS TEXT)='%s' "
                          "AND COALESCE(parent_id,0)=%llu;",
             (unsigned long long)f->ch, (unsigned long long)f->bot, text, (unsigned long long)parent);
    for (int i = 0; i < 50; i++) {
        if (db_int(q) == 1) return 1;
        if (f->mode < MODE_INWS) break;
        (void)ocd_netloop_seam_apprt_wait(T, 100);
    }
    return 0;
}

static const char MODAL[] = "{\"type\":\"modal\",\"callback_id\":\"ticket_modal\",\"title\":{\"type\":\"plain_text\",\"text\":\"New ticket\"},"
    "\"submit\":{\"type\":\"plain_text\",\"text\":\"File\"},\"blocks\":[{\"type\":\"input\",\"block_id\":\"title\","
    "\"label\":{\"type\":\"plain_text\",\"text\":\"Title\"},\"element\":{\"type\":\"plain_text_input\",\"action_id\":\"t\"}}]}";
static const char BUTTON[] = "[{\"type\":\"section\",\"block_id\":\"ask\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"Approve the ticket?\"},"
    "\"accessory\":{\"type\":\"button\",\"action_id\":\"approve\",\"value\":\"t1\",\"text\":{\"type\":\"plain_text\",\"text\":\"Approve\"}}}]";

/* A message with an external select, and the options its app gives for "gr". */
static const char PICKER[] = "[{\"type\":\"actions\",\"block_id\":\"pick\",\"elements\":[{\"type\":\"external_select\",\"action_id\":\"fruit\","
    "\"min_query_length\":2,\"placeholder\":{\"type\":\"plain_text\",\"text\":\"Fruit\"}}]}]";
static const char FRUIT[] = "{\"option_groups\":[{\"label\":{\"type\":\"plain_text\",\"text\":\"Tree\"},\"options\":["
    "{\"text\":{\"type\":\"plain_text\",\"text\":\"Apple\"},\"value\":\"apple\"}]},{\"label\":{\"type\":\"plain_text\",\"text\":\"Vine\"},"
    "\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"Grape\"},\"value\":\"grape\"}]}]}";

/* A carousel of two cards, each with a button: the second card's is the
 * carousel's second element. */
static const char CARDS[] = "[{\"type\":\"carousel\",\"elements\":["
    "{\"type\":\"card\",\"block_id\":\"card1\",\"title\":{\"type\":\"plain_text\",\"text\":\"Printer\"},"
    "\"actions\":[{\"type\":\"button\",\"action_id\":\"card_skip\",\"value\":\"c1\",\"text\":{\"type\":\"plain_text\",\"text\":\"Skip\"}}]},"
    "{\"type\":\"card\",\"block_id\":\"card2\",\"title\":{\"type\":\"plain_text\",\"text\":\"Scanner\"},"
    "\"actions\":[{\"type\":\"button\",\"action_id\":\"card_go\",\"value\":\"c2\",\"text\":{\"type\":\"plain_text\",\"text\":\"Go\"}}]}]}]";

/* The newer blocks (APPS.md §7.1), alice's id in the icon button's list:
 * inside a layout, a container's button and a data table's action cell;
 * feedback buttons and an icon button. The note modal: an alert over a rich
 * text input. */
static const char NEWER_FMT[] = "[{\"type\":\"layout\",\"block_id\":\"lay\",\"label\":\"Hosts\",\"rows\":[{\"items\":[{\"block\":{\"type\":\"container\",\"block_id\":\"box\",\"title\":{\"type\":\"plain_text\",\"text\":\"Box\"},\"child_blocks\":[{\"type\":\"actions\",\"block_id\":\"deep\",\"elements\":[{\"type\":\"button\",\"action_id\":\"deep_go\",\"value\":\"g\",\"text\":{\"type\":\"plain_text\",\"text\":\"Go\"}}]}]}},{\"block\":{\"type\":\"data_table\",\"block_id\":\"tbl\",\"caption\":\"Hosts\",\"rows\":[[{\"type\":\"raw_text\",\"text\":\"Host\"},{\"type\":\"raw_text\",\"text\":\"Act\"}],[{\"type\":\"raw_text\",\"text\":\"web1\"},{\"type\":\"action_cell\",\"element\":{\"type\":\"button\",\"action_id\":\"row_open\",\"value\":\"r1\",\"text\":{\"type\":\"plain_text\",\"text\":\"Open\"}}}]]}}]}]},{\"type\":\"context_actions\",\"block_id\":\"fb\",\"elements\":[{\"type\":\"feedback_buttons\",\"action_id\":\"rate\",\"positive_button\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Good\"},\"value\":\"up\"},\"negative_button\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Bad\"},\"value\":\"down\"}},{\"type\":\"icon_button\",\"action_id\":\"del\",\"icon\":\"trash\",\"value\":\"d1\",\"text\":{\"type\":\"plain_text\",\"text\":\"Delete\"},\"visible_to_user_ids\":[\"U%llu\"]}]}]";
static const char NOTE[] = "{\"type\":\"modal\",\"callback_id\":\"note_modal\",\"title\":{\"type\":\"plain_text\",\"text\":\"Note\"},\"submit\":{\"type\":\"plain_text\",\"text\":\"Save\"},\"blocks\":[{\"type\":\"alert\",\"text\":{\"type\":\"plain_text\",\"text\":\"Notes are posted in the channel\"},\"level\":\"info\"},{\"type\":\"input\",\"block_id\":\"note\",\"label\":{\"type\":\"plain_text\",\"text\":\"Note\"},\"element\":{\"type\":\"rich_text_input\",\"action_id\":\"rt\"}}]}";

/* The listeners, in JavaScript, for the in-workspace run. */
static const char JS[] =
    "const MODAL = %s;\n"
    "const BUTTON = %s;\n"
    "const PICKER = %s;\n"
    "const FRUIT = %s;\n"
    "const CARDS = %s;\n"
    "const NEWER = %s;\n"
    "const NOTE = %s;\n"
    "app.message('hello', async ({ say }) => { await say('Hey there'); });\n"
    "app.event('app_mention', async ({ event, say }) => { await say({ text: 'On it', thread_ts: event.ts }); });\n"
    "app.event('reaction_added', async ({ event, client }) => {\n"
    "  await client.chat.postMessage({ channel: event.item.channel, text: 'Noted' });\n"
    "});\n"
    "app.command('/ticket', async ({ command, ack, client, say }) => {\n"
    "  await ack();\n"
    "  await client.views.open({ trigger_id: command.trigger_id, view: MODAL });\n"
    "  await say({ text: 'Approve the ticket?', blocks: BUTTON });\n"
    "});\n"
    "app.action('approve', async ({ ack, respond }) => { await ack(); await respond({ text: 'Approved', replace_original: true }); });\n"
    "app.view('ticket_modal', async ({ ack, view, client, body }) => {\n"
    "  const t = view.state.values.title.t.value;\n"
    "  if (t.length < 5) { await ack({ response_action: 'errors', errors: { title: 'Too short' } }); return; }\n"
    "  await ack();\n"
    "  await client.chat.postMessage({ channel: '%s', text: 'Ticket filed: ' + t });\n"
    "});\n"
    "app.message('pick a fruit', async ({ say }) => { await say({ text: 'Pick one', blocks: PICKER }); });\n"
    "app.options('fruit', async ({ options, ack }) => { await ack(options.value === 'gr' ? FRUIT : { options: [] }); });\n"
    "app.message('show cards', async ({ say }) => { await say({ text: 'Cards', blocks: CARDS }); });\n"
    "app.action('card_go', async ({ ack, body, respond }) => {\n"
    "  await ack();\n"
    "  await respond({ text: 'Card ' + body.actions[0].block_id + ' ' + body.actions[0].value, replace_original: true });\n"
    "});\n"
    "app.message('show newer', async ({ say }) => { await say({ text: 'Newer', blocks: NEWER }); });\n"
    "const pressed = async ({ ack, action, say }) => { await ack(); await say(action.type + ' ' + action.action_id + ' ' + action.block_id + ' ' + action.value); };\n"
    "app.action('deep_go', pressed);\n"
    "app.action('row_open', pressed);\n"
    "app.action('rate', pressed);\n"
    "app.action('del', pressed);\n"
    "app.command('/note', async ({ command, ack, client }) => { await ack(); await client.views.open({ trigger_id: command.trigger_id, view: NOTE }); });\n"
    "app.view('note_modal', async ({ ack, view, client }) => {\n"
    "  await ack();\n"
    "  const r = view.state.values.note.rt;\n"
    "  await client.chat.postMessage({ channel: '%s', text: 'Note: ' + r.type + ' ' + r.rich_text_value.elements[0].elements[0].text });\n"
    "});\n";

/* The same listeners in Python, some written `def` and some `async def`. */
static const char PY[] =
    "import json\n"
    "MODAL = json.loads(r'''%s''')\n"
    "BUTTON = json.loads(r'''%s''')\n"
    "PICKER = json.loads(r'''%s''')\n"
    "FRUIT = json.loads(r'''%s''')\n"
    "CARDS = json.loads(r'''%s''')\n"
    "NEWER = json.loads(r'''%s''')\n"
    "NOTE = json.loads(r'''%s''')\n"
    "@app.message('hello')\n"
    "def hello(say):\n"
    "    say('Hey there')\n"
    "@app.event('app_mention')\n"
    "def mention(event, say):\n"
    "    say(text='On it', thread_ts=event['ts'])\n"
    "@app.event('reaction_added')\n"
    "async def reaction(event, client):\n"
    "    await client.chat_postMessage(channel=event['item']['channel'], text='Noted')\n"
    "@app.command('/ticket')\n"
    "def ticket(command, ack, client, say):\n"
    "    ack()\n"
    "    client.views_open(trigger_id=command['trigger_id'], view=MODAL)\n"
    "    say(text='Approve the ticket?', blocks=BUTTON)\n"
    "@app.action('approve')\n"
    "async def approve(ack, respond):\n"
    "    await ack()\n"
    "    await respond(text='Approved', replace_original=True)\n"
    "@app.view('ticket_modal')\n"
    "def filed(ack, view, client):\n"
    "    t = view['state']['values']['title']['t']['value']\n"
    "    if len(t) < 5:\n"
    "        ack(response_action='errors', errors={'title': 'Too short'})\n"
    "        return\n"
    "    ack()\n"
    "    client.chat_postMessage(channel='%s', text='Ticket filed: ' + t)\n"
    "@app.message('pick a fruit')\n"
    "def pick(say):\n"
    "    say(text='Pick one', blocks=PICKER)\n"
    "@app.options('fruit')\n"
    "def fruit(options, ack):\n"
    "    ack(FRUIT if options['value'] == 'gr' else {'options': []})\n"
    "@app.message('show cards')\n"
    "def cards(say):\n"
    "    say(text='Cards', blocks=CARDS)\n"
    "@app.action('card_go')\n"
    "def card_go(ack, body, respond):\n"
    "    ack()\n"
    "    a = body['actions'][0]\n"
    "    respond(text='Card ' + a['block_id'] + ' ' + a['value'], replace_original=True)\n"
    "@app.message('show newer')\n"
    "def newer(say):\n"
    "    say(text='Newer', blocks=NEWER)\n"
    "def pressed(ack, action, say):\n"
    "    ack()\n"
    "    say('{type} {action_id} {block_id} {value}'.format(**action))\n"
    "for name in ('deep_go', 'row_open', 'rate', 'del'):\n"
    "    app.action(name)(pressed)\n"
    "@app.command('/note')\n"
    "def note(command, ack, client):\n"
    "    ack()\n"
    "    client.views_open(trigger_id=command['trigger_id'], view=NOTE)\n"
    "@app.view('note_modal')\n"
    "def noted(ack, view, client):\n"
    "    ack()\n"
    "    r = view['state']['values']['note']['rt']\n"
    "    client.chat_postMessage(channel='%s', text='Note: ' + r['type'] + ' ' + r['rich_text_value']['elements'][0]['elements'][0]['text'])\n";

static uint8_t *package(const char *mf, const char *entry, const void *code, size_t code_len, size_t *len) {
    int fd = memfd_create("pkg", MFD_CLOEXEC), out = memfd_create("signed", MFD_CLOEXEC);
    ocd_tgz *t = ocd_tgz_create(fd, 0);
    ocd_tgz_file(t, "manifest.json", strlen(mf));
    ocd_tgz_data(t, mf, strlen(mf));
    if (code) { ocd_tgz_file(t, entry, code_len); ocd_tgz_data(t, code, code_len); }
    ocd_tgz_finish(t);
    ocd_tgz_free(t);
    lseek(fd, 0, SEEK_SET);
    ocd_apppkg p;
    uint8_t *b = NULL;
    if (ocd_apppkg_read(fd, &p, NULL, 0) == 0) {
        if (ocd_apppkg_write_signed(out, &p, testpki_leaf_key(1), NULL, 0) == 0) {
            off_t n = lseek(out, 0, SEEK_END);
            b = malloc((size_t)n);
            lseek(out, 0, SEEK_SET);
            *len = b ? (size_t)read(out, b, (size_t)n) : 0;
        }
        ocd_apppkg_free(&p);
    }
    close(fd); close(out);
    return b;
}

/* What the WebAssembly app's post carries: feedback buttons, a newer element. */
static const char WASM_BLOCKS[] = "[{\"type\":\"context_actions\",\"block_id\":\"fb\",\"elements\":[{\"type\":\"feedback_buttons\",\"action_id\":\"rate\",\"positive_button\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Good\"},\"value\":\"up\"},\"negative_button\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Bad\"},\"value\":\"down\"}}]}]";

/* The WebAssembly app: every run posts "Filed from WebAssembly" in channel
 * `chs` through openchime.call("api", ...) and answers {"text":"Filed"}. Its
 * strings sit in its second page, past any input: the method, the call's arguments, the
 * answer. Its length, or 0. */
static size_t wasm_app(const char *chs, uint8_t *out, size_t cap) {
    static char data[1200];
    static uint8_t body[64];
    char args[1000];
    static const char ACK[] = "{\"text\":\"Filed\"}";
    int an = snprintf(args, sizeof args, "{\"method\":\"chat.postMessage\",\"args\":{\"channel\":\"%s\",\"text\":\"Filed from WebAssembly\",\"blocks\":%s}}", chs, WASM_BLOCKS);
    snprintf(data, sizeof data, "api%s%s", args, ACK);
    uint32_t at_args = 65539, at_ack = 65539 + (uint32_t)an, ack_n = sizeof ACK - 1;
    /* i32.const n, as a signed LEB of up to three bytes (every value here is below 2^20) */
    size_t k = 0;
    #define I32(v) do { uint32_t v_ = (v); body[k++] = 0x41; body[k++] = (uint8_t)(0x80 | (v_ & 0x7f)); \
                        body[k++] = (uint8_t)(0x80 | ((v_ >> 7) & 0x7f)); body[k++] = (uint8_t)((v_ >> 14) & 0x3f); } while (0)
    body[k++] = 0x00;                                    /* no locals */
    I32(65536); I32(3); I32(at_args); I32((uint32_t)an);
    body[k++] = 0x10; body[k++] = 0x00; body[k++] = 0x1a;   /* call openchime.call; drop */
    I32(at_ack); body[k++] = 0xad; body[k++] = 0x42; body[k++] = 0x20; body[k++] = 0x86;
    I32(ack_n); body[k++] = 0xad; body[k++] = 0x84; body[k++] = 0x0b;
    #undef I32
    wm_spec s = { .imports = WM_CALL, .pages = 2, .data_at = 65536, .data = data, .nf = 2,
                  .f = { WM_F("oc_alloc", 0, WM_ALLOC), { "oc_dispatch", 1, body, k } } };
    return wm_build(&s, out, cap);
}

/* Uploaded by alice and approved: its install, bot and tokens. */
static int install(flow *f) {
    static const char HEAD[] = "{\"schema\":1,\"id\":\"ticketer\",\"name\":\"Ticketer\",\"description\":\"Files tickets.\","
        "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},"
        "\"scopes\":[\"chat:write\",\"channels:history\",\"app_mentions:read\",\"reactions:read\",\"commands\"],"
        "\"events\":[\"message\",\"app_mention\",\"reaction_added\"],"
        "\"commands\":[{\"name\":\"ticket\",\"description\":\"File a ticket\",\"scope\":\"workspace\"},"
        "{\"name\":\"note\",\"description\":\"Leave a note\",\"scope\":\"workspace\"}],";
    static char js[16384];
    char mf[2048], chs[24], newer[2048];
    snprintf(chs, sizeof chs, "C%llu", (unsigned long long)f->ch);
    snprintf(newer, sizeof newer, NEWER_FMT, (unsigned long long)f->ua);
    snprintf(mf, sizeof mf, "%s%s}", HEAD,
             f->mode == MODE_HTTP ? "\"type\":\"external\",\"delivery\":\"http\",\"urls\":{\"events\":\"https://bolt.example/slack/events\","
                                    "\"interactivity\":\"https://bolt.example/slack/events\",\"commands\":\"https://bolt.example/slack/events\"}"
             : f->mode == MODE_SOCKET ? "\"type\":\"external\",\"delivery\":\"socket\""
             : f->mode == MODE_PYTHON ? "\"type\":\"in-workspace\",\"entry\":\"main.py\""
             : "\"type\":\"in-workspace\",\"entry\":\"main.js\"");
    snprintf(js, sizeof js, f->mode == MODE_PYTHON ? PY : JS, MODAL, BUTTON, PICKER, FRUIT, CARDS, newer, NOTE, chs, chs);
    size_t len = 0, wn = 0;
    static uint8_t wasm[4096];
    if (f->mode == MODE_WASM) {
        /* A command, then nothing else: it has no events to be sent. */
        snprintf(mf, sizeof mf, "{\"schema\":1,\"id\":\"ticketer\",\"name\":\"Ticketer\",\"description\":\"Files tickets.\","
                 "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},"
                 "\"scopes\":[\"chat:write\",\"commands\"],"
                 "\"commands\":[{\"name\":\"ticket\",\"description\":\"File a ticket\",\"scope\":\"workspace\"}],"
                 "\"type\":\"in-workspace\",\"entry\":\"app/main.wasm\"}");
        wn = wasm_app(chs, wasm, sizeof wasm);
        if (!wn) return -1;
    }
    uint8_t *pkg = f->mode == MODE_WASM ? package(mf, "app/main.wasm", wasm, wn, &len)
                                        : package(mf, f->mode == MODE_PYTHON ? "main.py" : "main.js", LISTENS_HERE(f->mode) ? js : NULL, strlen(js), &len);
    if (!pkg) return -1;
    static uint8_t buf[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w;
    for (size_t off = 0; off < len; off += OCW_APP_PIECE) {
        size_t n = len - off < OCW_APP_PIECE ? len - off : OCW_APP_PIECE;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_app_upload u = { (uint32_t)len, (uint32_t)off, { pkg + off, n } };
        if (ocw_encode_app_upload(&w, OCW_PROTOCOL_VERSION, &u) != OCW_OK || send_bytes(&f->a, buf, w.len) != 0) { free(pkg); return -1; }
    }
    free(pkg);
    ocw_rbuf p;
    ocw_app_info info;
    if (read_type(&f->a, OCW_MSG_APP_INFO, &p) != 0 || ocw_decode_app_info(&p, &info) != OCW_OK || !info.pending) return -1;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_decide_app d = { info.id, 1 };
    if (ocw_encode_decide_app(&w, OCW_PROTOCOL_VERSION, &d) != OCW_OK || send_bytes(&f->a, buf, w.len) != 0) return -1;
    f->install = info.id;
    if (f->mode < MODE_INWS) {
        ocw_app_secrets sec;
        if (read_type(&f->a, OCW_MSG_APP_SECRETS, &p) != 0 || ocw_decode_app_secrets(&p, &sec) != OCW_OK) return -1;
        snprintf(f->bot_token, sizeof f->bot_token, "%.*s", (int)sec.bot_token.len, (const char *)sec.bot_token.ptr);
        snprintf(f->app_token, sizeof f->app_token, "%.*s", (int)sec.app_level_token.len, (const char *)sec.app_level_token.ptr);
        snprintf(g_signing, sizeof g_signing, "%.*s", (int)sec.signing_secret.len, (const char *)sec.signing_secret.ptr);
    }
    if (read_type(&f->a, OCW_MSG_APP_INFO, &p) != 0 || ocw_decode_app_info(&p, &info) != OCW_OK || info.pending) return -1;
    f->bot = info.bot_user_id;
    /* alice asks the bot into the channel. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_member_op inv = { f->ch, f->bot };
    if (ocw_encode_invite_to_channel(&w, OCW_PROTOCOL_VERSION, &inv) != OCW_OK || send_bytes(&f->a, buf, w.len) != 0) return -1;
    return f->bot && read_type(&f->a, OCW_MSG_CHANNEL_INFO, &p) == 0 ? 0 : -1;
}

static int app_act_v(cl *c, uint64_t ch, uint64_t mid, uint16_t block, int16_t el, const char *value) {
    uint8_t buf[256]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_app_action m = { OCW_APP_SURFACE_MESSAGE, ch, mid, 0, block, el, ocw_slice_str(value) };
    return ocw_encode_app_action(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK ? send_bytes(c, buf, w.len) : -1;
}
static int app_act(cl *c, uint64_t ch, uint64_t mid, uint16_t block, int16_t el) {
    uint8_t buf[256]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_app_action m = { OCW_APP_SURFACE_MESSAGE, ch, mid, 0, block, el, ocw_slice_str("") };
    return ocw_encode_app_action(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK ? send_bytes(c, buf, w.len) : -1;
}
static int app_submit(cl *c, uint64_t view, const char *values) {
    uint8_t buf[512]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_app_view_submit m = { view, 0, ocw_slice_str(values) };
    return ocw_encode_app_view_submit(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK ? send_bytes(c, buf, w.len) : -1;
}
static int app_run(cl *c, uint64_t ch, const char *text) {
    uint8_t buf[512]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_app_run r = { ch, 0, 0, 0, OCW_APP_RUN_COMMAND, ocw_slice_str(text) };
    return ocw_encode_app_run(&w, OCW_PROTOCOL_VERSION, &r) == OCW_OK ? send_bytes(c, buf, w.len) : -1;
}
static int app_opts(cl *c, uint32_t request, uint64_t ch, uint64_t mid, const char *query) {
    uint8_t buf[512]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_app_options_get m = { request, OCW_APP_SURFACE_MESSAGE, ch, mid, 0, 0, 0, ocw_slice_str(query) };
    return ocw_encode_app_options_get(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK ? send_bytes(c, buf, w.len) : -1;
}
/* The APP_OPTIONS answering `request`: its options and why none. */
static int opts_got(cl *c, uint32_t request, char *opts, size_t cap, char *why, size_t wcap) {
    for (int i = 0; i < 50; i++) {
        ocw_rbuf p; ocw_app_options o;
        if (read_type(c, OCW_MSG_APP_OPTIONS, &p) == 0 && ocw_decode_app_options(&p, &o) == OCW_OK) {
            if (o.request != request) continue;
            snprintf(opts, cap, "%.*s", (int)o.options.len, (const char *)o.options.ptr);
            snprintf(why, wcap, "%.*s", (int)o.error.len, (const char *)o.error.ptr);
            return 1;
        }
        (void)ocd_netloop_seam_apprt_wait(T, 100);
    }
    return 0;
}
/* The next APP_VIEW alice is sent, of `op`: its view, and its view or errors text. */
static int view_got(cl *c, uint8_t op, uint64_t *view, char *text, size_t cap) {
    ocw_rbuf p; ocw_app_view v;
    if (read_type(c, OCW_MSG_APP_VIEW, &p) != 0 || ocw_decode_app_view(&p, &v) != OCW_OK) return 0;
    if (view) *view = v.view_id;
    if (text) snprintf(text, cap, "%.*s", (int)(v.errors.len ? v.errors.len : v.view.len),
                       (const char *)(v.errors.len ? v.errors.ptr : v.view.ptr));
    return v.op == op;
}

static void run_flow(int mode) {
    printf("  appflow: %s\n", MODE_NAME[mode]);
    flow f;
    memset(&f, 0, sizeof f);
    f.mode = mode;
    ocd_activity_start(OCD_DEPLOY_MANAGED);     /* rt_settle reads its count of the apps' jobs */
    char cfgerr[160];
    snprintf(g_db, sizeof g_db, "%s/appflow-%d.db", g_dir, mode);
    ocd_apphost *host = NULL;
    ocd_apprt *rt = NULL;
    if (mode >= MODE_INWS) {
        host = ocd_apphost_new(ocd_netloop_apprt_loop, NULL);
        ocd_apprt_limits l;
        ocd_apprt_limits_default(&l, 1);
        ocd_apprt_host ah = { host, ocd_apphost_call, ocd_netloop_apprt_quarantined, ocd_netloop_apprt_done, ocd_apprt_prelude(), ocd_apprt_prelude_python() };
        rt = host ? ocd_apprt_new(&l, &ah) : NULL;
        CHECK(rt != NULL);
        if (!rt) { ocd_apphost_free(host); return; }
        ocd_netloop_set_apprt(rt, host);
    }
    if (mode == MODE_HTTP) {
        f.o = ocd_webhooks_out_new((const uint8_t *)"0123456789abcdef0123456789abcdef", stub_send, NULL, NULL);
        CHECK(f.o != NULL);
        ocd_netloop_set_webhooks_out(f.o);
    }
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    unlink(g_db);
    W = ocd_dbwriter_seam_start_inline(g_db);
    T = W ? ocd_netloop_seam_start(W) : NULL;
    CHECK(T != NULL);
    if (!T) goto out;
    ocd_dbwriter_seam_set_pw_mem(W, PW_KIB);
    g_answers = g_sent = 0;
    ocd_webapi_seam_on_traffic(on_answered, on_sent, NULL);
    f.ua = ocd_dbwriter_register_local(W, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB);
    CHECK(f.ua != 0 && ocd_apppkg_seam_trust(testpki_leaf_key(1)) == 0);
    CHECK(sign_in(&f.a, "alice", f.ua) == 0);
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_rbuf p;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_create_channel cc = { ocw_slice_str("support"), 1, {0}, {0} };
        ocw_channel_info ci;
        CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cc) == OCW_OK && send_bytes(&f.a, buf, w.len) == 0 &&
              read_type(&f.a, OCW_MSG_CHANNEL_INFO, &p) == 0 && ocw_decode_channel_info(&p, &ci) == OCW_OK);
        f.ch = ci.channel_id;
    }
    CHECK(install(&f) == 0);
    if (!f.bot) goto out;
    static char resp[65536], got[16384], body[16384], enc[8192];
    char q[400];

    if (mode >= MODE_INWS) {
        for (int i = 0; i < 50 && !ocd_apprt_loaded(rt, f.install); i++) (void)ocd_netloop_seam_apprt_wait(T, 100);
        CHECK(ocd_apprt_loaded(rt, f.install));
    } else {
        /* At its start, Bolt's auth.test: its team, its bot's user and bot ids. */
        CHECK(bolt_call(&f, "auth.test", "x=1", resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
        char uid[40];
        snprintf(uid, sizeof uid, "\"user_id\":\"U%llu\"", (unsigned long long)f.bot);
        take(resp, "\"team_id\":\"", "\"", f.team, sizeof f.team);
        CHECK(strstr(resp, uid) && strstr(resp, "\"bot_id\":\"B") && f.team[0] == 'T');
    }
    if (mode == MODE_SOCKET) {
        CHECK(http("POST", "/api/apps.connections.open", f.app_token, FORM, "", resp, sizeof resp) == 200);
        char url[400];
        take(resp, "\"url\":\"", "\"", url, sizeof url);
        const char *pp = strstr(url, "/apps/socket?ticket=");
        CHECK(pp != NULL);
        char up[600];
        int n = snprintf(up, sizeof up, "GET %s HTTP/1.1\r\nHost: chat.test\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n", pp ? pp : "/");
        f.ws = ocd_netloop_seam_open_http(T, "127.0.0.1", 0);
        CHECK(f.ws && send_bytes(&(cl){ .id = f.ws }, (const uint8_t *)up, (size_t)n) == 0);
        CHECK(heard(f.ws, got, sizeof got) > 0 && strstr(got, "{\"type\":\"hello\""));
        const char *hello = strstr(got, "{\"type\":\"hello\"");
        if (hello) described(&g_aa, "SocketHello", hello, json_len(hello), "Socket Mode's hello");
    }

    if (mode == MODE_WASM) {
        /* The command, run by the module: acknowledged with its text, and a
         * post by chat.postMessage, as the app's bot. */
        CHECK(app_run(&f.a, f.ch, "/ticket printer") == 0);
        rt_settle();
        CHECK(bot_said(&f, "Filed from WebAssembly", 0));
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE channel_id=%llu AND author_id=%llu;",
                 (unsigned long long)f.ch, (unsigned long long)f.bot);
        CHECK(db_int(q) == 1);
        /* Its post's blocks kept; its feedback button pressed: block_actions
         * reaches the module, which runs and posts again. */
        snprintf(q, sizeof q, "SELECT m.id FROM messages m JOIN message_blocks b ON b.message_id=m.id WHERE m.channel_id=%llu AND m.author_id=%llu "
                              "AND CAST(b.blocks AS TEXT) LIKE '%%\"feedback_buttons\"%%';", (unsigned long long)f.ch, (unsigned long long)f.bot);
        const uint64_t mw = (uint64_t)db_int(q);
        CHECK(mw > 0);
        CHECK(app_act_v(&f.a, f.ch, mw, 0, 0, "down") == 0);
        rt_settle();
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE channel_id=%llu AND author_id=%llu;",
                 (unsigned long long)f.ch, (unsigned long long)f.bot);
        int twice = db_int(q);
        for (int i = 0; i < 50 && twice != 2; i++) { (void)ocd_netloop_seam_apprt_wait(T, 100); twice = db_int(q); }
        CHECK(twice == 2);
        /* A value not one of its buttons': refused, the module not run. */
        CHECK(app_act_v(&f.a, f.ch, mw, 0, 0, "sideways") == 0);
        rt_settle();
        CHECK(db_int(q) == 2);
        goto out;
    }

    /* 1. A message: event_callback, as Bolt routes it; `say` posts. */
    const uint64_t m1 = post(&f.a, f.ch, "hello there, bot", 0x41);
    CHECK(m1 != 0);
    if (LISTENS_HERE(mode)) { pass_ms(1100); rt_settle(); }
    else {
        CHECK(app_heard(&f, 1, "\"text\":\"hello there, bot\"", got, sizeof got));
        char want[120];
        snprintf(want, sizeof want, "\"api_app_id\":\"A%llu\"", (unsigned long long)f.install);
        CHECK(strstr(got, "\"type\":\"event_callback\"") && strstr(got, "\"team_id\":\"T") && strstr(got, want) &&
              strstr(got, "\"event_id\":\"Ev") && strstr(got, "\"event_time\":") && strstr(got, "\"authorizations\":[{") && strstr(got, "\"team_id\":\"T") &&
              strstr(got, "\"is_bot\":true") && strstr(got, "\"event\":{\"type\":\"message\""));
        snprintf(want, sizeof want, "\"channel\":\"C%llu\"", (unsigned long long)f.ch);
        CHECK(strstr(got, want) && strstr(got, "\"ts\":\""));
        snprintf(body, sizeof body, "channel=C%llu&text=Hey%%20there", (unsigned long long)f.ch);
        CHECK(bolt_call(&f, "chat.postMessage", body, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    }
    CHECK(bot_said(&f, "Hey there", 0));

    /* 2. A mention: app_mention with the <@U> link; answered in its thread. */
    const uint64_t m2 = post(&f.a, f.ch, "@Ticketer status", 0x42);
    CHECK(m2 != 0);
    if (LISTENS_HERE(mode)) { pass_ms(1100); rt_settle(); }
    else {
        char want[80], ts[40];
        snprintf(want, sizeof want, "\"text\":\"<@U%llu> status\"", (unsigned long long)f.bot);
        CHECK(app_heard(&f, 1, "\"type\":\"app_mention\"", got, sizeof got) && strstr(got, want));
        take(strstr(got, "\"type\":\"app_mention\""), "\"ts\":\"", "\"", ts, sizeof ts);
        CHECK(ts[0] != '\0');
        snprintf(body, sizeof body, "channel=C%llu&thread_ts=%s&text=On%%20it", (unsigned long long)f.ch, ts);
        CHECK(bolt_call(&f, "chat.postMessage", body, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    }
    CHECK(bot_said(&f, "On it", m2));

    /* 3. A reaction: reaction_added, its item's channel and ts. */
    {
        uint8_t buf[128]; ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_react r = { f.ch, m1, ocw_slice_str("eyes"), OCW_REACT_ADD };
        CHECK(ocw_encode_react(&w, OCW_PROTOCOL_VERSION, &r) == OCW_OK && send_bytes(&f.a, buf, w.len) == 0);
    }
    if (LISTENS_HERE(mode)) { pass_ms(1100); rt_settle(); }
    else {
        char want[80];
        snprintf(want, sizeof want, "\"item\":{\"type\":\"message\",\"channel\":\"C%llu\",\"ts\":\"", (unsigned long long)f.ch);
        CHECK(app_heard(&f, 1, "\"type\":\"reaction_added\"", got, sizeof got) && strstr(got, want) && strstr(got, "\"reaction\":\""));
        snprintf(body, sizeof body, "channel=C%llu&text=Noted", (unsigned long long)f.ch);
        CHECK(bolt_call(&f, "chat.postMessage", body, resp, sizeof resp) == 200);
    }
    CHECK(bot_said(&f, "Noted", 0));

    /* 4. The slash command: its fields as Bolt reads them; acknowledged;
     * views.open with the trigger, the view a JSON form field; a button posted. */
    CHECK(app_run(&f.a, f.ch, "/ticket printer") == 0);
    if (LISTENS_HERE(mode)) rt_settle();
    else {
        CHECK(app_heard(&f, 0, "ticket", got, sizeof got));
        char cmd[40], text[40], trig[80], rurl[300], chid[40], uid[40], team[40];
        if (mode == MODE_HTTP) {
            form_get(got, "command", cmd, sizeof cmd); form_get(got, "text", text, sizeof text);
            form_get(got, "trigger_id", trig, sizeof trig); form_get(got, "response_url", rurl, sizeof rurl);
            form_get(got, "channel_id", chid, sizeof chid); form_get(got, "user_id", uid, sizeof uid); form_get(got, "team_id", team, sizeof team);
        } else {
            take(got, "\"command\":\"", "\"", cmd, sizeof cmd); take(got, "\"text\":\"", "\"", text, sizeof text);
            take(got, "\"trigger_id\":\"", "\"", trig, sizeof trig); take(got, "\"response_url\":\"", "\"", rurl, sizeof rurl);
            take(got, "\"channel_id\":\"", "\"", chid, sizeof chid); take(got, "\"user_id\":\"", "\"", uid, sizeof uid);
            take(got, "\"team_id\":\"", "\"", team, sizeof team);
        }
        char wantc[40], wantu[40];
        snprintf(wantc, sizeof wantc, "C%llu", (unsigned long long)f.ch);
        snprintf(wantu, sizeof wantu, "U%llu", (unsigned long long)f.ua);
        CHECK(!strcmp(cmd, "/ticket") && !strcmp(text, "printer") && trig[0] && !strncmp(rurl, "https://", 8) &&
              !strcmp(chid, wantc) && !strcmp(uid, wantu) && !strcmp(team, f.team));
        urlenc(MODAL, enc, sizeof enc);
        snprintf(body, sizeof body, "trigger_id=%s&view=%s", trig, enc);
        CHECK(bolt_call(&f, "views.open", body, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
        urlenc(BUTTON, enc, sizeof enc);
        snprintf(body, sizeof body, "channel=C%llu&text=Approve%%20the%%20ticket%%3F&blocks=%s", (unsigned long long)f.ch, enc);
        CHECK(bolt_call(&f, "chat.postMessage", body, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    }
    uint64_t view = 0;
    char vt[4096];
    CHECK(view_got(&f.a, OCW_APP_VIEW_OPEN, &view, vt, sizeof vt) && view && strstr(vt, "\"callback_id\":\"ticket_modal\""));
    CHECK(bot_said(&f, "Approve the ticket?", 0));
    snprintf(q, sizeof q, "SELECT id FROM messages WHERE channel_id=%llu AND author_id=%llu AND CAST(body AS TEXT) LIKE 'Approve the ticket?%%';",
             (unsigned long long)f.ch, (unsigned long long)f.bot);
    const uint64_t mb = (uint64_t)db_int(q);
    CHECK(mb > 0);

    /* 5. The button: block_actions in a `payload` field; respond, a JSON
     * POST to the response_url with no token, replaces the message. */
    CHECK(app_act(&f.a, f.ch, mb, 0, -1) == 0);
    if (LISTENS_HERE(mode)) rt_settle();
    else {
        CHECK(app_heard(&f, 0, "block_actions", got, sizeof got));
        CHECK(strstr(got, "\"type\":\"block_actions\"") && strstr(got, "\"action_id\":\"approve\"") && strstr(got, "\"value\":\"t1\"") &&
              strstr(got, "\"trigger_id\":\"") && strstr(got, "\"user\":{\"id\":\"U") && strstr(got, "\"team\":{\"id\":\"T"));
        char rurl[300];
        take(got, "\"response_url\":\"", "\"", rurl, sizeof rurl);
        const char *rp = strstr(rurl, "/apps/response/");
        CHECK(rp && http("POST", rp, NULL, "application/json", "{\"replace_original\":true,\"text\":\"Approved\"}", resp, sizeof resp) == 200);
    }
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE id=%llu AND CAST(body AS TEXT)='Approved';", (unsigned long long)mb);
    int replaced = db_int(q);
    for (int i = 0; LISTENS_HERE(mode) && i < 50 && replaced != 1; i++) { (void)ocd_netloop_seam_apprt_wait(T, 100); replaced = db_int(q); }
    CHECK(replaced == 1);

    /* 6. The modal: view_submission with its state; `errors` shown, then taken
     * and what it was given posted. */
    g_reply = "{\"response_action\":\"errors\",\"errors\":{\"title\":\"Too short\"}}";
    CHECK(app_submit(&f.a, view, "0\x1f" "0\x1f" "pc") == 0);
    if (LISTENS_HERE(mode)) rt_settle();
    else {
        CHECK(app_heard(&f, 0, "view_submission", got, sizeof got));
        CHECK(strstr(got, "\"type\":\"view_submission\"") && strstr(got, "\"callback_id\":\"ticket_modal\"") &&
              strstr(got, "\"state\":{\"values\":{\"title\":{\"t\":{\"type\":\"plain_text_input\",\"value\":\"pc\"}}}}"));
    }
    CHECK(view_got(&f.a, OCW_APP_VIEW_ERRORS, NULL, vt, sizeof vt) && strstr(vt, "\"title\":\"Too short\""));
    g_reply = "";
    CHECK(app_submit(&f.a, view, "0\x1f" "0\x1f" "Printer on fire") == 0);
    if (LISTENS_HERE(mode)) rt_settle();
    else {
        CHECK(app_heard(&f, 0, "view_submission", got, sizeof got) && strstr(got, "\"value\":\"Printer on fire\""));
        snprintf(body, sizeof body, "channel=C%llu&text=Ticket%%20filed%%3A%%20Printer%%20on%%20fire", (unsigned long long)f.ch);
        CHECK(bolt_call(&f, "chat.postMessage", body, resp, sizeof resp) == 200);
    }
    CHECK(view_got(&f.a, OCW_APP_VIEW_CLOSE, NULL, NULL, 0));
    CHECK(bot_said(&f, "Ticket filed: Printer on fire", 0));

    /* 7. An external select: what alice types reaches the app as
     * block_suggestion; the option groups it answers are what she is offered. */
    CHECK(post(&f.a, f.ch, "pick a fruit", 0x47) != 0);
    if (LISTENS_HERE(mode)) { pass_ms(1100); rt_settle(); }
    else {
        CHECK(app_heard(&f, 1, "\"text\":\"pick a fruit\"", got, sizeof got));
        urlenc(PICKER, enc, sizeof enc);
        snprintf(body, sizeof body, "channel=C%llu&text=Pick%%20one&blocks=%s", (unsigned long long)f.ch, enc);
        CHECK(bolt_call(&f, "chat.postMessage", body, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    }
    CHECK(bot_said(&f, "Pick one", 0));
    snprintf(q, sizeof q, "SELECT id FROM messages WHERE channel_id=%llu AND author_id=%llu AND CAST(body AS TEXT)='Pick one';",
             (unsigned long long)f.ch, (unsigned long long)f.bot);
    const uint64_t mp = (uint64_t)db_int(q);
    CHECK(mp > 0);
    g_reply = FRUIT;
    CHECK(app_opts(&f.a, 7, f.ch, mp, "gr") == 0);
    if (LISTENS_HERE(mode)) rt_settle();
    else {
        CHECK(app_heard(&f, 0, "block_suggestion", got, sizeof got));
        CHECK(strstr(got, "\"type\":\"block_suggestion\"") && strstr(got, "\"action_id\":\"fruit\"") && strstr(got, "\"block_id\":\"pick\"") &&
              strstr(got, "\"value\":\"gr\"") && strstr(got, "\"user\":{\"id\":\"U") && strstr(got, "\"team\":{\"id\":\"T"));
    }
    {
        char opts[2048], why[200];
        CHECK(opts_got(&f.a, 7, opts, sizeof opts, why, sizeof why) && strstr(opts, "\"option_groups\"") &&
              strstr(opts, "\"value\":\"apple\"") && strstr(opts, "\"value\":\"grape\"") && !why[0]);
    }
    g_reply = "";

    /* 8. A card's button inside a carousel: block_actions naming its card;
     * respond replaces the message. */
    CHECK(post(&f.a, f.ch, "show cards", 0x48) != 0);
    if (LISTENS_HERE(mode)) { pass_ms(1100); rt_settle(); }
    else {
        CHECK(app_heard(&f, 1, "\"text\":\"show cards\"", got, sizeof got));
        urlenc(CARDS, enc, sizeof enc);
        snprintf(body, sizeof body, "channel=C%llu&text=Cards&blocks=%s", (unsigned long long)f.ch, enc);
        CHECK(bolt_call(&f, "chat.postMessage", body, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    }
    CHECK(bot_said(&f, "Cards", 0));
    snprintf(q, sizeof q, "SELECT id FROM messages WHERE channel_id=%llu AND author_id=%llu AND CAST(body AS TEXT)='Cards';",
             (unsigned long long)f.ch, (unsigned long long)f.bot);
    const uint64_t mc = (uint64_t)db_int(q);
    CHECK(mc > 0);
    CHECK(app_act(&f.a, f.ch, mc, 0, 1) == 0);
    if (LISTENS_HERE(mode)) rt_settle();
    else {
        CHECK(app_heard(&f, 0, "block_actions", got, sizeof got));
        CHECK(strstr(got, "\"type\":\"button\",\"action_id\":\"card_go\",\"block_id\":\"card2\",\"value\":\"c2\""));
        char rurl[300];
        take(got, "\"response_url\":\"", "\"", rurl, sizeof rurl);
        const char *rp = strstr(rurl, "/apps/response/");
        CHECK(rp && http("POST", rp, NULL, "application/json", "{\"replace_original\":true,\"text\":\"Card card2 c2\"}", resp, sizeof resp) == 200);
    }
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE id=%llu AND CAST(body AS TEXT)='Card card2 c2';", (unsigned long long)mc);
    replaced = db_int(q);
    for (int i = 0; LISTENS_HERE(mode) && i < 50 && replaced != 1; i++) { (void)ocd_netloop_seam_apprt_wait(T, 100); replaced = db_int(q); }
    CHECK(replaced == 1);

    /* 9. The newer blocks: a container's button and a data table's action
     * cell inside a layout, feedback buttons and an icon button, each reaching
     * the app with its type, its action, the block holding it and its value. */
    CHECK(post(&f.a, f.ch, "show newer", 0x49) != 0);
    if (LISTENS_HERE(mode)) { pass_ms(1100); rt_settle(); }
    else {
        CHECK(app_heard(&f, 1, "\"text\":\"show newer\"", got, sizeof got));
        char newer[2048];
        snprintf(newer, sizeof newer, NEWER_FMT, (unsigned long long)f.ua);
        urlenc(newer, enc, sizeof enc);
        snprintf(body, sizeof body, "channel=C%llu&text=Newer&blocks=%s", (unsigned long long)f.ch, enc);
        CHECK(bolt_call(&f, "chat.postMessage", body, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    }
    CHECK(bot_said(&f, "Newer", 0));
    snprintf(q, sizeof q, "SELECT id FROM messages WHERE channel_id=%llu AND author_id=%llu AND CAST(body AS TEXT) LIKE 'Newer%%';",
             (unsigned long long)f.ch, (unsigned long long)f.bot);
    const uint64_t mn = (uint64_t)db_int(q);
    CHECK(mn > 0);
    static const struct { uint16_t block; int16_t el; const char *value, *type, *action, *block_id, *said_value; } PRESS[] = {
        { 0, 0, "",     "button",           "deep_go",  "deep", "g" },
        { 0, 1, "",     "button",           "row_open", "tbl",  "r1" },
        { 1, 0, "down", "feedback_buttons", "rate",     "fb",   "down" },
        { 1, 0, "up",   "feedback_buttons", "rate",     "fb",   "up" },
        { 1, 1, "",     "icon_button",      "del",      "fb",   "d1" },
    };
    for (size_t k = 0; k < sizeof PRESS / sizeof PRESS[0]; k++) {
        char want[300], says[200];
        snprintf(says, sizeof says, "%s %s %s %s", PRESS[k].type, PRESS[k].action, PRESS[k].block_id, PRESS[k].said_value);
        CHECK(app_act_v(&f.a, f.ch, mn, PRESS[k].block, PRESS[k].el, PRESS[k].value) == 0);
        if (LISTENS_HERE(mode)) rt_settle();
        else {
            snprintf(want, sizeof want, "\"type\":\"%s\",\"action_id\":\"%s\",\"block_id\":\"%s\",\"value\":\"%s\"",
                     PRESS[k].type, PRESS[k].action, PRESS[k].block_id, PRESS[k].said_value);
            CHECK(app_heard(&f, 0, "block_actions", got, sizeof got) && strstr(got, want));
            if (!strstr(got, want)) printf("    press %zu: %.400s\n", k, got);
            urlenc(says, enc, sizeof enc);
            snprintf(body, sizeof body, "channel=C%llu&text=%s", (unsigned long long)f.ch, enc);
            CHECK(bolt_call(&f, "chat.postMessage", body, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
        }
        CHECK(bot_said(&f, says, 0));
    }

    /* 10. A modal with an alert and a rich text input: its words reach the
     * app as rich_text_value, as Slack gives them. */
    CHECK(app_run(&f.a, f.ch, "/note") == 0);
    if (LISTENS_HERE(mode)) rt_settle();
    else {
        CHECK(app_heard(&f, 0, "note", got, sizeof got));
        char trig[80];
        if (mode == MODE_HTTP) form_get(got, "trigger_id", trig, sizeof trig);
        else take(got, "\"trigger_id\":\"", "\"", trig, sizeof trig);
        urlenc(NOTE, enc, sizeof enc);
        snprintf(body, sizeof body, "trigger_id=%s&view=%s", trig, enc);
        CHECK(bolt_call(&f, "views.open", body, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    }
    uint64_t nv = 0;
    CHECK(view_got(&f.a, OCW_APP_VIEW_OPEN, &nv, vt, sizeof vt) && nv && strstr(vt, "\"type\":\"rich_text_input\"") && strstr(vt, "\"type\":\"alert\""));
    CHECK(app_submit(&f.a, nv, "1\x1f" "0\x1f" "Printer is *jammed*") == 0);
    if (LISTENS_HERE(mode)) rt_settle();
    else {
        CHECK(app_heard(&f, 0, "view_submission", got, sizeof got) &&
              strstr(got, "\"state\":{\"values\":{\"note\":{\"rt\":{\"type\":\"rich_text_input\",\"rich_text_value\":{\"type\":\"rich_text\","
                          "\"elements\":[{\"type\":\"rich_text_section\",\"elements\":[{\"type\":\"text\",\"text\":\"Printer is *jammed*\"}]}]}}}}}"));
        if (!strstr(got, "rich_text_value")) printf("    note: %.600s\n", got);
        snprintf(body, sizeof body, "channel=C%llu&text=Note%%3A%%20rich_text_input%%20Printer%%20is%%20*jammed*", (unsigned long long)f.ch);
        CHECK(bolt_call(&f, "chat.postMessage", body, resp, sizeof resp) == 200);
    }
    CHECK(view_got(&f.a, OCW_APP_VIEW_CLOSE, NULL, NULL, 0));
    CHECK(bot_said(&f, "Note: rich_text_input Printer is *jammed*", 0));

    /* Every event delivered, none left to retry. */
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM app_deliveries WHERE install_id=%llu;", (unsigned long long)f.install);
    if (LISTENS_HERE(mode)) { pass_ms(1100); rt_settle(); }
    else (void)app_heard(&f, 1, "\"type\":\"event_callback\"", got, sizeof got);   /* the bot's own posts, heard and acknowledged */
    CHECK(db_int(q) == 0);

out:
    /* Each way, the API answered and the app was sent something, all of it
     * as described. */
    ocd_webapi_seam_on_traffic(NULL, NULL, NULL);
    printf("    %d answers and %d deliveries held to the description\n", g_answers, g_sent);
    CHECK(g_answers > 0 && g_sent > 0);
    cl_close(&f.a);
    if (f.ws) ocd_netloop_seam_hangup(T, f.ws);
    if (T) ocd_netloop_seam_stop(T);
    if (W) ocd_dbwriter_stop(W);
    T = NULL; W = NULL;
    if (f.o) { ocd_netloop_set_webhooks_out(NULL); ocd_webhooks_out_stop(f.o); }
    if (rt) { ocd_netloop_set_apprt(NULL, NULL); ocd_apprt_free(rt); ocd_apphost_free(host); }
    memset(&g_seen, 0, sizeof g_seen);
    unlink(g_db);
}

/* The app as an external one over signed HTTP requests. */
static void test_http_delivery(void) { run_flow(MODE_HTTP); }
/* The same over a connection it opens itself. */
static void test_socket_mode(void) { run_flow(MODE_SOCKET); }
/* The same listeners in JavaScript, in the daemon's runtime. */
static void test_in_workspace(void) { run_flow(MODE_INWS); }
/* And in Python, from a signed package too. */
static void test_in_workspace_python(void) { run_flow(MODE_PYTHON); }
/* A command answered by a WebAssembly module from a signed package. */
static void test_in_workspace_wasm(void) { run_flow(MODE_WASM); }

/* Installed as Bolt's InstallProvider installs an app (docs/details/APPS.md
 * §9.2): the install page asked for with the app's id, scopes, redirect and
 * state and no PKCE; approved by an owner; the code exchanged at
 * oauth.v2.access with the client id and secret, no verifier, as the Web API
 * client sends them; the token then answers auth.test. */
static void test_bolt_install(void) {
    printf("  appflow: installed by Bolt's install flow\n");
    char cfgerr[160];
    snprintf(g_db, sizeof g_db, "%s/appflow-install.db", g_dir);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    unlink(g_db);
    W = ocd_dbwriter_seam_start_inline(g_db);
    T = W ? ocd_netloop_seam_start(W) : NULL;
    CHECK(T != NULL);
    cl a;
    memset(&a, 0, sizeof a);
    static char resp[65536];
    if (!T) goto out;
    ocd_dbwriter_seam_set_pw_mem(W, PW_KIB);
    uint64_t ua = ocd_dbwriter_register_local(W, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB);
    CHECK(ua != 0 && ocd_apppkg_seam_trust(testpki_leaf_key(1)) == 0);
    CHECK(sign_in(&a, "alice", ua) == 0);
    static const char MF[] = "{\"schema\":1,\"id\":\"bolty\",\"name\":\"Bolty\",\"description\":\"Installed by Bolt.\","
        "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"external\","
        "\"delivery\":\"socket\",\"scopes\":[\"chat:write\",\"channels:read\"],"
        "\"urls\":{\"redirect\":[\"https://bolt.example/slack/oauth_redirect\"]}}";
    size_t len = 0;
    uint8_t *pkg = package(MF, NULL, NULL, 0, &len);
    CHECK(pkg != NULL);
    if (!pkg) goto out;
    static uint8_t buf[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_rbuf p;
    for (size_t off = 0; off < len; off += OCW_APP_PIECE) {
        size_t n = len - off < OCW_APP_PIECE ? len - off : OCW_APP_PIECE;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_app_upload u = { (uint32_t)len, (uint32_t)off, { pkg + off, n } };
        CHECK(ocw_encode_app_upload(&w, OCW_PROTOCOL_VERSION, &u) == OCW_OK && send_bytes(&a, buf, w.len) == 0);
    }
    free(pkg);
    /* The client id is the app's id; its secret is shown at upload. */
    char secret[80] = "";
    ocw_app_secrets sec;
    CHECK(read_type(&a, OCW_MSG_APP_SECRETS, &p) == 0 && ocw_decode_app_secrets(&p, &sec) == OCW_OK && sec.client_secret.len == 64);
    snprintf(secret, sizeof secret, "%.*s", (int)sec.client_secret.len, (const char *)sec.client_secret.ptr);

    /* InstallProvider's install URL: scope, state, client_id, redirect_uri. */
    CHECK(http("GET", "/oauth/v2/authorize?scope=chat%3Awrite%2Cchannels%3Aread&state=bolt-state&client_id=bolty"
                      "&redirect_uri=https%3A%2F%2Fbolt.example%2Fslack%2Foauth_redirect", NULL, NULL, NULL, resp, sizeof resp) == 200);
    char request[64], code[16], path[300], loc[600], authcode[96];
    take(resp, "request=", "&\"", request, sizeof request);
    take(resp, ";code=", "&\"", code, sizeof code);
    CHECK(strstr(resp, "Install Bolty") && strlen(code) == 8);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_app_code ac = { OCW_APP_CODE_APPROVE, ocw_slice_str(code) };
    CHECK(ocw_encode_app_code(&w, OCW_PROTOCOL_VERSION, &ac) == OCW_OK && send_bytes(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_APPS_END, &p) == 0);
    snprintf(path, sizeof path, "/oauth/v2/authorize?request=%s&code=%s", request, code);
    CHECK(http("GET", path, NULL, NULL, NULL, resp, sizeof resp) == 302);
    take(resp, "Location: ", "\r", loc, sizeof loc);
    take(loc, "code=", "&", authcode, sizeof authcode);
    CHECK(strncmp(loc, "https://bolt.example/slack/oauth_redirect?code=ocac_", 52) == 0 && strstr(loc, "&state=bolt-state"));

    /* The callback's exchange: client_id, client_secret, code, redirect_uri. */
    char form[600], token[96] = "", bot_user[32] = "";
    snprintf(form, sizeof form, "client_id=bolty&client_secret=%s&code=%s"
             "&redirect_uri=https%%3A%%2F%%2Fbolt.example%%2Fslack%%2Foauth_redirect", secret, authcode);
    CHECK(http("POST", "/api/oauth.v2.access", NULL, FORM, form, resp, sizeof resp) == 200);
    take(resp, "\"access_token\":\"", "\"", token, sizeof token);
    take(resp, "\"bot_user_id\":\"", "\"", bot_user, sizeof bot_user);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, "\"token_type\":\"bot\"") && strstr(resp, "\"app_id\":\"A") &&
          strstr(resp, "\"scope\":\"chat:write,channels:read\"") && strncmp(token, "ocpt_", 5) == 0 && bot_user[0] == 'U');
    /* What the installer stores, and what an app then checks first. */
    CHECK(http("POST", "/api/auth.test", token, FORM, "", resp, sizeof resp) == 200);
    char want[48];
    snprintf(want, sizeof want, "\"user_id\":\"%s\"", bot_user);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, want) && strstr(resp, "\"bot_id\":\"B"));
out:
    cl_close(&a);
    if (T) ocd_netloop_seam_stop(T);
    if (W) ocd_dbwriter_stop(W);
    T = NULL; W = NULL;
    unlink(g_db);
}

int run_appflow_tests(void) {
    printf("test_appflow: one listener-style app over HTTP delivery, over Socket Mode and in the workspace\n");
    if (oc_test_mkdtemp("appflow", g_dir, sizeof g_dir) != 0) {
        printf("  FAIL test_appflow: no directory of its own under $TMPDIR\n");
        return failures + 1;
    }
    char data[600];
    snprintf(data, sizeof data, "%s/data", g_dir);
    mkdir(data, 0700);
    setenv("OPENCHIME_DATA_DIR", data, 1);
    setenv("OPENCHIME_DEV_TEST_HOOKS", "on", 1);
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    CHECK(ocd_webapi_openapi(&g_openapi, "test") == 0 && ocd_webapi_asyncapi(&g_asyncapi, "test") == 0);
    CHECK(oct_json_parse_max(&g_oa, g_openapi.p, g_openapi.len, 1 << 20) == 0 &&
          oct_json_parse_max(&g_aa, g_asyncapi.p, g_asyncapi.len, 1 << 20) == 0);
    test_http_delivery();
    test_socket_mode();
    test_in_workspace();
    test_bolt_install();
    test_in_workspace_python();
    test_in_workspace_wasm();
    oct_json_free(&g_oa);
    oct_json_free(&g_aa);
    ocd_mcp_buf_free(&g_openapi);
    ocd_mcp_buf_free(&g_asyncapi);
    ocs_clock_release();
    unsetenv("OPENCHIME_DATA_DIR");
    unsetenv("OPENCHIME_DEV_TEST_HOOKS");
    char cfgerr[160];
    (void)ocd_config_load(cfgerr, sizeof cfgerr);
    oc_test_rmtree(g_dir);
    return failures;
}
