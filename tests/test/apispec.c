/* The Pulse API's description (docs/details/API.md §12) against the daemon
 * that serves it. The documents build/apispec writes are well-formed: they
 * parse, every schema in them is one the validator checks, and every method,
 * event and scope is there. Then a daemon of its own, through the loop's test
 * seam: an app is installed and every method is called, as its bot, on a
 * workspace the calls themselves fill; each answer is checked against the
 * schema its method names, each method is refused once and the refusal
 * checked against the error's, and every argument a handler reads is one its
 * method declares. A method this test has no call for fails it. */
#include "check.h"
#include "testenv.h"
#include "testsignin.h"
#include "testpki.h"
#include "ocs/clock.h"
#include "ocd/apppkg.h"
#include "ocd/config.h"
#include "ocd/dbwriter.h"
#include "ocd/netloop.h"
#include "ocd/tgz.h"
#include "ocd/webapi.h"
#include "ocw/manifest.h"
#include "ocw/protocol.h"
#include "ocw/scopes.h"
#include "oct/json.h"
#include "oct/jsonschema.h"
#include "sqlite3.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define PW_KIB 64

static char g_dir[512];
static char g_db[700];
static ocd_dbwriter     *W;
static ocd_netloop_test *T;

/* ---- the documents ------------------------------------------------------------ */

static ocd_mcp_buf g_openapi, g_asyncapi;
static oct_json    g_oa, g_aa;

/* The schema named `name` in `d`'s components: its token, or -1. */
static int schema_in(const oct_json *d, const char *name) {
    char ptr[160];
    snprintf(ptr, sizeof ptr, "#/components/schemas/%s", name);
    return oct_jsonschema_ref(d, ptr, strlen(ptr));
}

/* Each schema of document `d` uses only what the validator checks, and
 * names only schemas that are there. 1 or 0. */
static int all_supported(const oct_json *d, const char *which) {
    int comp = oct_json_get(d, 0, "components"), sch = comp >= 0 ? oct_json_get(d, comp, "schemas") : -1;
    if (sch < 0) return 0;
    int ok = 1;
    for (int k = 0, i = sch + 1; k < d->t[sch].size; k++) {
        oct_jsonschema_err e;
        if (oct_jsonschema_supported(d, i + 1, &e) != 0) {
            char name[96] = "";
            (void)oct_json_str(d, i, name, sizeof name);
            printf("  %s: schema %s: %s at %s\n", which, name, e.why, e.path);
            ok = 0;
        }
        i = oct_json_skip(d, i + 1);
    }
    return ok;
}

