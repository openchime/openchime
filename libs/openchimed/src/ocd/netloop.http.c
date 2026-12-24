/* The event loop (netloop.h): the HTTP sites and incoming webhooks (ARCH-32,
 * REQ-170). */

#include "ocd/netloop.priv.h"
#include "ocd/widget.h"
#include "ocd/appsocket.h"

static const ocd_http_route TLS_ROUTES[] = {
    { "GET",  WS_PATH, 0, OCD_HTTP_WS, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    /* An app's response to a command or shortcut (APPS.md §6). */
    { "POST", OCD_APP_RESPONSE_PREFIX, 1, OCD_HTTP_LOOP, OCW_MAX_BODY_SIZE + 4096, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    /* An app's Socket Mode connection (appsocket.h). */
    { "GET",  OCD_APPSOCK_PATH, 0, OCD_HTTP_WS_APP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", WEBHOOK_PREFIX, 1, OCD_HTTP_LOOP, OCW_MAX_BODY_SIZE, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    /* An in-workspace app's inbound webhook, and a person connecting an account to it (APPS.md §10.4, §11). */
    { "POST", OCD_APP_HOOK_PREFIX, 1, OCD_HTTP_LOOP, 256u << 10, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  OCD_APP_HOOK_PREFIX, 1, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  OCD_APP_CONNECT_PREFIX, 1, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    /* Central's check of the address this workspace reported (AUTH.md §3.6). */
    { "POST", OCD_ADDRESS_PROOF_PATH, 0, OCD_HTTP_LOOP, 256, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/signin", 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", "/signin", 0, OCD_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", "/signin/verify", 0, OCD_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/signup", 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", "/signup", 0, OCD_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/account/password", 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", "/account/password", 0, OCD_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/account/security", 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", "/account/security", 0, OCD_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/account/reset", 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/webauthn.js", 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/codes.js", 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/showpw.js", 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", "/account/reset", 0, OCD_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/device", 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", "/device", 0, OCD_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    /* A link in a notification email (EMAIL.md §8). */
    { "GET",  "/mail/confirm", 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", "/mail/confirm", 0, OCD_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    /* One raw email, signed (EMAIL.md §10.3). */
    { "POST", "/mail/inbound", 0, OCD_HTTP_LOOP, OCD_MAIL_MAX, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "GET",  "/mail/stop", 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
    { "POST", "/mail/stop", 0, OCD_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
};

/* A workspace address is a perfectly natural thing to paste into a browser, so
 * every non-/healthz path on the health port answers with this instead of a
 * bare 404: enough to confirm "yes, an OpenChime workspace lives here, you need
 * a client", and nothing more. It deliberately leaks no workspace identity, user
 * list, or version -- an unauthenticated stranger learns only that the daemon is
 * running. Static and self-contained (no external fetches). */
static const char LANDING_BODY[] =
    "<!DOCTYPE html>\n"
    "<html lang=\"en\">\n"
    "<head>\n"
    "<meta charset=\"utf-8\">\n"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">\n"
    "<title>OpenChime</title>\n"
    "<style>\n"
    "body{background:#14161a;color:#d8dee9;font:16px/1.6 ui-sans-serif,system-ui,"
    "-apple-system,Segoe UI,Roboto,sans-serif;display:flex;align-items:center;"
    "justify-content:center;min-height:100vh;margin:0}\n"
    "main{max-width:32rem;padding:2rem;text-align:center}\n"
    "h1{font-size:1.5rem;font-weight:600;margin:0 0 .5rem}\n"
    "p{margin:.5rem 0;color:#9aa5b1}\n"
    "a{color:#88c0d0}\n"
    "</style>\n"
    "</head>\n"
    "<body>\n"
    "<main data-oc-page=\"landing\">\n"
    "<h1>OpenChime</h1>\n"
    "<p>An OpenChime workspace is running here.</p>\n"
    "<p>This address speaks the OpenChime protocol. Open it in an OpenChime client "
    "to sign in%s</p>\n"
    "<p><a href=\"https://github.com/openchime/openchime\">openchime</a></p>\n"
    "</main>\n"
    "</body>\n"
    "</html>\n";

static const ocd_http_route HEALTH_ROUTES[] = {
    { NULL, "/healthz", 0, OCD_HTTP_STATIC, HEALTH_MAX_BODY, "text/plain", "OK", 2, NULL, NULL, 0, NULL, NULL },
    /* The protocol in WebSocket frames, in the clear, for a browser page served
     * from the same box in development; a deployment fronts both with TLS. */
    { "GET", WS_PATH, 0, OCD_HTTP_WS, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
};

/* LANDING_BODY with its one variable part: where the web client is, when this
 * daemon serves one (webapp.h) -- on the TLS port, at the workspace's address
 * when it has one, else at this host's -- or nothing. Each page is a route of
 * its own, built whole and then published as the plaintext site's fallback by
 * an atomic swap (http.c loads it so); a published page is never written, and
 * is kept until exit, since two I/O threads may be answering from it. */
static const ocd_http_route LANDING_ROUTE = {
    NULL, "/", 1, OCD_HTTP_STATIC, HEALTH_MAX_BODY, "text/html; charset=utf-8", NULL, 0, NULL, NULL, 0, NULL, NULL
};

ocd_http_site  ocd_nl_tls_site, ocd_nl_health_site;

static pthread_mutex_t g_landing_mu = PTHREAD_MUTEX_INITIALIZER;

static landing_kept *g_landing_kept;

/* The sites as served: the fixed routes above, then the web client's when its
 * wasm is beside the binary (webapp.h) -- on the TLS port only, where the
 * sign-in pages it chains to live; the health port stays health and the
 * development page's WebSocket, nothing a person signs in through in the clear. */
static ocd_http_route g_tls_routes[sizeof TLS_ROUTES / sizeof TLS_ROUTES[0] + 40 + OCD_WEBAPP_WIDGET_ROUTES];

/* Queue an HTTP/1.1 response (Connection: close) into the output buffer, in the
 * shape every answer of the stack has (http.h). */
void ocd_nl_http_reply(conn *c, int status, const char *ctype, const char *body, size_t blen) {
    char hdr[OCD_HTTP_HEAD_MAX];
    size_t n = ocd_http_head(hdr, sizeof hdr, status, ctype, blen);
    if (!n) return;
    ocd_nl_out_append(c, (const uint8_t *)hdr, n);
    if (body && blen) ocd_nl_out_append(c, (const uint8_t *)body, blen);
}

int ocd_nl_bearer(const ocd_http_req *req, const char **tok, size_t *len) {
    static const char BEARER[] = "bearer ";
    const char *a = req->authorization;
    size_t al = req->authorization_len;
    if (!a || al <= sizeof BEARER - 1 || strncasecmp(a, BEARER, sizeof BEARER - 1) != 0) return 0;
    a += sizeof BEARER - 1;
    al -= sizeof BEARER - 1;
    while (al && *a == ' ') { a++; al--; }
    if (!al) return 0;
    *tok = a;
    *len = al;
    return 1;
}

void ocd_nl_landing_publish(void) {
    pthread_mutex_lock(&g_landing_mu);   /* built from the address read inside, so the last published is the latest */
    char app[600] = ".";
    if (ocd_webapp_loaded()) {
        const ocd_config *cfg = ocd_config_get();
        const char *addr = ocd_nl_workspace_address_now(cfg);
        int ok = 1;
        for (const char *a = addr; a && *a; a++)
            if (!(isalnum((unsigned char)*a) || *a == '.' || *a == '-')) ok = 0;
        if (addr && ok && cfg->proto_port == 443)
            snprintf(app, sizeof app, ", or use the web client: <a href=\"https://%s/app/\">https://%s/app/</a>.", addr, addr);
        else if (addr && ok)
            snprintf(app, sizeof app, ", or use the web client: <a href=\"https://%s:%d/app/\">https://%s:%d/app/</a>.",
                     addr, cfg->proto_port, addr, cfg->proto_port);
        else
            snprintf(app, sizeof app, ", or use the web client at <code>/app/</code> on port %d over HTTPS.", cfg->proto_port);
    }
    size_t cap = sizeof LANDING_BODY + 640;
    char *body = malloc(cap);
    ocd_http_route *rt = malloc(sizeof *rt);
    if (body && rt) {
        int n = snprintf(body, cap, LANDING_BODY, app);
        *rt = LANDING_ROUTE;
        rt->body = body;
        rt->body_len = n > 0 && (size_t)n < cap ? (size_t)n : 0;
        const ocd_http_route *was = __atomic_load_n(&ocd_nl_health_site.fallback, __ATOMIC_ACQUIRE);
        landing_kept *k = was ? malloc(sizeof *k) : NULL;
        if (k) { k->rt = was; k->next = g_landing_kept; g_landing_kept = k; }
        __atomic_store_n(&ocd_nl_health_site.fallback, rt, __ATOMIC_RELEASE);
    } else {
        free(body); free(rt);            /* out of memory: the page stays as it was */
    }
    pthread_mutex_unlock(&g_landing_mu);
}

void ocd_nl_sites_init(void) {
    size_t na = 0;
    const ocd_http_route *app = ocd_webapp_routes(&na);
    size_t nt = sizeof TLS_ROUTES / sizeof TLS_ROUTES[0];
    memcpy(g_tls_routes, TLS_ROUTES, sizeof TLS_ROUTES);
    /* The MCP endpoint, when it is on (docs/details/MCP.md): POST only, so a GET
     * or DELETE of it is answered 405 by the I/O thread. Off, it is not a route. */
    /* The web widget, when it is on (WEB-WIDGET.md): off, none of its paths
     * is a route, and each answers 404. A browser asks OPTIONS before a
     * cross-site POST, and before a GET that carries a token. */
    if (ocd_config_get()->widget.enabled) {
        static const ocd_http_route WG_ROUTES[] = {
            { "POST",    OCD_WIDGET_PREFIX "session", 0, OCD_HTTP_LOOP, OCD_WIDGET_BODY_MAX, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "OPTIONS", OCD_WIDGET_PREFIX "session", 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "POST",    OCD_WIDGET_PREFIX "send", 0, OCD_HTTP_LOOP, OCD_WIDGET_BODY_MAX, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "OPTIONS", OCD_WIDGET_PREFIX "send", 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "GET",     OCD_WIDGET_PREFIX "poll", 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "OPTIONS", OCD_WIDGET_PREFIX "poll", 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "GET",     OCD_WIDGET_PREFIX "ws", 0, OCD_HTTP_WS_TEXT, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
        };
        for (size_t i = 0; i < sizeof WG_ROUTES / sizeof WG_ROUTES[0]; i++) g_tls_routes[nt++] = WG_ROUTES[i];
        size_t nw = 0;
        const ocd_http_route *files = ocd_webapp_widget_routes(&nw);
        for (size_t i = 0; i < nw; i++) g_tls_routes[nt++] = files[i];
    }
    if (ocd_config_get()->mcp.enabled) {
        static const ocd_http_route MCP_ROUTE =
            { "POST", MCP_PATH, 0, OCD_HTTP_LOOP, MCP_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL };
        g_tls_routes[nt++] = MCP_ROUTE;
        /* ...and with it the authorization server a person's AI client signs
         * in through (AUTH.md §8.13). Its handlers say so while
         * OPENCHIME_MCP_CONNECTIONS is off, which may change while running. */
        static const ocd_http_route OA_ROUTES[] = {
            /* Each document at its own path, and under it a resource's path
             * (RFC 9728 §3.1, RFC 8414 §3.1), which some clients ask first. */
            { "GET",  OCD_OAUTH_RESOURCE_PATH, 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "GET",  OCD_OAUTH_RESOURCE_PATH, 1, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "GET",  OCD_OAUTH_SERVER_PATH, 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "GET",  OCD_OAUTH_SERVER_PATH, 1, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "GET",  OCD_OAUTH_AUTHORIZE_PATH, 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "POST", OCD_OAUTH_TOKEN_PATH, 0, OCD_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "POST", OCD_OAUTH_REGISTER_PATH, 0, OCD_HTTP_LOOP, WEB_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
        };
        for (size_t i = 0; i < sizeof OA_ROUTES / sizeof OA_ROUTES[0]; i++) g_tls_routes[nt++] = OA_ROUTES[i];
    }
    /* The HTTP API (API.md), when it is on: a method is called with POST, or
     * with GET and its arguments in the query. Off, /api/ is no route: 404. */
    if (ocd_config_get()->api.enabled) {
        static const ocd_http_route API_ROUTES[] = {
            /* An upload's bytes, streamed to the store as they come (API.md
             * §9), and a file's, fetched with the agent's token: before the
             * methods, whose prefix is theirs too. */
            { "GET",  OCD_APP_AUTHORIZE_PATH, 0, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "POST", OCD_WEBAPI_UPLOAD_PATH, 1, OCD_HTTP_STREAM, OCW_MAX_ATTACHMENT_SIZE, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "GET",  OCD_WEBAPI_FILE_PATH, 1, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "POST", OCD_WEBAPI_PREFIX, 1, OCD_HTTP_LOOP, OCD_WEBAPI_BODY_MAX, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
            { "GET",  OCD_WEBAPI_PREFIX, 1, OCD_HTTP_LOOP, 0, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL },
        };
        for (size_t i = 0; i < sizeof API_ROUTES / sizeof API_ROUTES[0]; i++) g_tls_routes[nt++] = API_ROUTES[i];
    }
    /* SCIM provisioning (AUTH.md §8.14), when its token is set: every method,
     * each answered by ocd_nl_on_scim. Unset, /scim/ is no route: 404. */
    if (ocd_config_get()->scim_token) {
        static const ocd_http_route SCIM_ROUTE =
            { NULL, OCD_SCIM_PREFIX, 1, OCD_HTTP_LOOP, OCD_SCIM_MAX_BODY, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL };
        g_tls_routes[nt++] = SCIM_ROUTE;
    }
    /* The app routes last: after every fixed one, so none is written over. */
    for (size_t i = 0; i < na && i < 8; i++) g_tls_routes[nt + i] = app[i];
    ocd_nl_tls_site.routes = g_tls_routes; ocd_nl_tls_site.n = nt + (na < 8 ? na : 8); ocd_nl_tls_site.fallback = NULL;
    ocd_nl_health_site.routes = HEALTH_ROUTES; ocd_nl_health_site.n = sizeof HEALTH_ROUTES / sizeof HEALTH_ROUTES[0];
    ocd_nl_landing_publish();
}
/* ---- SCIM provisioning (scim.h, AUTH.md §8.14) ---------------------------- */

static void scim_reply(conn *c, int status, const char *body, size_t len, const char *extra) {
    char hdr[OCD_HTTP_HEAD_MAX];
    size_t n = ocd_http_head_ex(hdr, sizeof hdr, status, len ? "application/scim+json" : NULL, len, extra ? extra : "");
    if (!n) return;
    ocd_nl_out_append(c, (const uint8_t *)hdr, n);
    if (body && len) ocd_nl_out_append(c, (const uint8_t *)body, len);
}

static int scim_refuse(conn *c, int status, const char *type, const char *detail, const char *extra) {
    ocd_scim_buf b = { 0 };
    ocd_scim_error_json(&b, status, type, detail);
    if (b.failed) scim_reply(c, 500, NULL, 0, NULL);
    else scim_reply(c, status, b.p, b.len, extra);
    ocd_scim_buf_free(&b);
    return -1;
}

int ocd_nl_on_scim(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw) {
    const char *want = ocd_config_get()->scim_token;
    if (!want) { ocd_nl_http_reply(c, 404, "text/plain", "not found\n", 10); return -1; }
    /* Paced per source, as a webhook is. */
    char key[OCD_RL_KEYMAX];
    snprintf(key, sizeof key, "scim %s", c->source);
    uint64_t now = ocd_nl_now_ms();
    if (ocd_nl_webhook_rl && ocd_ratelimit_blocked(ocd_nl_webhook_rl, key, now))
        return scim_refuse(c, 429, NULL, "too many requests", "Retry-After: 60\r\n");
    if (ocd_nl_webhook_rl) ocd_ratelimit_record(ocd_nl_webhook_rl, key, now);
    /* The bearer token, compared in constant time. */
    const char *a = NULL;
    size_t al = 0, wl = strlen(want);
    int ok = ocd_nl_bearer(req, &a, &al) && al == wl && ocd_ct_eq(a, want, wl);
    if (!ok) return scim_refuse(c, 401, NULL, "a valid bearer token is required", "WWW-Authenticate: Bearer\r\n");
    ocd_scim_job *s = calloc(1, sizeof *s);
    if (!s) { scim_reply(c, 500, NULL, 0, NULL); return -1; }
    ocd_scim_route_of(req->method, req->method_len, req->path, req->path_len, &s->route);
    int kind = s->route.kind;
    if (kind == OCD_SCIM_NOT_FOUND) { free(s); return scim_refuse(c, 404, NULL, "not found", NULL); }
    if (kind == OCD_SCIM_UNSUPPORTED) { free(s); return scim_refuse(c, 501, NULL, "not supported", NULL); }
    if (kind == OCD_SCIM_CREATE || kind == OCD_SCIM_REPLACE || kind == OCD_SCIM_PATCH) {
        char why[160];
        if (ocd_scim_parse_user(req->body, req->body_len, kind == OCD_SCIM_PATCH, &s->user, why, sizeof why) != 0) {
            free(s);
            return scim_refuse(c, 400, "invalidValue", why, NULL);
        }
    }
    ocd_job *j = ocd_job_new(OCD_JOB_SCIM, c->conn_id);
    if (!j) { free(s); scim_reply(c, 500, NULL, 0, NULL); return -1; }
    j->scim = s;
    c->http_pending = 1;
    ocd_dbwriter_submit(dbw, j);
    return 0;
}

void ocd_nl_result_scim(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    conn *c = r->conn_id ? ocd_nl_find_by_id(conns, r->conn_id) : NULL;
    if (c) {
        scim_reply(c, r->scim_status ? r->scim_status : 500, (const char *)r->body, r->body_len, NULL);
        ocd_nl_flush_out(c);
        ocd_nl_conn_close(ep, conns, c->fd);
    }
    /* Deactivated or brought back: its connections and every roster hear it,
     * as when an admin removes or restores a member. */
    if (r->scim_fanout) {
        ocd_dbres u = { 0 };
        u.type = OCD_RES_USER_UPDATED;
        u.user_id = r->user_id; u.role = r->role; u.disabled = r->disabled;
        ocd_nl_result_user_updated(ep, conns, dbw, &u);
    }
}


/* One webhook post (POST under WEBHOOK_PREFIX), from a connection or
 * forwarded by central (hookfwd.h): its job submitted for `conn_id`, 0; or
 * answered at once, -1, with the status and text to answer in *status, *msg. */
static int webhook_post(const ocd_http_req *req, uint64_t conn_id, ocd_dbwriter *dbw, int *status, const char **msg) {
    static const char PFX[] = WEBHOOK_PREFIX;
    size_t pfx = sizeof PFX - 1;
    *status = 404; *msg = "not found\n";
    if (req->path_len <= pfx || memcmp(req->path, PFX, pfx) != 0) return -1;
    const char *tokhex = req->path + pfx;
    size_t tokhexlen = req->path_len - pfx;
    const char *q = memchr(tokhex, '?', tokhexlen);      /* drop any query string */
    if (q) tokhexlen = (size_t)(q - tokhex);

    uint8_t token[OCW_SESSION_TOKEN_LEN];
    if (ocd_nl_hex_decode(tokhex, tokhexlen, token, sizeof token) != (int)sizeof token) return -1;
    /* What the payload says, composed and capped at a message's size (ARCH-71). */
    char *text = malloc(OCW_MAX_BODY_SIZE + 1);
    size_t tlen = 0;
    *status = 500; *msg = "error\n";
    if (!text) return -1;
    if (!ocd_http_webhook_payload(req, text, OCW_MAX_BODY_SIZE + 1, &tlen) || tlen == 0) {
        free(text);
        *status = 400; *msg = "empty message\n";
        return -1;
    }

    char key[2 * OCW_SESSION_TOKEN_LEN + 1];
    size_t klen = tokhexlen < sizeof key - 1 ? tokhexlen : sizeof key - 1;
    memcpy(key, tokhex, klen); key[klen] = '\0';
    uint64_t now = ocd_nl_now_ms();
    if (ocd_nl_webhook_rl && ocd_ratelimit_blocked(ocd_nl_webhook_rl, key, now)) {
        free(text);
        *status = 429; *msg = "rate limited\n";
        return -1;
    }
    if (ocd_nl_webhook_rl) ocd_ratelimit_record(ocd_nl_webhook_rl, key, now);

    ocd_job *j = ocd_job_new(OCD_JOB_WEBHOOK_POST, conn_id);
    if (!j || ocd_job_set_token(j, token, sizeof token) != 0 ||
        ocd_job_set_body(j, text, tlen) != 0) {
        free(text);
        ocd_job_free(j);
        return -1;
    }
    free(text);                /* the job holds its own copy */
    ocd_nl_submit_content(-1, NULL, dbw, j, "webhook", conn_id);
    return 0;
}

/* Dispatch one webhook post, routed here by the I/O thread (POST under
 * WEBHOOK_PREFIX). Returns 0 to keep the connection (the post is awaiting its
 * result) or -1 to close (a response has been queued). */
static int on_http_request(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw) {
    int status;
    const char *msg;
    if (webhook_post(req, c->conn_id, dbw, &status, &msg) != 0) {
        ocd_nl_http_reply(c, status, "text/plain", msg, strlen(msg));
        return -1;
    }
    c->http_pending = 1;       /* response written when the post result returns */
    return 0;
}

/* ---- webhook forwarding (hookfwd.h) ------------------------------------------- */

void ocd_nl_hfw_sync(int ep) {
    ocd_hookfwd *h = __atomic_load_n(&ocd_nl_hfw, __ATOMIC_ACQUIRE);
    if (!h || ocd_nl_hfw_fd >= 0) return;
    ocd_nl_hfw_fd = ocd_hookfwd_eventfd(h);
    if (ocd_nl_hfw_fd < 0) return;
    struct epoll_event ev;
    memset(&ev, 0, sizeof ev);
    ev.events = EPOLLIN; ev.data.fd = ocd_nl_hfw_fd;
    epoll_ctl(ep, EPOLL_CTL_ADD, ocd_nl_hfw_fd, &ev);
}

/* Each request central handed down, handled as the same post made directly;
 * its answer goes back to the worker when the post's result returns, or now
 * when it is refused. */
void ocd_nl_hfw_drain(int ep, conn **conns, ocd_dbwriter *dbw) {
    (void)ep; (void)conns;
    ocd_hookfwd *h = __atomic_load_n(&ocd_nl_hfw, __ATOMIC_ACQUIRE);
    if (!h) return;
    uint64_t cnt;
    while (read(ocd_hookfwd_eventfd(h), &cnt, sizeof cnt) > 0) {}
    ocd_hookfwd_req fr;
    while (ocd_hookfwd_take(h, &fr)) {
        ocd_http_req req;
        memset(&req, 0, sizeof req);
        req.method = "POST"; req.method_len = 4;
        req.path = fr.path; req.path_len = strlen(fr.path);
        req.body = fr.body ? fr.body : ""; req.body_len = fr.body_len;
        req.is_json = !strncasecmp(fr.ctype, "application/json", 16);
        req.is_form = !strncasecmp(fr.ctype, "application/x-www-form-urlencoded", 33);
        int status;
        const char *msg;
        if (webhook_post(&req, OCD_HOOKFWD_CONN_BIT | fr.seq, dbw, &status, &msg) != 0)
            ocd_hookfwd_answer(h, fr.seq, status, "text/plain", msg, strlen(msg));
        ocd_hookfwd_req_free(&fr);
    }
}

/* An HTTP connection's request for a loop route, parsed and routed by its I/O
 * thread; every refusal was answered there. Returns 0 to keep, -1 to close. */
int ocd_nl_on_http_req(conn *c, const ocd_io_event *e, ocd_dbwriter *dbw) {
    if (c->http_pending) return 0;              /* one request per connection */
    const char *d = (const char *)e->data;
    ocd_http_req req;
    memset(&req, 0, sizeof req);
    req.method = d;                               req.method_len = e->method_len;
    req.path   = d + e->method_len;               req.path_len   = e->path_len;
    req.body   = d + e->method_len + e->path_len; req.body_len   = e->body_len;
    const char *after = req.body + e->body_len;
    if (e->host_len)   { req.host = after;                 req.host_len = e->host_len; }
    if (e->origin_len) { req.origin = after + e->host_len; req.origin_len = e->origin_len; }
    const char *xh = after + e->host_len + e->origin_len;
    if (e->auth_len) { req.authorization = xh; req.authorization_len = e->auth_len; }
    xh += e->auth_len;
    if (e->mcpv_len) { req.mcp_version = xh; req.mcp_version_len = e->mcpv_len; }
    xh += e->mcpv_len;
    if (e->mcpm_len) { req.mcp_method = xh; req.mcp_method_len = e->mcpm_len; }
    xh += e->mcpm_len;
    if (e->mcpn_len) { req.mcp_name = xh; req.mcp_name_len = e->mcpn_len; }
    xh += e->mcpn_len;
    if (e->htime_len) { req.hook_time = xh; req.hook_time_len = e->htime_len; }
    xh += e->htime_len;
    if (e->hsig_len) { req.hook_sig = xh; req.hook_sig_len = e->hsig_len; }
    xh += e->hsig_len;
    if (e->idem_len) { req.idem_key = xh; req.idem_key_len = e->idem_len; }
    req.is_json = e->is_json;
    req.is_form = e->is_form;
    req.content_length = (size_t)e->stream_len;   /* a streamed body's, still to come */
    static const char PFX[] = WEBHOOK_PREFIX;
    if (req.path_len >= sizeof PFX - 1 && memcmp(req.path, PFX, sizeof PFX - 1) == 0)
        return on_http_request(c, &req, dbw);
    if (req.path_len == sizeof OCD_ADDRESS_PROOF_PATH - 1 &&
        memcmp(req.path, OCD_ADDRESS_PROOF_PATH, req.path_len) == 0)
        return ocd_nl_on_address_proof(c, &req);
    if (req.path_len >= sizeof MCP_PATH - 1 && memcmp(req.path, MCP_PATH, sizeof MCP_PATH - 1) == 0 &&
        (req.path_len == sizeof MCP_PATH - 1 || req.path[sizeof MCP_PATH - 1] == '?'))
        return ocd_nl_on_mcp(c, &req, dbw);
    if (req.path_len >= sizeof OCD_SCIM_PREFIX - 1 && memcmp(req.path, OCD_SCIM_PREFIX, sizeof OCD_SCIM_PREFIX - 1) == 0)
        return ocd_nl_on_scim(c, &req, dbw);
    if (ocd_config_get()->api.enabled && req.path_len >= sizeof OCD_APP_AUTHORIZE_PATH - 1 &&
        memcmp(req.path, OCD_APP_AUTHORIZE_PATH, sizeof OCD_APP_AUTHORIZE_PATH - 1) == 0 &&
        (req.path_len == sizeof OCD_APP_AUTHORIZE_PATH - 1 || req.path[sizeof OCD_APP_AUTHORIZE_PATH - 1] == '?'))
        return ocd_nl_on_app_authorize(c, &req, dbw);
    if (req.path_len >= sizeof OCD_APP_RESPONSE_PREFIX - 1 &&
        memcmp(req.path, OCD_APP_RESPONSE_PREFIX, sizeof OCD_APP_RESPONSE_PREFIX - 1) == 0)
        return ocd_nl_on_app_response(c, &req, dbw);
    if (req.path_len >= sizeof OCD_APP_HOOK_PREFIX - 1 && memcmp(req.path, OCD_APP_HOOK_PREFIX, sizeof OCD_APP_HOOK_PREFIX - 1) == 0)
        return ocd_nl_on_app_hook(c, &req, dbw);
    if (req.path_len >= sizeof OCD_APP_CONNECT_PREFIX - 1 &&
        memcmp(req.path, OCD_APP_CONNECT_PREFIX, sizeof OCD_APP_CONNECT_PREFIX - 1) == 0)
        return ocd_nl_on_app_connect(c, &req, dbw);
    if (ocd_config_get()->api.enabled && req.path_len >= sizeof OCD_WEBAPI_PREFIX - 1 &&
        memcmp(req.path, OCD_WEBAPI_PREFIX, sizeof OCD_WEBAPI_PREFIX - 1) == 0)
        return ocd_nl_on_webapi(c, &req, dbw);
    if (ocd_config_get()->mcp.enabled && ocd_nl_is_oauth_path(&req)) return ocd_nl_on_oauth(c, &req, dbw);
    if (ocd_config_get()->widget.enabled && req.path_len >= sizeof OCD_WIDGET_PREFIX - 1 &&
        memcmp(req.path, OCD_WIDGET_PREFIX, sizeof OCD_WIDGET_PREFIX - 1) == 0)
        return ocd_nl_on_widget(c, &req, dbw);
    if (req.path_len == 13 && memcmp(req.path, "/mail/inbound", 13) == 0) return ocd_nl_on_mail_inbound(c, &req);
    if (req.path_len >= 6 && memcmp(req.path, "/mail/", 6) == 0) return ocd_nl_on_mail_link(c, &req, dbw);
    return ocd_nl_on_web_page(c, &req, dbw);
}