static void test_documents(void) {
    CHECK(ocd_webapi_openapi(&g_openapi, "7") == 0 && ocd_webapi_asyncapi(&g_asyncapi, "7") == 0);
    CHECK(oct_json_parse_max(&g_oa, g_openapi.p, g_openapi.len, 1 << 20) == 0);
    CHECK(oct_json_parse_max(&g_aa, g_asyncapi.p, g_asyncapi.len, 1 << 20) == 0);
    if (!g_oa.n || !g_aa.n) return;
    char s[64];
    CHECK(oct_json_get_str(&g_oa, 0, "openapi", s, sizeof s) == 0 && !strcmp(s, "3.1.0"));
    CHECK(oct_json_get_str(&g_aa, 0, "asyncapi", s, sizeof s) == 0 && !strcmp(s, "3.0.0"));
    int info = oct_json_get(&g_oa, 0, "info");
    CHECK(info >= 0 && oct_json_get_str(&g_oa, info, "version", s, sizeof s) == 0 && !strcmp(s, "7"));
    CHECK(all_supported(&g_oa, "openapi") && all_supported(&g_aa, "asyncapi"));

    /* Every method, at its path, with its scopes from the catalog and its
     * answer's schema present; every row's arguments are its request's. */
    int paths = oct_json_get(&g_oa, 0, "paths");
    CHECK(paths >= 0);
    size_t n = 0;
    for (size_t i = 0; paths >= 0 && ocd_webapi_method_at(i); i++, n++) {
        const ocd_webapi_method *m = ocd_webapi_method_at(i);
        char key[96];
        snprintf(key, sizeof key, "/%s", m->name);
        int path = oct_json_get(&g_oa, paths, key), post = path >= 0 ? oct_json_get(&g_oa, path, "post") : -1;
        if (post < 0) { printf("  FAIL: %s is not described\n", m->name); CHECK(0); continue; }
        int sc = oct_json_get(&g_oa, post, "x-openchime-scopes");
        for (int k = 0, j = sc + 1; sc >= 0 && k < g_oa.t[sc].size; k++, j++) {
            char one[64];
            CHECK(oct_json_str(&g_oa, j, one, sizeof one) == 0 && ocw_scope_find(one, strlen(one)) != NULL);
        }
        CHECK(schema_in(&g_oa, m->answer ? m->answer : "Ok") >= 0);
        CHECK(!m->answer || ocd_webapi_schema(m->answer) != NULL);
        int body = oct_json_get(&g_oa, post, "requestBody");
        int ct = body >= 0 ? oct_json_get(&g_oa, body, "content") : -1;
        int form = ct >= 0 ? oct_json_get(&g_oa, ct, "application/x-www-form-urlencoded") : -1;
        int fs = form >= 0 ? oct_json_get(&g_oa, form, "schema") : -1;
        int props = fs >= 0 ? oct_json_get(&g_oa, fs, "properties") : -1;
        CHECK(props >= 0);
        for (const ocd_webapi_argdef *d = m->args; props >= 0 && d && d->name; d++) CHECK(oct_json_get(&g_oa, props, d->name) >= 0);
    }
    CHECK(paths >= 0 && (size_t)g_oa.t[paths].size == n);

    /* The answers the description names in full: the core families. */
    static const char *const CORE[] = { "auth.", "api.", "chat.", "conversations.", "users." };
    for (size_t i = 0; ocd_webapi_method_at(i); i++)
        for (size_t k = 0; k < sizeof CORE / sizeof *CORE; k++)
            if (!strncmp(ocd_webapi_method_at(i)->name, CORE[k], strlen(CORE[k]))) CHECK(ocd_webapi_method_at(i)->answer != NULL);

    /* Every event an app or a webhook can be sent has its payload's schema,
     * in both documents, and the one union of events names them all. */
    for (size_t i = 0; i < ocw_app_event_count(); i++) {
        char name[96];
        snprintf(name, sizeof name, "Event.%s", ocw_app_event_at(i));
        CHECK(schema_in(&g_oa, name) >= 0 && schema_in(&g_aa, name) >= 0);
    }
    for (size_t i = 0; ocd_dbw_owh_event_at(i); i++) {
        char name[96];
        snprintf(name, sizeof name, "Event.%s", ocd_dbw_owh_event_at(i));
        CHECK(schema_in(&g_aa, name) >= 0);
    }
    int ev = schema_in(&g_aa, "Event"), one = ev >= 0 ? oct_json_get(&g_aa, ev, "oneOf") : -1;
    CHECK(one >= 0 && (size_t)g_aa.t[one].size == ocw_app_event_count());
    /* What an app is sent, each a message of AsyncAPI's. */
    static const char *const SENT[] = { "EventCallback", "UrlVerification", "SlashCommand", "BlockActions", "BlockSuggestion",
                                        "ViewSubmission", "ViewClosed", "SocketEnvelope", "SocketHello", "SocketDisconnect" };
    int comp = oct_json_get(&g_aa, 0, "components"), msgs = comp >= 0 ? oct_json_get(&g_aa, comp, "messages") : -1;
    for (size_t k = 0; k < sizeof SENT / sizeof *SENT; k++) CHECK(msgs >= 0 && oct_json_get(&g_aa, msgs, SENT[k]) >= 0);

    /* The validator holds a payload to them: a well-formed event passes, one
     * missing what it must carry does not. */
    static const char GOOD[] = "{\"type\":\"event_callback\",\"team_id\":\"T1\",\"api_app_id\":\"A1\",\"event_id\":\"Ev1\","
        "\"event_time\":1,\"authorizations\":[],\"event\":{\"type\":\"reaction_added\",\"user\":\"U1\",\"reaction\":\"tada\","
        "\"item\":{\"type\":\"message\",\"channel\":\"C1\",\"ts\":\"1.1\"}}}";
    static const char BAD[] = "{\"type\":\"event_callback\",\"team_id\":\"T1\",\"api_app_id\":\"A1\",\"event_id\":\"Ev1\","
        "\"event_time\":1,\"authorizations\":[],\"event\":{\"type\":\"reaction_added\",\"user\":\"U1\"}}";
    oct_json g, b;
    oct_jsonschema_err e;
    int cb = schema_in(&g_aa, "EventCallback");
    CHECK(oct_json_parse(&g, GOOD, strlen(GOOD)) == 0 && oct_jsonschema_check(&g_aa, cb, &g, 0, &e) == 0);
    CHECK(oct_json_parse(&b, BAD, strlen(BAD)) == 0 && oct_jsonschema_check(&g_aa, cb, &b, 0, &e) != 0);
    oct_json_free(&g);
    oct_json_free(&b);
}

/* ---- the daemon, a person, an app ---------------------------------------------- */

typedef struct { uint64_t id; uint8_t *in; size_t len, off, cap; } cl;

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
static int sign_in(cl *c, uint64_t uid) {
    memset(c, 0, sizeof *c);
    c->id = ocd_netloop_seam_open(T, "127.0.0.1");
    uint8_t buf[8192]; ocw_wbuf w; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_hello h = { OCW_PROTOCOL_VERSION, OCW_PROTOCOL_VERSION, ocw_slice_str("apispec") };
    if (!c->id || ocw_encode_hello(&w, &h) != OCW_OK || send_bytes(c, buf, w.len) != 0) return -1;
    if (read_type(c, OCW_MSG_AUTH_CHALLENGE, &p) != 0) return -1;
    char tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP];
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

/* One request through the seam: its status, the answer's body in `out`. */
static int http(const char *path, const char *token, const char *ctype, const char *body, char *out, size_t cap) {
    static char req[65536], whole[262144];
    char auth[200] = "", ct[96] = "";
    if (token) snprintf(auth, sizeof auth, "Authorization: Bearer %s\r\n", token);
    if (ctype) snprintf(ct, sizeof ct, "Content-Type: %s\r\n", ctype);
    int rn = snprintf(req, sizeof req, "POST %s HTTP/1.1\r\nHost: x\r\n%s%sContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                      path, ct, auth, strlen(body), body);
    out[0] = '\0';
    uint64_t id = ocd_netloop_seam_open_http(T, "127.0.0.1", 0);
    if (!id || rn < 0 || (size_t)rn >= sizeof req) return -1;
    (void)ocd_netloop_seam_feed_to(T, id, (const uint8_t *)req, (size_t)rn);
    ocd_netloop_seam_pump(T);
    size_t n = 0;
    const uint8_t *o = ocd_netloop_seam_output_of(T, id, &n);
    if (n > sizeof whole - 1) n = sizeof whole - 1;
    if (n) memcpy(whole, o, n);
    whole[n] = '\0';
    ocd_netloop_seam_hangup(T, id);
    const char *b = strstr(whole, "\r\n\r\n");
    snprintf(out, cap, "%s", b ? b + 4 : "");
    return strncmp(whole, "HTTP/1.1 ", 9) == 0 ? atoi(whole + 9) : -1;
}

static uint8_t *package(const char *mf, size_t *len) {
    int fd = memfd_create("pkg", MFD_CLOEXEC), out = memfd_create("signed", MFD_CLOEXEC);
    ocd_tgz *t = ocd_tgz_create(fd, 0);
    ocd_tgz_file(t, "manifest.json", strlen(mf));
    ocd_tgz_data(t, mf, strlen(mf));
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

/* An app over Socket Mode holding every scope of the catalog a bot may hold,
 * those a person grants asked of them, uploaded by the owner on `a` and
 * approved: its bot's token and its app-level token. */
static int install(cl *a, char *bot_token, char *app_token, size_t cap) {
    char mf[4096];
    int n = snprintf(mf, sizeof mf, "{\"schema\":1,\"id\":\"describer\",\"name\":\"Describer\",\"description\":\"Calls every method.\","
                     "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"scopes\":[");
    for (int user = 0; user < 2; user++) {
        if (user) n += snprintf(mf + n, sizeof mf - (size_t)n, "],\"oauth_config\":{\"scopes\":{\"user\":[");
        int k = 0;
        for (size_t i = 0; i < ocw_scope_count(); i++) {
            const char *nm = ocw_scope_at(i)->name;
            if (ocw_scope_user_only(nm, strlen(nm)) == user)
                n += snprintf(mf + n, sizeof mf - (size_t)n, "%s\"%s\"", k++ ? "," : "", nm);
        }
    }
    snprintf(mf + n, sizeof mf - (size_t)n, "]}},\"type\":\"external\",\"delivery\":\"socket\"}");
    size_t len = 0;
    uint8_t *pkg = package(mf, &len);
    if (!pkg) return -1;
    static uint8_t buf[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w;
    for (size_t off = 0; off < len; off += OCW_APP_PIECE) {
        size_t k = len - off < OCW_APP_PIECE ? len - off : OCW_APP_PIECE;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_app_upload u = { (uint32_t)len, (uint32_t)off, { pkg + off, k } };
        if (ocw_encode_app_upload(&w, OCW_PROTOCOL_VERSION, &u) != OCW_OK || send_bytes(a, buf, w.len) != 0) { free(pkg); return -1; }
    }
    free(pkg);
    ocw_rbuf p;
    ocw_app_info info;
    if (read_type(a, OCW_MSG_APP_INFO, &p) != 0 || ocw_decode_app_info(&p, &info) != OCW_OK || !info.pending) return -1;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_decide_app d = { info.id, 1 };
    if (ocw_encode_decide_app(&w, OCW_PROTOCOL_VERSION, &d) != OCW_OK || send_bytes(a, buf, w.len) != 0) return -1;
    ocw_app_secrets sec;
    if (read_type(a, OCW_MSG_APP_SECRETS, &p) != 0 || ocw_decode_app_secrets(&p, &sec) != OCW_OK) return -1;
    snprintf(bot_token, cap, "%.*s", (int)sec.bot_token.len, (const char *)sec.bot_token.ptr);
    snprintf(app_token, cap, "%.*s", (int)sec.app_level_token.len, (const char *)sec.app_level_token.ptr);
    return bot_token[0] && app_token[0] ? 0 : -1;
}

/* An agent the owner on `a` makes, holding the scopes a person grants: it
 * calls what acts for a person, as its own account. Its token into `tok`. */
static int make_agent(cl *a, char *tok, size_t cap) {
    char scopes[400];
    size_t n = 0;
    scopes[0] = '\0';
    for (size_t i = 0; i < ocw_scope_count(); i++) {
        const char *nm = ocw_scope_at(i)->name;
        if (ocw_scope_user_only(nm, strlen(nm))) n += (size_t)snprintf(scopes + n, sizeof scopes - n, "%s%s", n ? " " : "", nm);
    }
    uint8_t buf[1024]; ocw_wbuf w; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_agent ca = { ocw_slice_str("Helper"), ocw_slice_str("spec"), ocw_slice_str(scopes) };
    ocw_agent_token at;
    if (ocw_encode_create_agent(&w, OCW_PROTOCOL_VERSION, &ca) != OCW_OK || send_bytes(a, buf, w.len) != 0 ||
        read_type(a, OCW_MSG_AGENT_TOKEN, &p) != 0 || ocw_decode_agent_token(&p, &at) != OCW_OK)
        return -1;
    snprintf(tok, cap, "%.*s", (int)at.token.len, (const char *)at.token.ptr);
    return tok[0] ? 0 : -1;
}

/* ---- every method, called ------------------------------------------------------- */

/* What a call is held to: its answer and the arguments its handler read. */
#define READS_MAX 64
static struct { int n; char name[READS_MAX][48]; } g_reads;
static void on_read(const char *name, void *ctx) {
    (void)ctx;
    if (g_reads.n < READS_MAX) snprintf(g_reads.name[g_reads.n++], sizeof g_reads.name[0], "%s", name);
}

/* The values the calls fill in, named as {name} in a case's arguments. */
#define VARS_MAX 32
static struct { char name[16], value[160]; } g_vars[VARS_MAX];
static int g_nvars;
static void var_set(const char *name, const char *value) {
    for (int i = 0; i < g_nvars; i++)
        if (!strcmp(g_vars[i].name, name)) { snprintf(g_vars[i].value, sizeof g_vars[i].value, "%s", value); return; }
    if (g_nvars < VARS_MAX) {
        snprintf(g_vars[g_nvars].name, sizeof g_vars[0].name, "%s", name);
        snprintf(g_vars[g_nvars++].value, sizeof g_vars[0].value, "%s", value);
    }
}
static const char *var_get(const char *name, size_t n) {
    for (int i = 0; i < g_nvars; i++)
        if (strlen(g_vars[i].name) == n && !memcmp(g_vars[i].name, name, n)) return g_vars[i].value;
    return NULL;
}
/* `in` with each {name} replaced by its value; 0, or -1 when one has none. */
static int expand(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const char *p = in; *p; ) {
        const char *e = *p == '{' ? strchr(p, '}') : NULL;
        const char *v = e && e - p < 16 ? var_get(p + 1, (size_t)(e - p - 1)) : NULL;
        if (e && e - p < 16 && strspn(p + 1, "ABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") == (size_t)(e - p - 1)) {
            if (!v) { printf("  no value for %.*s\n", (int)(e - p + 1), p); return -1; }
            size_t n = strlen(v);
            if (o + n >= cap) return -1;
            memcpy(out + o, v, n);
            o += n;
            p = e + 1;
            continue;
        }
        if (o + 1 >= cap) return -1;
        out[o++] = *p++;
    }
    out[o] = '\0';
    return 0;
}
/* The string at dotted `path` of the answer, into variable `name`. */
static void capture(const oct_json *d, const char *path, const char *name) {
    int at = 0;
    char part[64];
    for (const char *p = path; at >= 0 && *p; ) {
        size_t n = strcspn(p, ".");
        snprintf(part, sizeof part, "%.*s", (int)n, p);
        at = oct_json_get(d, at, part);
        p += n + (p[n] == '.');
    }
    char v[160] = "";
    CHECK(at >= 0 && oct_json_str(d, at, v, sizeof v) == 0);
    var_set(name, v);
}

typedef struct {
    const char *method;
    const char *args;       /* a form; JSON when it starts with '{' */
    int         must;       /* 1: must work; 0: may be refused (it needs what no call here can give) */
    const char *take;       /* "path=NAME,...": values the answer gives later calls */
    void      (*then)(void); /* what people do after it */
} call_case;

/* alice and bob, signed in. */
static cl g_alice, g_bob;

/* alice and bob join the bot's channel, {C}, themselves. */
static void people_join(void) {
    const char *c = var_get("C", 1);
    uint64_t ch = c ? strtoull(c + 1, NULL, 10) : 0;
    cl *who[2] = { &g_alice, &g_bob };
    for (int k = 0; k < 2; k++) {
        uint8_t buf[64]; ocw_wbuf w; ocw_rbuf p;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_channel_ref r = { ch };
        CHECK(ch && ocw_encode_join_channel(&w, OCW_PROTOCOL_VERSION, &r) == OCW_OK && send_bytes(who[k], buf, w.len) == 0 &&
              read_type(who[k], OCW_MSG_CHANNEL_INFO, &p) == 0);
    }
}

#define HOME "{\"type\":\"home\",\"blocks\":[{\"type\":\"section\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"Hi\"}}]}"
#define HOME_FORM "%7B%22type%22%3A%22home%22%2C%22blocks%22%3A%5B%5D%7D"

/* In an order where each finds what it needs: made first, read, then undone. */
static const call_case CASES[] = {
    { "auth.test", "", 1, "bot_id=BOT_ID,user_id=BOT", NULL },
    { "api.test", "foo=bar", 1, NULL, NULL },
    { "conversations.create", "name=described", 1, "channel.id=C", people_join },
    { "conversations.create", "name=to-archive", 1, "channel.id=X", NULL },
    { "conversations.join", "channel=C1", 1, NULL, NULL },
    /* Only a person puts another in a channel: from any token, refused. */
    { "conversations.invite", "channel={C}&users={ALICE},{BOB}", 0, NULL, NULL },
    { "chat.postMessage", "channel={C}&text=hello+world", 1, "ts=TS", NULL },
    { "chat.postMessage", "channel={C}&text=to+delete", 1, "ts=TS2", NULL },
    { "chat.postMessage", "channel={C}&text=a+reply&thread_ts={TS}&reply_broadcast=true", 1, NULL, NULL },
    { "chat.update", "channel={C}&ts={TS}&text=hello+again", 1, NULL, NULL },
    { "chat.meMessage", "channel={C}&text=waves", 1, NULL, NULL },
    { "chat.postEphemeral", "channel={C}&user={ALICE}&text=psst", 1, NULL, NULL },
    { "chat.scheduleMessage", "channel={C}&post_at={LATER}&text=later", 1, "scheduled_message_id=Q", NULL },
    { "chat.scheduledMessages.list", "channel={C}", 1, NULL, NULL },
    { "chat.deleteScheduledMessage", "channel={C}&scheduled_message_id={Q}", 1, NULL, NULL },
    { "chat.getPermalink", "channel={C}&message_ts={TS}", 1, NULL, NULL },
    { "conversations.list", "types=public_channel,private_channel", 1, NULL, NULL },
    { "conversations.info", "channel={C}", 1, NULL, NULL },
    { "conversations.members", "channel={C}", 1, NULL, NULL },
    { "users.conversations", "", 1, NULL, NULL },
    { "conversations.history", "channel={C}&limit=10", 1, NULL, NULL },
    { "conversations.replies", "channel={C}&ts={TS}", 1, NULL, NULL },
    { "search.messages", "query=hello", 1, NULL, NULL },
    { "conversations.rename", "channel={C}&name=described-renamed", 1, NULL, NULL },
    { "conversations.setTopic", "channel={C}&topic=Topics", 1, NULL, NULL },
    { "conversations.setPurpose", "channel={C}&purpose=Purposes", 1, NULL, NULL },
    { "conversations.mark", "channel={C}&ts={TS}", 1, NULL, NULL },
    { "users.info", "user={ALICE}", 1, NULL, NULL },
    { "users.list", "", 1, NULL, NULL },
    { "users.getPresence", "user={ALICE}", 1, NULL, NULL },
    { "users.lookupByEmail", "email=alice%40example.com", 1, NULL, NULL },
    { "users.profile.get", "user={ALICE}", 1, NULL, NULL },
    { "usergroups.create", "name=Ops&handle=ops&description=On+call", 1, "usergroup.id=S", NULL },
    { "usergroups.list", "include_users=true", 1, NULL, NULL },
    { "usergroups.update", "usergroup={S}&description=Still+on+call", 1, NULL, NULL },
    { "usergroups.users.update", "usergroup={S}&users={ALICE}", 1, NULL, NULL },
    { "usergroups.users.list", "usergroup={S}", 1, NULL, NULL },
    { "usergroups.disable", "usergroup={S}", 1, NULL, NULL },
    { "usergroups.enable", "usergroup={S}", 1, NULL, NULL },
    { "dnd.info", "user={ALICE}", 1, NULL, NULL },
    { "dnd.teamInfo", "users={ALICE}", 1, NULL, NULL },
    { "reactions.add", "channel={C}&timestamp={TS}&name=tada", 1, NULL, NULL },
    { "reactions.get", "channel={C}&timestamp={TS}", 1, NULL, NULL },
    { "reactions.list", "", 1, NULL, NULL },
    { "reactions.remove", "channel={C}&timestamp={TS}&name=tada", 1, NULL, NULL },
    { "pins.add", "channel={C}&timestamp={TS}", 1, NULL, NULL },
    { "pins.list", "channel={C}", 1, NULL, NULL },
    { "pins.remove", "channel={C}&timestamp={TS}", 1, NULL, NULL },
    { "bookmarks.add", "channel_id={C}&title=Docs&type=link&link=https%3A%2F%2Fexample.com", 1, "bookmark.id=K", NULL },
    { "bookmarks.list", "channel_id={C}", 1, NULL, NULL },
    { "bookmarks.edit", "channel_id={C}&bookmark_id={K}&title=More+docs", 1, NULL, NULL },
    { "bookmarks.remove", "channel_id={C}&bookmark_id={K}", 1, NULL, NULL },
    { "files.getUploadURLExternal", "filename=note.txt&length=5", 1, "file_id=F,upload_url=UPLOAD", NULL },
    { "files.completeUploadExternal", "{\"files\":[{\"id\":\"{F}\",\"title\":\"Note\"}],\"channel_id\":\"{C}\"}", 1, NULL, NULL },
    { "files.list", "channel={C}", 1, NULL, NULL },
    { "files.info", "file={F}", 1, NULL, NULL },
    { "files.delete", "file={F}", 1, NULL, NULL },
    { "team.info", "", 1, NULL, NULL },
    { "emoji.list", "", 1, NULL, NULL },
    { "conversations.open", "users={ALICE}", 1, "channel.id=D", NULL },
    { "conversations.close", "channel={D}", 1, NULL, NULL },
    { "apps.connections.open", "", 1, NULL, NULL },
    { "views.publish", "user_id={ALICE}&view=" HOME_FORM, 1, NULL, NULL },
    /* A modal opens only from a person's action, whose trigger_id no call here has. */
    { "views.open", "trigger_id=1.2.3&view=" HOME_FORM, 0, NULL, NULL },
    { "views.push", "trigger_id=1.2.3&view=" HOME_FORM, 0, NULL, NULL },
    { "views.update", "view_id=V1&view=" HOME_FORM, 0, NULL, NULL },
    { "bots.info", "bot={BOT_ID}", 1, NULL, NULL },
    /* What acts for a person: called by an agent, as its own account. */
    { "reminders.add", "text=stand+up&time=600", 1, "reminder.id=RM", NULL },
    { "reminders.add", "text=each+week&time=600&recurrence=weekly", 1, "reminder.id=RM2", NULL },
    { "reminders.list", "", 1, NULL, NULL },
    { "reminders.info", "reminder={RM}", 1, NULL, NULL },
    { "reminders.complete", "reminder={RM}", 1, NULL, NULL },
    { "reminders.delete", "reminder={RM2}", 1, NULL, NULL },
    { "todos.add", "text=ship+it&due={LATER}", 1, "todo.id=TD", NULL },
    { "todos.list", "include_done=true", 1, NULL, NULL },
    { "todos.edit", "todo={TD}&text=ship+it+now", 1, NULL, NULL },
    { "todos.complete", "todo={TD}", 1, NULL, NULL },
    { "todos.delete", "todo={TD}", 1, NULL, NULL },
    { "users.setPresence", "presence=away", 1, NULL, NULL },
    { "users.profile.set", "name=title&value=Chef", 1, NULL, NULL },
    /* Only an app's user token ends itself: an agent's is refused. */
    { "auth.revoke", "test=true", 0, NULL, NULL },
    { "chat.delete", "channel={C}&ts={TS2}", 1, NULL, NULL },
    { "conversations.kick", "channel={C}&user={BOB}", 1, NULL, NULL },
    { "conversations.archive", "channel={X}", 1, NULL, NULL },
    { "conversations.unarchive", "channel={X}", 1, NULL, NULL },
    { "conversations.leave", "channel={X}", 1, NULL, NULL },
};
enum { N_CASES = sizeof CASES / sizeof CASES[0] };

static char g_bot[160], g_app[160], g_agent[160];

/* The token a call of `m` is made with: the app-level token's, an agent's
 * for what acts for a person, else the bot's. */
static const char *token_for(const ocd_webapi_method *m) {
    return !strcmp(m->name, "apps.connections.open") ? g_app : ocd_webapi_person_only(m->id) ? g_agent : g_bot;
}

/* Whether the answer in `body` is what the description says method `m`
 * answers: its schema when ok, the error's when not. 1 or 0, `ok` set. */
static int answer_ok(const ocd_webapi_method *m, const char *body, int *ok) {
    oct_json d;
    *ok = 0;
    if (oct_json_parse_max(&d, body, strlen(body), 1 << 18) != 0 || d.n < 1) {
        printf("  %s: the answer does not parse: %.200s\n", m->name, body);
        return 0;
    }
    *ok = oct_json_true(&d, oct_json_get(&d, 0, "ok"));
    int s = schema_in(&g_oa, *ok ? (m->answer ? m->answer : "Ok") : "Error");
    oct_jsonschema_err e;
    int good = s >= 0 && oct_jsonschema_check(&g_oa, s, &d, 0, &e) == 0;
    if (!good) printf("  %s: %s at %s, in %.300s\n", m->name, s < 0 ? "no schema" : e.why, s < 0 ? "/" : e.path, body);
    oct_json_free(&d);
    return good;
}

/* What the handler read that the method does not declare. */
static int reads_declared(const ocd_webapi_method *m) {
    int good = 1;
    for (int i = 0; i < g_reads.n; i++) {
        const ocd_webapi_argdef *d = m->args;
        while (d && d->name && strcmp(d->name, g_reads.name[i])) d++;
        if (!d || !d->name) { printf("  %s reads `%s`, which it does not declare\n", m->name, g_reads.name[i]); good = 0; }
    }
    return good;
}

/* Each call a minute after the last, so no limit on posting is what answers it. */
static int call(const ocd_webapi_method *m, const char *token, const char *args, char *resp, size_t cap) {
    ocs_clock_advance(61000);
    ocd_netloop_seam_tick(T);
    char path[96];
    snprintf(path, sizeof path, "/api/%s", m->name);
    g_reads.n = 0;
    return http(path, token, args[0] == '{' ? "application/json; charset=utf-8" : "application/x-www-form-urlencoded",
                args, resp, cap);
}

static void test_every_method(void) {
    static char resp[262144], args[4096];
    char v[64];
    snprintf(v, sizeof v, "%llu", (unsigned long long)(ocs_clock_wall_ms() / 1000u + 30u * 86400u));
    var_set("LATER", v);
    ocd_webapi_seam_on_read(on_read, NULL);
    int called[128] = { 0 };
    for (size_t k = 0; k < N_CASES; k++) {
        const call_case *c = &CASES[k];
        const ocd_webapi_method *m = ocd_webapi_method_find(c->method, strlen(c->method));
        CHECK(m != NULL);
        if (!m) continue;
        for (size_t i = 0; ocd_webapi_method_at(i); i++) if (ocd_webapi_method_at(i) == m) called[i] = 1;
        if (expand(c->args, args, sizeof args) != 0) { CHECK(0); continue; }
        int st = call(m, token_for(m), args, resp, sizeof resp), ok = 0;
        CHECK(st == 200);
        int good = answer_ok(m, resp, &ok);
        CHECK(good);
        if (c->must && !ok) { printf("  FAIL: %s %s was refused: %.200s\n", m->name, args, resp); CHECK(0); }
        CHECK(reads_declared(m));
        if (ok && c->take) {
            oct_json d;
            if (oct_json_parse_max(&d, resp, strlen(resp), 1 << 18) == 0) {
                char spec[200];
                snprintf(spec, sizeof spec, "%s", c->take);
                for (char *s = strtok(spec, ","); s; s = strtok(NULL, ",")) {
                    char *eq = strchr(s, '=');
                    if (eq) { *eq = '\0'; capture(&d, s, eq + 1); }
                }
                oct_json_free(&d);
            }
            /* The upload's bytes, to the address it was given. */
            const char *up = var_get("UPLOAD", 6), *at = up ? strstr(up, "/api/file/upload/") : NULL;
            if (c->then) c->then();
            if (!strcmp(m->name, "files.getUploadURLExternal")) {
                char done[2048];
                CHECK(at && http(at, NULL, "application/octet-stream", "hello", done, sizeof done) == 200);
            }
        }
    }
    /* A method no case calls fails this test: each must be held to its description. */
    for (size_t i = 0; ocd_webapi_method_at(i); i++)
        if (!called[i]) { printf("  FAIL: no call of %s\n", ocd_webapi_method_at(i)->name); CHECK(0); }

    /* Each method refused once: a required argument left out, answered with
     * the error that argument declares; one with none, with a token that is
     * no one's. Every refusal is the error's schema. */
    for (size_t i = 0; ocd_webapi_method_at(i); i++) {
        const ocd_webapi_method *m = ocd_webapi_method_at(i);
        const ocd_webapi_argdef *req = m->args;
        while (req && req->name && !req->required) req++;
        int has = req && req->name;
        const char *tok = !has ? "xoxb-0-no-one" : token_for(m);
        int ok = 1;
        CHECK(call(m, tok, "", resp, sizeof resp) == 200 || !has);
        if (!has && strstr(resp, "invalid_auth") == NULL) { printf("  %s with no one's token: %.200s\n", m->name, resp); CHECK(0); }
        CHECK(answer_ok(m, resp, &ok) && !ok);
        if (has) {
            char want[96];
            snprintf(want, sizeof want, "\"error\":\"%s\"", req->missing);
            if (!strstr(resp, want)) { printf("  %s without %s: %.200s\n", m->name, req->name, resp); CHECK(0); }
        }
    }
    ocd_webapi_seam_on_read(NULL, NULL);
}

static void test_against_daemon(void) {
    char cfgerr[160];
    snprintf(g_db, sizeof g_db, "%s/apispec.db", g_dir);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    unlink(g_db);
    W = ocd_dbwriter_seam_start_inline(g_db);
    T = W ? ocd_netloop_seam_start(W) : NULL;
    CHECK(T != NULL);
    if (!T) { if (W) ocd_dbwriter_stop(W); W = NULL; return; }
    ocd_dbwriter_seam_set_pw_mem(W, PW_KIB);
    uint64_t alice = ocd_dbwriter_register_local(W, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB);
    uint64_t bob = ocd_dbwriter_register_local(W, "bob", "pw-bob", OCW_ROLE_MEMBER, PW_KIB);
    CHECK(alice && bob && ocd_apppkg_seam_trust(testpki_leaf_key(1)) == 0);
    /* alice's address, as a sign-in by mail would have kept it. */
    sqlite3 *db = NULL;
    char sql[160];
    snprintf(sql, sizeof sql, "UPDATE users SET email='alice@example.com' WHERE id=%llu;", (unsigned long long)alice);
    CHECK(sqlite3_open(g_db, &db) == SQLITE_OK && sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
    char v[32];
    snprintf(v, sizeof v, "U%llu", (unsigned long long)alice); var_set("ALICE", v);
    snprintf(v, sizeof v, "U%llu", (unsigned long long)bob);   var_set("BOB", v);
    cl *a = &g_alice;
    CHECK(sign_in(a, alice) == 0 && sign_in(&g_bob, bob) == 0);
    CHECK(install(a, g_bot, g_app, sizeof g_bot) == 0);
    CHECK(make_agent(a, g_agent, sizeof g_agent) == 0);
    /* The bot made an admin, as an owner may, so it may manage usergroups. */
    snprintf(sql, sizeof sql, "UPDATE users SET role='admin' WHERE id=(SELECT bot_user_id FROM app_installs);");
    CHECK(sqlite3_open(g_db, &db) == SQLITE_OK && sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
    if (g_bot[0]) test_every_method();
    cl_close(&g_alice);
    cl_close(&g_bob);
    ocd_netloop_seam_stop(T);
    ocd_dbwriter_stop(W);
    T = NULL; W = NULL;
    unlink(g_db);
}

int run_apispec_tests(void) {
    printf("test_apispec: the API's description well-formed, and every method's answer held to it\n");
    test_documents();
    if (oc_test_mkdtemp("apispec", g_dir, sizeof g_dir) != 0) {
        printf("  FAIL test_apispec: no directory of its own under $TMPDIR\n");
        failures++;
    } else {
        char data[600];
        snprintf(data, sizeof data, "%s/data", g_dir);
        mkdir(data, 0700);
        setenv("OPENCHIME_DATA_DIR", data, 1);
        setenv("OPENCHIME_DEV_TEST_HOOKS", "on", 1);
        ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
        test_against_daemon();
        ocs_clock_release();
        unsetenv("OPENCHIME_DATA_DIR");
        unsetenv("OPENCHIME_DEV_TEST_HOOKS");
        char cfgerr[160];
        (void)ocd_config_load(cfgerr, sizeof cfgerr);
        oc_test_rmtree(g_dir);
    }
    oct_json_free(&g_oa);
    oct_json_free(&g_aa);
    ocd_mcp_buf_free(&g_openapi);
    ocd_mcp_buf_free(&g_asyncapi);
    return failures;
}
