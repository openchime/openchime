/* The event loop (netloop.h): the handshake and sign-in, AUTH_BEGIN, direct
 * connections, device codes, sessions, resetting a credential and signing
 * out (AUTH.md). */

#include "ocd/netloop.priv.h"

static void handle_auth_begin_direct(conn *c, const ocw_auth_begin *b, int idx);
static void handle_auth_begin_local(conn *c, const ocw_auth_begin *b, ocd_dbwriter *dbw);
static int on_device_page(conn *c, int post, const char *q, ocd_dbwriter *dbw);
static int on_step_page(conn *c, const char *q, ocd_dbwriter *dbw);
static int on_security_page(conn *c, int post, const char *q, ocd_dbwriter *dbw);
static int on_reset_page(conn *c, int post, const char *q, ocd_dbwriter *dbw);
static int pk_challenge(char out[48]);

/* Device codes (AUTH.md §8.11): the pending requests, and how often one source
 * may look a code up on the /device page -- a guessed code is the attack. */
__thread ocd_devcodes  *ocd_nl_devcodes;

/* Direct connections (AUTH.md §8.5): set before serving. */
struct ocd_oidcrp  *ocd_nl_rp;

ocd_oidc_connect    ocd_nl_direct[OCD_OIDC_MAX_CONNECT];

int                ocd_nl_n_direct;

__thread ocd_websteps  *ocd_nl_websteps;

static __thread direct_pending g_pending[DIRECT_MAX];

static __thread char g_req_rp[256], g_req_origin[300], g_req_host[260];

enroll_ident *ocd_nl_enroll;

ocd_dl *ocd_nl_demo_limits;   /* below: a demo workspace's limits, NULL in any other mode */

/* A demo workspace's daily limits (demolimits.h): NULL in any other mode. */
ocd_dl *ocd_nl_demo_limits;

/* A demo's refusal: an ERROR saying which limit, with `ctx` (an idempotency
 * key, or nothing) for the client to match it to what it asked. */
int ocd_nl_demo_refuse(conn *c, const uint8_t *ctx, size_t ctx_len, ocd_dl_kind k) {
    uint8_t tmp[320]; ocw_wbuf w; ocw_wbuf_init(&w, tmp, sizeof tmp);
    ocw_error e = { OCW_ERR_DEMO_LIMIT, 0, { ctx, ctx_len }, ocw_slice_str(ocd_dl_why(k)) };
    if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) != OCW_OK) return -1;
    return ocd_nl_out_append(c, tmp, w.len);
}

/* A result that revoked a user's sessions (`revoked`) closes the user's other
 * connections: each is authenticated in memory, so deleting its session row
 * alone would leave it working until it dropped by itself (REQ-182). */
void ocd_nl_close_revoked(int ep, conn **conns, const ocd_dbres *r) {
    if (r->revoked_session && r->user_id) {   /* one session signed out: its connections */
        for (conn *t = ocd_nl_user_head(r->user_id), *next; t; t = next) {
            next = t->u_next;
            if (t->session_id == r->revoked_session) ocd_nl_conn_close(ep, conns, t->fd);
        }
    }
    if (!r->revoked || !r->user_id) return;
    for (conn *t = ocd_nl_user_head(r->user_id), *next; t; t = next) {
        next = t->u_next;
        if (t->conn_id != r->conn_id) ocd_nl_conn_close(ep, conns, t->fd);
    }
}

int ocd_nl_frame_revoke_session(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_revoke_session rs;
    if (ocw_decode_revoke_session(&p, &rs) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_REVOKE_SESSION, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->target_user_id = rs.session_id;
    j->message_id = c->session_id;      /* so the list marks "this device" */
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_reset_credential(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_reset_credential rc;
    if (ocw_decode_reset_credential(&p, &rc) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_RESET_CREDENTIAL, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->target_user_id = rc.user_id;
    j->scope = rc.clear_factors ? 1 : 0;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_list_sessions(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr; (void)p;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_SESSIONS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->message_id = c->session_id;      /* so the list can mark "this device" */
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_connection_code(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    ocd_job *j = NULL;
    if (hdr.msg_type == OCW_MSG_CONNECTION_CODE) {
        ocw_connection_code m;
        if (ocw_decode_connection_code(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_OAUTH_CODE_FIND, c->conn_id))) return -1;
        j->oa_code = ocd_nl_slice_dup(m.code);
    } else if (hdr.msg_type == OCW_MSG_CONNECTION_DECIDE) {
        ocw_connection_decide m;
        if (ocw_decode_connection_decide(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_OAUTH_DECIDE, c->conn_id))) return -1;
        j->oa_code = ocd_nl_slice_dup(m.code);
        j->oa_approve = m.approve;
        j->oa_lifetime = m.lifetime_days;
    } else if (hdr.msg_type == OCW_MSG_LIST_CONNECTIONS) {
        ocw_list_connections m;
        if (ocw_decode_list_connections(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_OAUTH_LIST, c->conn_id))) return -1;
        j->oa_all = m.all;
    } else {
        ocw_revoke_connection m;
        if (ocw_decode_revoke_connection(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_OAUTH_REVOKE, c->conn_id))) return -1;
        j->oa_conn_id = m.connection_id;
        j->oa_all = m.all;
    }
    if (!ocd_config_get()->mcp.connections) {
        ocd_job_free(j);
        uint8_t tmp[96]; ocw_wbuf ew; ocw_wbuf_init(&ew, tmp, sizeof tmp);
        ocw_error e = { OCW_ERR_CONNECTIONS_OFF, 0, { NULL, 0 }, ocw_slice_str("AI clients are off") };
        if (ocw_encode_error(&ew, OCW_PROTOCOL_VERSION, &e) != OCW_OK || ocd_nl_out_append(c, tmp, ew.len) < 0) return -1;
        return FRAME_NEXT;
    }
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_credential_reset(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_credential_reset cr = { r->user_id, { r->body, r->body_len } };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_credential_reset(&w, OCW_PROTOCOL_VERSION, &cr) == OCW_OK)
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_session_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_session_entry ents[OCW_MAX_SESSIONS];
    uint16_t n = 0;
    for (size_t i = 0; i < r->n_sessions && n < OCW_MAX_SESSIONS; i++) ents[n++] = r->sessions[i];
    ocw_session_list sl = { n, ents };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_session_list(&w, OCW_PROTOCOL_VERSION, &sl);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

/* Build WELCOME/REJECT for a HELLO into the connection's out buffer.
 * Returns 0 to keep the connection, -1 to close it (fatal REJECT/malformed). */
int ocd_nl_handle_hello(conn *c, ocw_rbuf *payload, ocd_dbwriter *dbw) {
    ocw_hello h;
    ocw_wbuf w;
    uint8_t tmp[128];
    if (ocw_decode_hello(payload, &h) != OCW_OK) {
        ocw_wbuf_init(&w, tmp, sizeof tmp);
        ocw_reject rej = { OCW_ERR_MALFORMED_FRAME, ocw_slice_str("bad HELLO") };
        ocw_encode_reject(&w, &rej);
        ocd_nl_out_append(c, tmp, w.len);
        return -1;
    }
    uint16_t chosen = 0, code = 0;
    if (ocw_negotiate_version(h.min_version, h.max_version,
                             OCW_PROTOCOL_VERSION, OCW_PROTOCOL_VERSION,
                             &chosen, &code) != OCW_OK) {
        ocw_wbuf_init(&w, tmp, sizeof tmp);
        ocw_reject rej = { code, ocw_slice_str("unsupported protocol version") };
        ocw_encode_reject(&w, &rej);
        ocd_nl_out_append(c, tmp, w.len);
        return -1;
    }
    ocw_wbuf_init(&w, tmp, sizeof tmp);
    ocw_welcome wel = { chosen, ocd_nl_now_ms() };
    ocw_encode_welcome(&w, &wel);
    ocd_nl_out_append(c, tmp, w.len);
    c->version = chosen;   /* what every later frame on this connection must carry */
    /* What the device calls itself, one line of it. */
    size_t dl = h.client_info.len < sizeof c->device - 1 ? h.client_info.len : sizeof c->device - 1;
    while (dl && dl < h.client_info.len && (h.client_info.ptr[dl] & 0xC0) == 0x80) dl--;
    memcpy(c->device, h.client_info.ptr, dl);
    c->device[dl] = '\0';
    for (char *d = c->device; *d; d++) if ((unsigned char)*d < 0x20 || *d == 0x7F) *d = ' ';

    /* Immediately say which sources this deployment signs people in with
     * (AUTH.md §8.1). A client draws one control per entry; resuming a session is
     * always accepted and is not listed. */
    {
        uint8_t cbuf[1024]; ocw_wbuf cw; ocw_wbuf_init(&cw, cbuf, sizeof cbuf);
        uint8_t methods = ocd_dbwriter_auth_methods(dbw);
        ocw_auth_challenge ch;
        memset(&ch, 0, sizeof ch);
        if (methods & OCW_AUTH_LOCAL)
            ch.sources[ch.n_sources++] = (ocw_auth_source){
                ocw_slice_str(OCW_SOURCE_ID_LOCAL), OCW_SOURCE_LOCAL, ocw_slice_str("Password") };
        if (methods & OCW_AUTH_OIDC)
            ch.sources[ch.n_sources++] = (ocw_auth_source){
                ocw_slice_str(OCW_SOURCE_ID_RELAY), OCW_SOURCE_RELAY,
                ocw_slice_str("Continue in your browser") };
        /* Each direct connection, by the operator's own label (AUTH.md §8.5). */
        static const char *const IDS[OCD_OIDC_MAX_CONNECT] = { "oidc-1", "oidc-2", "oidc-3", "oidc-4" };
        for (int i = 0; i < ocd_nl_n_direct && ch.n_sources < OCW_MAX_SOURCES; i++)
            ch.sources[ch.n_sources++] = (ocw_auth_source){
                .id = ocw_slice_str(IDS[i]), .kind = OCW_SOURCE_OIDC, .label = ocw_slice_str(ocd_nl_direct[i].label) };
        ocw_encode_auth_challenge(&cw, OCW_PROTOCOL_VERSION, &ch);
        ocd_nl_out_append(c, cbuf, cw.len);
    }
    return 0;
}

/* RFC 8252: a native client's redirect is loopback, plain http, with a port of
 * its choosing. Anything else is refused before it is echoed into a URL the
 * person's browser will follow — a token delivered anywhere else is a token
 * delivered to somebody else. */
static int is_loopback_redirect(const char *u, size_t n) {
    static const char *const HOSTS[] = { "http://127.0.0.1", "http://localhost", "http://[::1]" };
    for (size_t h = 0; h < sizeof HOSTS / sizeof HOSTS[0]; h++) {
        size_t hl = strlen(HOSTS[h]);
        if (n <= hl || strncmp(u, HOSTS[h], hl) != 0) continue;
        const char *p = u + hl, *end = u + n;
        if (*p == ':') {                       /* optional :port, digits only */
            p++;
            const char *d = p;
            while (p < end && *p >= '0' && *p <= '9') p++;
            if (p == d || p - d > 5) return 0;
        }
        if (p == end) return 1;
        if (*p != '/') return 0;               /* "127.0.0.1.evil.example" ends here */
        for (; p < end; p++)
            if ((unsigned char)*p <= 0x20 || *p == '#' || (unsigned char)*p >= 0x7f) return 0;
        return 1;
    }
    return 0;
}

static int is_challenge(const char *s, size_t n) {
    if (n != 43) return 0;                     /* base64url(SHA-256), unpadded */
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '_')) return 0;
    }
    return 1;
}

static void send_auth_error(conn *c, uint16_t code, const char *what) {
    uint8_t ebuf[160]; ocw_wbuf ew; ocw_wbuf_init(&ew, ebuf, sizeof ebuf);
    ocw_error e = { code, 0, ocw_slice_str("auth"), ocw_slice_str(what) };
    ocw_encode_error(&ew, c->version, &e);
    ocd_nl_out_append(c, ebuf, ew.len);
}

/* The daemon builds the whole URL, so the client never assembles or parses an
 * operator's string and the audience reaches the relay from the one party that
 * knows it. Nothing is kept: the challenge rides the URL out and comes back
 * inside the token as `nonce` (§8.2). */
static void handle_auth_begin_local(conn *c, const ocw_auth_begin *b, ocd_dbwriter *dbw);

void ocd_nl_handle_auth_begin(conn *c, const ocw_auth_begin *b, ocd_dbwriter *dbw) {
    if (b->source.len == strlen(OCW_SOURCE_ID_LOCAL) &&
        memcmp(b->source.ptr, OCW_SOURCE_ID_LOCAL, b->source.len) == 0) {
        handle_auth_begin_local(c, b, dbw);
        return;
    }
    int di = ocd_nl_direct_index(b->source.ptr, b->source.len);
    if (di >= 0) { handle_auth_begin_direct(c, b, di); return; }
    const char *origin = ocd_dbwriter_relay_origin(dbw);
    const char *aud = ocd_dbwriter_oidc_audience(dbw);
    if (!(ocd_dbwriter_auth_methods(dbw) & OCW_AUTH_OIDC) || !origin[0] || !aud[0] ||
        b->source.len != strlen(OCW_SOURCE_ID_RELAY) ||
        memcmp(b->source.ptr, OCW_SOURCE_ID_RELAY, b->source.len) != 0) {
        send_auth_error(c, OCW_ERR_AUTH_SOURCE_UNAVAILABLE, "no such sign-in source");
        return;
    }
    if (!(is_loopback_redirect((const char *)b->redirect_uri.ptr, b->redirect_uri.len) ||
          ocd_webapp_is_redirect((const char *)b->redirect_uri.ptr, b->redirect_uri.len, c->ws_host)) ||
        !is_challenge((const char *)b->challenge.ptr, b->challenge.len)) {
        fprintf(stderr, "sign-in: refused AUTH_BEGIN: redirect_uri %.*s is not loopback nor this daemon's app (page host '%s')\n",
                (int)(b->redirect_uri.len < 200 ? b->redirect_uri.len : 200), (const char *)b->redirect_uri.ptr, c->ws_host);
        send_auth_error(c, OCW_ERR_AUTH_INVALID_TOKEN, "redirect_uri must be loopback");
        return;
    }
    char url[2048];
    size_t o = (size_t)snprintf(url, sizeof url, "%s" OCW_CENTRAL_OIDC "/authorize?workspace=", origin);
    if (o >= sizeof url ||
        ocd_nl_pct_append(url, sizeof url, &o, aud, strlen(aud)) != 0) goto too_long;
    if (o + 14 >= sizeof url) goto too_long;
    memcpy(url + o, "&redirect_uri=", 15); o += 14;
    if (ocd_nl_pct_append(url, sizeof url, &o, (const char *)b->redirect_uri.ptr, b->redirect_uri.len) != 0)
        goto too_long;
    if (o + 7 >= sizeof url) goto too_long;
    memcpy(url + o, "&nonce=", 8); o += 7;
    if (ocd_nl_pct_append(url, sizeof url, &o, (const char *)b->challenge.ptr, b->challenge.len) != 0)
        goto too_long;
    {
        uint8_t rbuf[2200]; ocw_wbuf rw; ocw_wbuf_init(&rw, rbuf, sizeof rbuf);
        ocw_auth_redirect ar = { ocw_slice_str(url) };
        if (ocw_encode_auth_redirect(&rw, c->version, &ar) == OCW_OK) ocd_nl_out_append(c, rbuf, rw.len);
    }
    return;
too_long:
    send_auth_error(c, OCW_ERR_AUTH_INVALID_TOKEN, "redirect_uri is too long");
}

/* "oidc-<n>" for a configured connection: its index, or -1. */
int ocd_nl_direct_index(const uint8_t *s, size_t n) {
    if (n != 6 || memcmp(s, "oidc-", 5) != 0 || s[5] < '1' || s[5] > '0' + ocd_nl_n_direct) return -1;
    return s[5] - '1';
}

static void handle_auth_begin_direct(conn *c, const ocw_auth_begin *b, int idx) {
    char authz[512];
    if (!ocd_nl_rp || !ocd_oidcrp_ready(ocd_nl_rp, idx, authz, sizeof authz)) {
        send_auth_error(c, OCW_ERR_AUTH_SOURCE_UNAVAILABLE, "the sign-in provider cannot be reached");
        return;
    }
    if (!(is_loopback_redirect((const char *)b->redirect_uri.ptr, b->redirect_uri.len) ||
          ocd_webapp_is_redirect((const char *)b->redirect_uri.ptr, b->redirect_uri.len, c->ws_host)) ||
        !is_challenge((const char *)b->challenge.ptr, b->challenge.len) || b->redirect_uri.len >= 560) {
        fprintf(stderr, "sign-in: refused AUTH_BEGIN: redirect_uri %.*s is not loopback nor this daemon's app (page host '%s')\n",
                (int)(b->redirect_uri.len < 200 ? b->redirect_uri.len : 200), (const char *)b->redirect_uri.ptr, c->ws_host);
        send_auth_error(c, OCW_ERR_AUTH_INVALID_TOKEN, "redirect_uri must be loopback");
        return;
    }
    uint64_t now = ocd_nl_now_ms();
    char key[OCD_SRC_LEN];
    ocd_source_key(c->source, key, sizeof key);
    direct_pending *slot = NULL;
    int mine = 0;
    for (int i = 0; i < DIRECT_MAX; i++) {
        if (g_pending[i].used && now >= g_pending[i].expires_ms) { ocx_e2e_wipe(&g_pending[i], sizeof g_pending[i]); }
        if (!g_pending[i].used) { if (!slot) slot = &g_pending[i]; continue; }
        if (!strcmp(g_pending[i].source, key)) mine++;
    }
    if (!slot || mine >= DIRECT_PER_SOURCE) {
        send_auth_error(c, OCW_ERR_AUTH_RATE_LIMITED, "too many sign-ins under way");
        return;
    }
    direct_pending p;
    memset(&p, 0, sizeof p);
    p.idx = idx;
    snprintf(p.source, sizeof p.source, "%s", key);
    memcpy(p.challenge, b->challenge.ptr, b->challenge.len);
    /* The redirect as the provider will see it: `localhost` where the connection
     * says its provider matches that name. */
    char ru[600];
    snprintf(ru, sizeof ru, "%.*s", (int)b->redirect_uri.len, (const char *)b->redirect_uri.ptr);
    if (ocd_nl_direct[idx].localhost && strncmp(ru, "http://127.0.0.1", 16) == 0)
        snprintf(p.redirect, sizeof p.redirect, "http://localhost%s", ru + 16);
    else
        snprintf(p.redirect, sizeof p.redirect, "%s", ru);
    uint8_t h[32];
    char cc[48];
    if (ocd_nl_rand64(p.state) || ocd_nl_rand64(p.verifier) || ocd_nl_rand64(p.nonce) ||
        mbedtls_sha256((const unsigned char *)p.verifier, strlen(p.verifier), h, 0) != 0 ||
        ocd_base64url_encode(h, sizeof h, cc) >= sizeof cc) {
        send_auth_error(c, OCW_ERR_INTERNAL, "internal");
        return;
    }
    char url[2400];
    size_t o = (size_t)snprintf(url, sizeof url, "%s%sresponse_type=code&scope=openid%%20email%%20profile&client_id=",
                                authz, strchr(authz, '?') ? "&" : "?");
    int bad = o >= sizeof url || ocd_nl_pct_append(url, sizeof url, &o, ocd_nl_direct[idx].client_id, strlen(ocd_nl_direct[idx].client_id));
    static const char *const K[] = { "&redirect_uri=", "&state=", "&nonce=", "&code_challenge=" };
    const char *V[] = { p.redirect, p.state, p.nonce, cc };
    for (int k = 0; !bad && k < 4; k++) {
        size_t kl = strlen(K[k]);
        if (o + kl >= sizeof url) { bad = 1; break; }
        memcpy(url + o, K[k], kl + 1); o += kl;
        bad = ocd_nl_pct_append(url, sizeof url, &o, V[k], strlen(V[k])) != 0;
    }
    if (!bad && o + 28 < sizeof url) { memcpy(url + o, "&code_challenge_method=S256", 28); o += 27; }
    else bad = 1;
    if (bad) { send_auth_error(c, OCW_ERR_AUTH_INVALID_TOKEN, "redirect_uri is too long"); return; }
    p.used = 1;
    p.expires_ms = now + DIRECT_TTL_MS;
    *slot = p;
    ocx_e2e_wipe(&p, sizeof p);
    uint8_t rbuf[2600]; ocw_wbuf rw; ocw_wbuf_init(&rw, rbuf, sizeof rbuf);
    ocw_auth_redirect ar = { ocw_slice_str(url) };
    if (ocw_encode_auth_redirect(&rw, c->version, &ar) == OCW_OK) ocd_nl_out_append(c, rbuf, rw.len);
}

/* AUTH for a direct connection: the code and state from the provider, and the
 * client's verifier. The state names the sign-in -- once -- and the verifier
 * must be the one the client's challenge was the hash of; then the worker
 * exchanges the code. A refusal goes through the writer like any other, to be
 * counted, audited and answered. */
void ocd_nl_handle_auth_direct(conn *c, const ocw_auth *a, int idx, ocd_dbwriter *dbw) {
    uint64_t now = ocd_nl_now_ms();
    direct_pending *p = NULL;
    for (int i = 0; i < DIRECT_MAX; i++)
        if (g_pending[i].used && now < g_pending[i].expires_ms && g_pending[i].idx == idx &&
            a->state.len == strlen(g_pending[i].state) &&
            ocd_ct_eq(a->state.ptr, g_pending[i].state, a->state.len)) { p = &g_pending[i]; break; }
    const char *why = !p ? "state" :
                      !ocd_jwt_nonce_matches(p->challenge, a->proof.ptr, a->proof.len) ? "verifier" :
                      a->credential.len == 0 || a->credential.len >= 1024 ? "code" : NULL;
    char code[1024];
    snprintf(code, sizeof code, "%.*s", (int)(a->credential.len < 1024 ? a->credential.len : 0), (const char *)a->credential.ptr);
    if (!why && ocd_oidcrp_exchange(ocd_nl_rp, idx, c->conn_id, code, p->redirect, p->verifier, p->nonce, c->source) != 0)
        why = "busy";
    if (p) ocx_e2e_wipe(p, sizeof *p);   /* one use, whatever came of it */
    ocx_e2e_wipe(code, sizeof code);
    if (!why) return;
    ocd_job *j = ocd_job_new(OCD_JOB_AUTH, c->conn_id);
    ocd_direct_auth *d = j ? calloc(1, sizeof *d) : NULL;
    if (!d) { if (j) ocd_job_free(j); send_auth_error(c, OCW_ERR_INTERNAL, "internal"); return; }
    d->err = strcmp(why, "busy") ? OCW_ERR_AUTH_INVALID_TOKEN : OCW_ERR_AUTH_SOURCE_UNAVAILABLE;
    snprintf(d->reason, sizeof d->reason, "%s", why);
    j->method = OCW_AUTH_OIDC;
    j->direct = d;
    memcpy(j->source, c->source, sizeof j->source);
    memcpy(j->device, c->device, sizeof j->device);
    ocd_dbwriter_submit(dbw, j);
}

/* A local account signs in on this daemon's own pages (AUTH.md §8.10). The
 * answer is a PATH: whether the browser reaches it directly or through the
 * client's loopback tunnel is the client's call, made from how it judged this
 * daemon's certificate, so the daemon names no host. */
static void handle_auth_begin_local(conn *c, const ocw_auth_begin *b, ocd_dbwriter *dbw) {
    if (!ocd_dbwriter_local_browser(dbw)) {
        send_auth_error(c, OCW_ERR_AUTH_SOURCE_UNAVAILABLE, "no such sign-in source");
        return;
    }
    if (!(is_loopback_redirect((const char *)b->redirect_uri.ptr, b->redirect_uri.len) ||
          ocd_webapp_is_redirect((const char *)b->redirect_uri.ptr, b->redirect_uri.len, c->ws_host)) ||
        !is_challenge((const char *)b->challenge.ptr, b->challenge.len)) {
        fprintf(stderr, "sign-in: refused AUTH_BEGIN: redirect_uri %.*s is not loopback nor this daemon's app (page host '%s')\n",
                (int)(b->redirect_uri.len < 200 ? b->redirect_uri.len : 200), (const char *)b->redirect_uri.ptr, c->ws_host);
        send_auth_error(c, OCW_ERR_AUTH_INVALID_TOKEN, "redirect_uri must be loopback");
        return;
    }
    char url[1024];
    size_t o = (size_t)snprintf(url, sizeof url, "/signin?redirect_uri=");
    if (ocd_nl_pct_append(url, sizeof url, &o, (const char *)b->redirect_uri.ptr, b->redirect_uri.len) != 0 ||
        o + 7 >= sizeof url) {
        send_auth_error(c, OCW_ERR_AUTH_INVALID_TOKEN, "redirect_uri is too long");
        return;
    }
    memcpy(url + o, "&nonce=", 8); o += 7;
    if (ocd_nl_pct_append(url, sizeof url, &o, (const char *)b->challenge.ptr, b->challenge.len) != 0) {
        send_auth_error(c, OCW_ERR_AUTH_INVALID_TOKEN, "redirect_uri is too long");
        return;
    }
    uint8_t rbuf[1200]; ocw_wbuf rw; ocw_wbuf_init(&rw, rbuf, sizeof rbuf);
    ocw_auth_redirect ar = { ocw_slice_str(url) };
    if (ocw_encode_auth_redirect(&rw, c->version, &ar) == OCW_OK) ocd_nl_out_append(c, rbuf, rw.len);
}

/* A client with no browser of its own asks for a code: the person enters it on
 * the /device page, on any device. Bound to the client's challenge, so what the
 * page's sign-in mints is good only with the client's verifier. */
void ocd_nl_handle_device_begin(conn *c, const ocw_auth_device_begin *b, ocd_dbwriter *dbw) {
    if (!ocd_dbwriter_local_browser(dbw) || !ocd_nl_devcodes ||
        b->source.len != strlen(OCW_SOURCE_ID_LOCAL) ||
        memcmp(b->source.ptr, OCW_SOURCE_ID_LOCAL, b->source.len) != 0) {
        send_auth_error(c, OCW_ERR_AUTH_SOURCE_UNAVAILABLE, "no such sign-in source");
        return;
    }
    if (!is_challenge((const char *)b->challenge.ptr, b->challenge.len)) {
        send_auth_error(c, OCW_ERR_AUTH_INVALID_TOKEN, "not a challenge");
        return;
    }
    char ch[48], key[OCD_SRC_LEN], dcode[OCD_DEVICE_CODE_LEN + 1], ucode[OCD_USER_CODE_LEN + 1];
    memcpy(ch, b->challenge.ptr, b->challenge.len); ch[b->challenge.len] = '\0';
    ocd_source_key(c->source, key, sizeof key);
    if (ocd_devcodes_begin(ocd_nl_devcodes, key, c->source, ch, ocd_nl_now_ms(), dcode, ucode) != 0) {
        send_auth_error(c, OCW_ERR_AUTH_RATE_LIMITED, "too many sign-in codes waiting");
        return;
    }
    uint64_t ttl = __atomic_load_n(&ocd_nl_device_ttl_ms, __ATOMIC_RELAXED);
    if (!ttl) ttl = OCD_DEVICE_TTL_MS;
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_auth_device ad = { ocw_slice_str(dcode), ocw_slice_str(ucode), ocw_slice_str("/device"),
                          (uint16_t)ocd_devcodes_interval(ocd_nl_devcodes), (uint16_t)(ttl / 1000u ? ttl / 1000u : 1) };
    if (ocw_encode_auth_device(&w, c->version, &ad) == OCW_OK) ocd_nl_out_append(c, buf, w.len);
    ocx_e2e_wipe(dcode, sizeof dcode);
}

/* Has the code been approved? Its secret, not the code a person sees, is what
 * collects the token. */
void ocd_nl_handle_device_poll(conn *c, const ocw_auth_device_poll *dp) {
    char dcode[OCD_DEVICE_CODE_LEN + 1];
    if (!ocd_nl_devcodes || dp->device_code.len != OCD_DEVICE_CODE_LEN) {
        send_auth_error(c, OCW_ERR_AUTH_EXPIRED, "no such sign-in code");
        return;
    }
    memcpy(dcode, dp->device_code.ptr, OCD_DEVICE_CODE_LEN); dcode[OCD_DEVICE_CODE_LEN] = '\0';
    char *tok = NULL;
    unsigned interval = OCD_DEVICE_INTERVAL_S;
    int st = ocd_devcodes_poll(ocd_nl_devcodes, dcode, ocd_nl_now_ms(), &tok, &interval);
    /* Waiting on a live code is not idling: the person may take longer to
     * approve than a connection is given to sign in, and closing it would only
     * make the client dial again -- or lose the token it has just collected, if
     * the close lands before its AUTH. The code's own life bounds the wait. */
    if (st == OCD_DEV_PENDING || st == OCD_DEV_SLOW || st == OCD_DEV_TOKEN) c->accepted_ms = ocd_nl_now_ms();
    switch (st) {
    case OCD_DEV_PENDING: send_auth_error(c, OCW_ERR_AUTH_PENDING, "not approved yet"); break;
    case OCD_DEV_SLOW: {
        char why[48];
        snprintf(why, sizeof why, "poll every %u seconds", interval);
        send_auth_error(c, OCW_ERR_AUTH_SLOW_DOWN, why);
        break; }
    case OCD_DEV_DENIED:  send_auth_error(c, OCW_ERR_AUTH_DENIED, "refused on the sign-in page"); break;
    case OCD_DEV_GONE:    send_auth_error(c, OCW_ERR_AUTH_EXPIRED, "the sign-in code expired"); break;
    case OCD_DEV_TOKEN: {
        uint8_t buf[4096]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_auth_device_token t = { ocw_slice_str(tok) };
        if (ocw_encode_auth_device_token(&w, c->version, &t) == OCW_OK) ocd_nl_out_append(c, buf, w.len);
        ocx_e2e_wipe(buf, sizeof buf);
        ocx_e2e_wipe(tok, strlen(tok));
        free(tok);
        break; }
    }
    ocx_e2e_wipe(dcode, sizeof dcode);
}

int ocd_nl_frame_logout(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_logout lo;
    if (ocw_decode_logout(&p, &lo) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_LOGOUT, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->scope = lo.scope;
    if (ocd_job_set_token(j, lo.session_token.ptr, lo.session_token.len) != 0) return -1;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

/* A page with its headers: the policy names the sign-in's callback.
 *
 * `scripts`: the page runs the passkey script (AUTH.md §8.6). */
static void web_reply_ex(conn *c, int status, const char *html, size_t len, const char *redirect_uri,
                         const char *location, int scripts) {
    char extra[1024], hdr[1536];
    if (ocd_page_headers_ex(redirect_uri, scripts, extra, sizeof extra) != 0) extra[0] = '\0';
    if (location) {
        size_t el = strlen(extra);
        int n = snprintf(extra + el, sizeof extra - el, "Location: %s\r\n", location);
        if (n < 0 || (size_t)n >= sizeof extra - el) { status = 500; extra[el] = '\0'; html = "error\n"; len = 6; }
    }
    size_t n = ocd_http_head_ex(hdr, sizeof hdr, status, "text/html; charset=utf-8", len, extra);
    if (!n) return;
    ocd_nl_out_append(c, (const uint8_t *)hdr, n);
    if (len) ocd_nl_out_append(c, (const uint8_t *)html, len);
}

static void web_reply(conn *c, int status, const char *html, size_t len, const char *redirect_uri,
                      const char *location) {
    web_reply_ex(c, status, html, len, redirect_uri, location, 0);
}

static void web_page(conn *c, int status, const ocd_page *pg) {
    size_t len = 0;
    char *html = ocd_page_render(pg, &len);
    if (!html) { ocd_nl_http_reply(c, 500, "text/plain", "error\n", 6); return; }
    int scripts = pg->pk_mode != 0 || (pg->kind == OCD_PAGE_SECURITY && pg->sec == OCD_SEC_CODES) ||
                  ocd_page_has_password(pg);
    int opts = (scripts ? OCD_PAGE_HDR_SCRIPTS : 0) |
               (pg->kind == OCD_PAGE_SIGNUP && pg->demo ? OCD_PAGE_HDR_PREFETCH : 0);
    web_reply_ex(c, status, html, len, pg->redirect_uri, NULL, opts);
    free(html);
}

/* A post is from the page itself: its Origin is this origin, which a form on
 * any other site cannot claim. The tunnel sends the daemon's origin for the
 * pages it serves, and nothing else (libs/ocapp/src/oca/signin.native.c). */
static int same_origin(const ocd_http_req *req) {
    if (!req->host || !req->origin || req->origin_len != 8 + req->host_len) return 0;
    return memcmp(req->origin, "https://", 8) == 0 &&
           memcmp(req->origin + 8, req->host, req->host_len) == 0;
}

/* A form or query field, bounded; "" when absent. -1 if malformed or too long. */
static int field_get(const char *q, const char *key, char *out, size_t cap) {
    int r = oct_query_get(q, key, out, cap);
    if (r == 0) out[0] = '\0';
    return r < 0 ? -1 : 0;
}

/* Whether `s` has the shape of a compact JWS: three base64url segments, the
 * last a signature, short enough to be an invite (AUTH.md §8.12). Its meaning
 * is the writer's to check. */
static int is_compact_jws(const char *s) {
    size_t n = strlen(s), dots = 0;
    if (n < 40 || n > 1000) return 0;
    for (size_t i = 0; i < n; i++) {
        char ch = s[i];
        if (ch == '.') { if (i == 0 || i + 1 == n || s[i - 1] == '.') return 0; dots++; }
        else if (!isalnum((unsigned char)ch) && ch != '-' && ch != '_') return 0;
    }
    return dots == 2;
}

static ocd_page_err demo_name_check(char *name) {
    size_t n = strlen(name), a = 0;
    while (a < n && isspace((unsigned char)name[a])) a++;
    while (n > a && isspace((unsigned char)name[n - 1])) n--;
    memmove(name, name + a, n - a);
    name[n - a] = '\0';
    n -= a;
    if (n == 0) return OCD_PERR_NAME_EMPTY;
    size_t chars = 0;
    for (utf8proc_ssize_t i = 0; i < (utf8proc_ssize_t)n;) {
        utf8proc_int32_t cp;
        utf8proc_ssize_t k = utf8proc_iterate((const utf8proc_uint8_t *)name + i, (utf8proc_ssize_t)n - i, &cp);
        if (k <= 0) return OCD_PERR_NAME_CHARS;
        utf8proc_category_t cat = utf8proc_category(cp);
        if (cat == UTF8PROC_CATEGORY_CC || cat == UTF8PROC_CATEGORY_CF || cat == UTF8PROC_CATEGORY_CN ||
            cat == UTF8PROC_CATEGORY_CS || cat == UTF8PROC_CATEGORY_CO) return OCD_PERR_NAME_CHARS;
        i += k;
        chars++;
    }
    if (chars > DEMO_NAME_MAX) return OCD_PERR_NAME_LONG;
    if (strcasecmp(name, "OpenChime") == 0 || strcasecmp(name, "OpenChime Demo") == 0) return OCD_PERR_NAME_RESERVED;
    return OCD_PERR_NONE;
}

/* The username a demo visitor gets: the name's ASCII letters and digits,
 * lowercased, up to 20, then "-" and four random base32 characters, so two
 * visitors of the same name are two people; "guest" when the name has none. */
static int demo_username(const char *name, char *out, size_t cap) {
    static const char B32[] = "abcdefghijklmnopqrstuvwxyz234567";
    char base[21];
    size_t o = 0;
    for (const char *p = name; *p && o < 20; p++)
        if (isalnum((unsigned char)*p) && !((unsigned char)*p & 0x80)) base[o++] = (char)tolower((unsigned char)*p);
    base[o] = '\0';
    uint8_t rnd[4];
    if (ocd_rand_bytes(rnd, sizeof rnd) != 0) return -1;
    int n = snprintf(out, cap, "%s-%c%c%c%c", o ? base : "guest",
                     B32[rnd[0] & 31], B32[rnd[1] & 31], B32[rnd[2] & 31], B32[rnd[3] & 31]);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

static void demo_page_facts(ocd_dbwriter *dbw, char *terms, size_t cap, unsigned *left_min) {
    (void)dbw;
    const char *url = __atomic_load_n(&ocd_nl_demo_terms, __ATOMIC_ACQUIRE);
    snprintf(terms, cap, "%s", url ? url : "");
    time_t now = ocs_clock_wall_s();
    unsigned left_s = (unsigned)(86400 - (unsigned long)(now % 86400));
    *left_min = (left_s + 59) / 60;
}

static int on_device_page(conn *c, int post, const char *q, ocd_dbwriter *dbw);   /* fwd */

static int on_step_page(conn *c, const char *q, ocd_dbwriter *dbw);               /* fwd */

/* Whether `req` came to one of the passkey names: its Host's name, and the
 * origin a browser there names (https, and the port unless 443). */
static int passkey_rp(const ocd_http_req *req, char rp[256], char origin[300]) {
    rp[0] = origin[0] = '\0';
    const char *names = __atomic_load_n(&ocd_nl_pk_names, __ATOMIC_ACQUIRE);
    if (!req->host || !req->host_len || req->host_len >= 255 || !names) return 0;
    char host[256];
    memcpy(host, req->host, req->host_len); host[req->host_len] = '\0';
    for (char *h = host; *h; h++) if (*h >= 'A' && *h <= 'Z') *h = (char)(*h - 'A' + 'a');
    char name[256];
    snprintf(name, sizeof name, "%s", host);
    char *colon = strrchr(name, ':');
    if (colon && !strchr(name, ']')) *colon = '\0';
    const char *p = names;
    while (*p) {
        const char *e = strchr(p, ',');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n && n == strlen(name) && strncasecmp(p, name, n) == 0) {
            snprintf(rp, 256, "%s", name);
            int port443 = !colon || strcmp(colon + 1, "443") == 0;
            snprintf(origin, 300, "https://%s", port443 ? name : host);
            return 1;
        }
        p = e ? e + 1 : p + n;
    }
    return 0;
}

static int on_security_page(conn *c, int post, const char *q, ocd_dbwriter *dbw); /* fwd */

static int pk_challenge(char out[48]);                                         /* fwd */

static int on_reset_page(conn *c, int post, const char *q, ocd_dbwriter *dbw);    /* fwd */

int ocd_nl_query_get(const char *q, const char *key, char *out, size_t cap) { return field_get(q, key, out, cap); }

int ocd_nl_on_web_page(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw) {
    const char *qm = memchr(req->path, '?', req->path_len);
    size_t plen = qm ? (size_t)(qm - req->path) : req->path_len;
    ocd_page_kind kind;
    if (plen == 7 && memcmp(req->path, "/signin", 7) == 0) kind = OCD_PAGE_SIGNIN;
    else if (plen == 7 && memcmp(req->path, "/signup", 7) == 0) kind = OCD_PAGE_SIGNUP;
    else if (plen == 17 && memcmp(req->path, "/account/password", 17) == 0) kind = OCD_PAGE_PASSWORD;
    else if (plen == 7 && memcmp(req->path, "/device", 7) == 0) kind = OCD_PAGE_DEVICE;
    else if (plen == 14 && memcmp(req->path, "/signin/verify", 14) == 0) kind = OCD_PAGE_STEP;
    else if (plen == 17 && memcmp(req->path, "/account/security", 17) == 0) kind = OCD_PAGE_SECURITY;
    else if (plen == 14 && memcmp(req->path, "/account/reset", 14) == 0) kind = OCD_PAGE_RESET;
    else if ((plen == 12 && memcmp(req->path, "/webauthn.js", 12) == 0) ||
             (plen == 9 && memcmp(req->path, "/codes.js", 9) == 0) ||
             (plen == 10 && memcmp(req->path, "/showpw.js", 10) == 0)) {
        /* A page's script: static, the passkey's, the recovery codes' copy
         * button (AUTH.md §8.6) or the show-password toggle. */
        size_t jl;
        const char *js = plen == 9 ? ocd_codes_js(&jl) : plen == 10 ? ocd_showpw_js(&jl) : ocd_webauthn_js(&jl);
        char hdr[512];
        size_t hn = ocd_http_head_ex(hdr, sizeof hdr, 200, "text/javascript; charset=utf-8", jl,
                                    "X-Content-Type-Options: nosniff\r\nCache-Control: no-cache\r\n");
        if (hn) { ocd_nl_out_append(c, (const uint8_t *)hdr, hn); ocd_nl_out_append(c, (const uint8_t *)js, jl); }
        return -1;
    }
    else { ocd_nl_http_reply(c, 404, "text/plain", "not found\n", 10); return -1; }
    size_t len;
    if (!ocd_dbwriter_local_browser(dbw)) {
        const char *b = ocd_page_unavailable(&len);
        web_reply(c, 404, b, len, NULL, NULL);
        return -1;
    }
    int post = req->method_len == 4 && memcmp(req->method, "POST", 4) == 0;
    passkey_rp(req, g_req_rp, g_req_origin);
    /* The request's Host, for the reset page's redirect check (webapp.h). */
    g_req_host[0] = '\0';
    if (req->host && req->host_len && req->host_len < sizeof g_req_host) {
        memcpy(g_req_host, req->host, req->host_len); g_req_host[req->host_len] = '\0';
    }

    /* The fields: the query's for a GET, the form's for a POST. */
    char q[WEB_MAX_BODY + 1];
    if (post) {
        if (!req->is_form || req->body_len > WEB_MAX_BODY || !same_origin(req)) {
            ocd_nl_http_reply(c, 403, "text/plain", "forbidden\n", 10);
            return -1;
        }
        memcpy(q, req->body, req->body_len);
        q[req->body_len] = '\0';
    } else {
        size_t ql = qm ? req->path_len - plen - 1 : 0;
        if (ql > WEB_MAX_BODY) { ocd_nl_http_reply(c, 400, "text/plain", "bad request\n", 12); return -1; }
        memcpy(q, qm ? qm + 1 : "", ql);
        q[ql] = '\0';
    }
    int sub = -2;
    if (kind == OCD_PAGE_DEVICE) sub = on_device_page(c, post, q, dbw);
    else if (kind == OCD_PAGE_STEP) sub = on_step_page(c, q, dbw);
    else if (kind == OCD_PAGE_SECURITY) sub = on_security_page(c, post, q, dbw);
    else if (kind == OCD_PAGE_RESET) sub = on_reset_page(c, post, q, dbw);
    if (sub != -2) {
        /* A page waiting on the writer remembers the trusted name it was reached
         * at, unless its ticket already said (a step's). */
        if (sub == 0 && c->web && !c->web->rp[0]) {
            snprintf(c->web->rp, sizeof c->web->rp, "%s", g_req_rp);
            snprintf(c->web->origin, sizeof c->web->origin, "%s", g_req_origin);
        }
        return sub;
    }
    web_req *w = calloc(1, sizeof *w);
    if (!w) { ocd_nl_http_reply(c, 500, "text/plain", "error\n", 6); return -1; }
    w->kind = kind;
    char pass[512] = "", confirm[512] = "", current[512] = "";
    int bad = field_get(q, "redirect_uri", w->redirect_uri, sizeof w->redirect_uri) ||
              field_get(q, "nonce", w->nonce, sizeof w->nonce) ||
              field_get(q, "username", w->username, sizeof w->username) ||
              field_get(q, "invite", w->invite, sizeof w->invite) ||
              field_get(q, "password", pass, sizeof pass) ||
              field_get(q, "confirm", confirm, sizeof confirm) ||
              field_get(q, "current", current, sizeof current) ||
              field_get(q, "name", w->name, sizeof w->name);
    char set[4] = "";
    if (!post && kind == OCD_PAGE_SIGNIN && field_get(q, "set", set, sizeof set) == 0 && strcmp(set, "1") == 0)
        w->done = 1;   /* just back from setting a new password */
    /* A sign-in or sign-up sends its token to the client that asked, over
     * loopback, bound to its challenge -- anything else is not our link. */
    char page_host[260] = "";
    if (req->host && req->host_len && req->host_len < sizeof page_host) {
        memcpy(page_host, req->host, req->host_len); page_host[req->host_len] = '\0';
    }
    if (!bad && kind != OCD_PAGE_PASSWORD &&
        (!(is_loopback_redirect(w->redirect_uri, strlen(w->redirect_uri)) ||
           ocd_webapp_is_redirect(w->redirect_uri, strlen(w->redirect_uri), page_host)) ||
         !is_challenge(w->nonce, strlen(w->nonce)))) bad = 1;
    if (bad) {
        const char *b = ocd_page_invalid(&len);
        web_reply(c, 400, b, len, NULL, NULL);
        ocx_e2e_wipe(pass, sizeof pass); ocx_e2e_wipe(confirm, sizeof confirm); ocx_e2e_wipe(current, sizeof current);
        free(w);
        return -1;
    }
    /* A sign-in link carrying an invitation opens the sign-up form. */
    if (!post && kind == OCD_PAGE_SIGNIN && w->invite[0]) kind = w->kind = OCD_PAGE_SIGNUP;
    /* A demo's own invite opens its one-field sign-up (AUTH.md §8.12). */
    if (kind == OCD_PAGE_SIGNUP && ocd_config_get()->mode == OCD_MODE_DEMO && is_compact_jws(w->invite)) {
        w->demo = 1;
        demo_page_facts(dbw, w->terms, sizeof w->terms, &w->left_min);
    }
    const char *wsname = ocd_config_get()->workspace_name;
    ocd_page pg = { .kind = kind, .redirect_uri = w->redirect_uri, .nonce = w->nonce,
                   .username = w->username, .invite = w->invite, .done = w->done,
                   .workspace = wsname, .demo = w->demo, .name = w->name, .terms_url = w->terms,
                   .demo_left_min = w->left_min };
    if (!post) { web_page(c, 200, &pg); free(w); return -1; }

    int rc = -1;
    ocd_job *j = NULL;
    char norm[OCD_PW_NORM_MAX];
    /* A demo's sign-up takes central's signed invitation and nothing else: one
     * that is not one is refused as such, not asked for a password the demo's
     * page has no field for. */
    if (kind == OCD_PAGE_SIGNUP && !w->demo && ocd_config_get()->mode == OCD_MODE_DEMO) {
        pg.err = OCD_PERR_INVITE_INVALID; goto show;
    }
    if ((kind == OCD_PAGE_SIGNUP && !w->demo) || kind == OCD_PAGE_PASSWORD) {
        const char *np = pass;
        if (strcmp(np, confirm) != 0) { pg.err = OCD_PERR_PW_MISMATCH; goto show; }
        if (!np[0]) { pg.err = OCD_PERR_PW_EMPTY; goto show; }
        /* What a new password must be (pwpolicy.h); what is hashed is its
         * normalized form. */
        ocd_pw_verdict pv = ocd_pw_check(np, w->username, wsname, norm, sizeof norm);
        if (pv != OCD_PW_OK) { pg.err = ocd_page_err_pw(pv); goto show; }
        if (strlen(norm) >= sizeof pass) { pg.err = OCD_PERR_PW_LONG; goto show; }
        memcpy(pass, norm, strlen(norm) + 1);
    }
    /* A password presented to sign in is normalized the same way; one that
     * cannot be simply fails to match. */
    if (kind == OCD_PAGE_SIGNIN && ocd_pw_normalize(pass, norm, sizeof norm) == 0 && strlen(norm) < sizeof pass)
        memcpy(pass, norm, strlen(norm) + 1);
    if (kind == OCD_PAGE_PASSWORD && ocd_pw_normalize(current, norm, sizeof norm) == 0 && strlen(norm) < sizeof current)
        memcpy(current, norm, strlen(norm) + 1);
    ocx_e2e_wipe(norm, sizeof norm);
    if (kind == OCD_PAGE_SIGNUP) {
        uint8_t raw[OCW_INVITE_TOKEN_LEN];
        /* A demo workspace also takes central's signed invite
         * (AUTH.md §8.12): three base64url segments, which the writer checks. */
        int demo = 0;
        if (ocd_nl_hex_decode(w->invite, strlen(w->invite), raw, sizeof raw) != (int)sizeof raw) {
            demo = ocd_config_get()->mode == OCD_MODE_DEMO && is_compact_jws(w->invite);
            if (!demo) { pg.err = OCD_PERR_INVITE_INVALID; goto show; }
        }
        if (w->demo) {
            /* The visitor gives a name and nothing else: the username is made
             * from it, and the password is a secret nobody is shown, so the
             * account is signed into once, here, and never by a password. */
            ocd_page_err ne = demo_name_check(w->name);
            if (ne != OCD_PERR_NONE) { pg.err = ne; goto show; }
            uint8_t secret[32];
            if (demo_username(w->name, w->username, sizeof w->username) != 0 ||
                ocd_rand_bytes(secret, sizeof secret) != 0) goto fail;
            ocd_base64url_encode(secret, sizeof secret, pass);
            ocx_e2e_wipe(secret, sizeof secret);
        }
        j = ocd_job_new(OCD_JOB_REDEEM, c->conn_id);
        if (!j || ocd_job_set_register(j, w->username, pass, 0, 0) != 0 ||
            (w->demo && ocd_job_set_display(j, w->name) != 0) ||
            (demo ? ocd_job_set_token(j, w->invite, strlen(w->invite)) : ocd_job_set_token(j, raw, sizeof raw)) != 0)
            goto fail;
        j->demo_invite = (uint8_t)demo;
        j->web = OCD_WEB_SIGNUP;
    } else {
        const char *pw = kind == OCD_PAGE_PASSWORD ? current : pass;
        uint8_t cbuf[1200]; ocw_wbuf cw; ocw_wbuf_init(&cw, cbuf, sizeof cbuf);
        if (ocw_encode_local_credential(&cw, ocw_slice_str(w->username), ocw_slice_str(pw)) != OCW_OK) {
            pg.err = OCD_PERR_CRED_TOO_LONG; goto show;
        }
        j = ocd_job_new(OCD_JOB_AUTH, c->conn_id);
        if (!j || ocd_job_set_token(j, cbuf, cw.len) != 0) { ocx_e2e_wipe(cbuf, sizeof cbuf); goto fail; }
        ocx_e2e_wipe(cbuf, sizeof cbuf);
        j->method = OCW_AUTH_LOCAL;
        j->web = kind == OCD_PAGE_PASSWORD ? OCD_WEB_PASSWORD : OCD_WEB_SIGNIN;
        snprintf(j->wa_rp, sizeof j->wa_rp, "%s", g_req_rp);   /* its passkeys, if any here */
        if (kind == OCD_PAGE_PASSWORD && !(j->pf_new_pw = strdup(pass))) goto fail;
    }
    memcpy(j->source, c->source, sizeof j->source);
    memcpy(j->device, c->device, sizeof j->device);
    snprintf(j->web_nonce, sizeof j->web_nonce, "%s", w->nonce);
    ocd_dbwriter_submit(dbw, j);
    j = NULL;
    snprintf(w->rp, sizeof w->rp, "%s", g_req_rp);
    snprintf(w->origin, sizeof w->origin, "%s", g_req_origin);
    c->web = w; w = NULL;
    c->http_pending = 1;
    rc = 0;
    goto out;
show:
    web_page(c, 200, &pg);
    goto out;
fail:
    if (j) ocd_job_free(j);
    ocd_nl_http_reply(c, 500, "text/plain", "error\n", 6);
out:
    ocx_e2e_wipe(pass, sizeof pass); ocx_e2e_wipe(confirm, sizeof confirm); ocx_e2e_wipe(current, sizeof current);
    free(w);
    return rc;
}

/* The /device page (AUTH.md §8.11). Without a code, a form asks for one; with
 * one, who is asking and from where, and the credentials to approve with -- or
 * a refusal. A lookup of a code that is not pending counts against the source,
 * so the codes cannot be walked. Returns 0 to keep, -1 to close. */
static int on_device_page(conn *c, int post, const char *q, ocd_dbwriter *dbw) {
    char typed[64] = "", user[128] = "", pass[512] = "", action[16] = "";
    ocd_page pg = { .kind = OCD_PAGE_DEVICE, .redirect_uri = "", .nonce = "", .username = user,
                   .invite = "", .user_code = "" };
    if (field_get(q, "code", typed, sizeof typed) || field_get(q, "username", user, sizeof user) ||
        field_get(q, "password", pass, sizeof pass) || field_get(q, "action", action, sizeof action)) {
        size_t len; const char *b = ocd_page_invalid(&len);
        web_reply(c, 400, b, len, NULL, NULL);
        return -1;
    }
    int rc = -1;
    if (!typed[0]) { web_page(c, 200, &pg); goto out; }
    char key[OCD_SRC_LEN];
    ocd_source_key(c->source, key, sizeof key);
    uint64_t now = ocd_nl_now_ms();
    if (ocd_nl_device_rl && ocd_ratelimit_blocked(ocd_nl_device_rl, key, now)) {
        pg.err = OCD_PERR_DEVICE_LIMITED;
        web_page(c, 429, &pg);
        goto out;
    }
    ocd_dev_info info;
    if (!ocd_nl_devcodes || !ocd_devcodes_find(ocd_nl_devcodes, typed, now, &info)) {
        if (ocd_nl_device_rl) ocd_ratelimit_record(ocd_nl_device_rl, key, now);
        pg.err = OCD_PERR_DEVICE_UNKNOWN;
        web_page(c, 200, &pg);
        goto out;
    }
    pg.user_code = info.user_code;
    pg.from = info.addr;
    pg.minutes_ago = (unsigned)((now - info.created_ms) / 60000u);
    if (!post) { web_page(c, 200, &pg); goto out; }
    if (strcmp(action, "deny") == 0) {
        ocd_devcodes_deny(ocd_nl_devcodes, info.user_code, now);
        pg.denied = 1;
        web_page(c, 200, &pg);
        goto out;
    }
    /* Approve: the sign-in the other pages make (AUTH.md §8.10), its token bound
     * to the terminal's challenge rather than a callback's. */
    uint8_t cbuf[1200]; ocw_wbuf cw; ocw_wbuf_init(&cw, cbuf, sizeof cbuf);
    {   /* normalized as every sign-in is (pwpolicy.h) */
        char norm[OCD_PW_NORM_MAX];
        if (ocd_pw_normalize(pass, norm, sizeof norm) == 0 && strlen(norm) < sizeof pass) memcpy(pass, norm, strlen(norm) + 1);
        ocx_e2e_wipe(norm, sizeof norm);
    }
    if (ocw_encode_local_credential(&cw, ocw_slice_str(user), ocw_slice_str(pass)) != OCW_OK) {
        pg.err = OCD_PERR_CRED_TOO_LONG;
        web_page(c, 200, &pg);
        goto out;
    }
    web_req *w = calloc(1, sizeof *w);
    ocd_job *j = w ? ocd_job_new(OCD_JOB_AUTH, c->conn_id) : NULL;
    if (!j || ocd_job_set_token(j, cbuf, cw.len) != 0) {
        ocx_e2e_wipe(cbuf, sizeof cbuf);
        if (j) ocd_job_free(j);
        free(w);
        ocd_nl_http_reply(c, 500, "text/plain", "error\n", 6);
        goto out;
    }
    ocx_e2e_wipe(cbuf, sizeof cbuf);
    j->method = OCW_AUTH_LOCAL;
    j->web = OCD_WEB_SIGNIN;
    snprintf(j->wa_rp, sizeof j->wa_rp, "%s", g_req_rp);
    memcpy(j->source, c->source, sizeof j->source);
    memcpy(j->device, c->device, sizeof j->device);
    snprintf(j->web_nonce, sizeof j->web_nonce, "%s", info.challenge);
    w->kind = OCD_PAGE_DEVICE;
    snprintf(w->nonce, sizeof w->nonce, "%s", info.challenge);   /* a second step binds to it */
    snprintf(w->username, sizeof w->username, "%s", user);
    snprintf(w->user_code, sizeof w->user_code, "%s", info.user_code);
    ocd_dbwriter_submit(dbw, j);
    c->web = w;
    c->http_pending = 1;
    rc = 0;
out:
    ocx_e2e_wipe(pass, sizeof pass);
    return rc;
}

/* The code for a second step (AUTH.md §8.6), against the ticket its password
 * page earned: the writer checks it and finishes what that page began. An
 * unknown or spent ticket is a link that is no longer good. Returns 0 to keep,
 * -1 to close. */
static int on_step_page(conn *c, const char *q, ocd_dbwriter *dbw) {
    char ticket[OCD_STEP_TICKET_LEN + 8] = "", code[64] = "";
    static __thread char cred[400], cd[2800], ad[1400], sig[800];
    ocd_step_ticket t;
    size_t len;
    if (field_get(q, "ticket", ticket, sizeof ticket) || field_get(q, "code", code, sizeof code) ||
        field_get(q, "pk_cred", cred, sizeof cred) || field_get(q, "pk_cd", cd, sizeof cd) ||
        field_get(q, "pk_ad", ad, sizeof ad) || field_get(q, "pk_sig", sig, sizeof sig) ||
        !ocd_nl_websteps || !ocd_websteps_get(ocd_nl_websteps, ticket, ocd_nl_now_ms(), &t)) {
        const char *b = ocd_page_invalid(&len);
        web_reply(c, 400, b, len, NULL, NULL);
        return -1;
    }
    web_req *w = calloc(1, sizeof *w);
    ocd_job *j = w ? ocd_job_new(OCD_JOB_AUTH_STEP, c->conn_id) : NULL;
    if (!j || ocd_job_set_token(j, code, strlen(code)) != 0) {
        if (j) ocd_job_free(j);
        free(w);
        ocx_e2e_wipe(&t, sizeof t);
        ocd_nl_http_reply(c, 500, "text/plain", "error\n", 6);
        return -1;
    }
    j->user_id = t.uid;
    j->auth_version = t.version;
    j->web = t.page == OCD_PAGE_PASSWORD ? OCD_WEB_PASSWORD : OCD_WEB_SIGNIN;
    if (cd[0] && t.challenge[0]) {
        /* A passkey's answer, checked against the ceremony the ticket holds. */
        snprintf(j->wa_rp, sizeof j->wa_rp, "%s", t.rp);
        snprintf(j->wa_origin, sizeof j->wa_origin, "%s", t.origin);
        snprintf(j->wa_challenge, sizeof j->wa_challenge, "%s", t.challenge);
        if (!(j->wa_cred = strdup(cred)) || !(j->wa_cd = strdup(cd)) || !(j->wa_ad = strdup(ad)) ||
            !(j->wa_sig = strdup(sig))) {
            ocd_job_free(j); free(w); ocx_e2e_wipe(&t, sizeof t);
            ocd_nl_http_reply(c, 500, "text/plain", "error\n", 6);
            return -1;
        }
    }
    snprintf(j->web_nonce, sizeof j->web_nonce, "%s", t.nonce);
    if (t.pw) {
        j->pw_derived = 1;
        j->pw_mem = t.pw_mem;
        memcpy(j->pw_salt, t.pw_salt, sizeof j->pw_salt);
        memcpy(j->pw_hash, t.pw_hash, sizeof j->pw_hash);
    }
    memcpy(j->source, c->source, sizeof j->source);
    memcpy(j->device, c->device, sizeof j->device);
    w->kind = (ocd_page_kind)t.page;
    snprintf(w->redirect_uri, sizeof w->redirect_uri, "%s", t.redirect_uri);
    snprintf(w->nonce, sizeof w->nonce, "%s", t.nonce);
    snprintf(w->user_code, sizeof w->user_code, "%s", t.user_code);
    snprintf(w->rp, sizeof w->rp, "%s", t.rp);
    snprintf(w->origin, sizeof w->origin, "%s", t.origin);
    memcpy(w->step, ticket, OCD_STEP_TICKET_LEN);   /* found, so exactly this long */
    w->step[OCD_STEP_TICKET_LEN] = '\0';
    ocx_e2e_wipe(&t, sizeof t);
    ocd_dbwriter_submit(dbw, j);
    c->web = w;
    c->http_pending = 1;
    return 0;
}

/* The second step's own page (AUTH.md §8.6): a password first, as on every
 * page; then, against the ticket that earned, the first code of a new secret
 * or a code to turn it off. Closed when the workspace asks for no second step.
 * Returns 0 to keep, -1 to close. */
static int on_security_page(conn *c, int post, const char *q, ocd_dbwriter *dbw) {
    char user[128] = "", pass[512] = "", ticket[OCD_STEP_TICKET_LEN + 8] = "", code[64] = "", action[16] = "";
    static __thread char pk_cd[2800], pk_att[5600];
    ocd_page pg = { .kind = OCD_PAGE_SECURITY, .redirect_uri = "", .nonce = "", .username = user,
                   .invite = "", .user_code = "", .sec = OCD_SEC_SIGNIN };
    size_t len;
    int rc = -1;
    if (ocd_dbwriter_local_mfa(dbw) == OCD_MFA_OFF) {
        const char *b = ocd_page_unavailable(&len);
        web_reply(c, 404, b, len, NULL, NULL);
        return -1;
    }
    if (field_get(q, "username", user, sizeof user) || field_get(q, "password", pass, sizeof pass) ||
        field_get(q, "ticket", ticket, sizeof ticket) || field_get(q, "code", code, sizeof code) ||
        field_get(q, "action", action, sizeof action) || field_get(q, "pk_cd", pk_cd, sizeof pk_cd) ||
        field_get(q, "pk_att", pk_att, sizeof pk_att)) {
        const char *b = ocd_page_invalid(&len);
        web_reply(c, 400, b, len, NULL, NULL);
        goto out;
    }
    if (!post) { web_page(c, 200, &pg); goto out; }
    web_req *w = calloc(1, sizeof *w);
    ocd_job *j = NULL;
    if (!w) goto fail;
    w->kind = OCD_PAGE_SECURITY;
    snprintf(w->username, sizeof w->username, "%s", user);
    int add = strcmp(action, "passkey_add") == 0;
    if (strcmp(action, "confirm") == 0 || strcmp(action, "remove") == 0 || strcmp(action, "passkey") == 0 || add) {
        ocd_step_ticket t;
        /* Adding a passkey needs the ticket a code earned, and a ceremony. */
        if (!ocd_nl_websteps || !ocd_websteps_get(ocd_nl_websteps, ticket, ocd_nl_now_ms(), &t) || t.page != OCD_PAGE_SECURITY ||
            (add && (t.stage != 1 || !t.challenge[0] || !pk_cd[0] || !pk_att[0])) ||
            (strcmp(action, "passkey") == 0 && !t.rp[0])) {
            free(w);
            const char *b = ocd_page_invalid(&len);
            web_reply(c, 400, b, len, NULL, NULL);
            goto out;
        }
        j = ocd_job_new(OCD_JOB_SECURITY, c->conn_id);
        if (!j || ocd_job_set_token(j, code, strlen(code)) != 0) goto fail;
        j->user_id = t.uid;
        j->auth_version = t.version;
        j->scope = action[0] == 'c' ? OCD_SEC_CONFIRM_TOTP : action[0] == 'r' ? OCD_SEC_TURN_OFF :
                   add ? OCD_SEC_PASSKEY_ADD : OCD_SEC_PASSKEY_ASK;
        snprintf(j->wa_rp, sizeof j->wa_rp, "%s", t.rp);
        if (add) {
            snprintf(j->wa_origin, sizeof j->wa_origin, "%s", t.origin);
            snprintf(j->wa_challenge, sizeof j->wa_challenge, "%s", t.challenge);
            if (!(j->wa_cd = strdup(pk_cd)) || !(j->wa_att = strdup(pk_att))) goto fail;
        }
        memcpy(w->step, ticket, OCD_STEP_TICKET_LEN);
        w->step[OCD_STEP_TICKET_LEN] = '\0';
        w->redirect_uri[0] = add ? 'a' : action[0];   /* which screen a wrong code returns to */
        snprintf(w->rp, sizeof w->rp, "%s", t.rp);
        snprintf(w->origin, sizeof w->origin, "%s", t.origin);
        snprintf(w->username, sizeof w->username, "%s", t.user);
        ocx_e2e_wipe(&t, sizeof t);
    } else {
        uint8_t cbuf[1200]; ocw_wbuf cw; ocw_wbuf_init(&cw, cbuf, sizeof cbuf);
        if (ocw_encode_local_credential(&cw, ocw_slice_str(user), ocw_slice_str(pass)) != OCW_OK) {
            free(w);
            pg.err = OCD_PERR_CRED_TOO_LONG;
            web_page(c, 200, &pg);
            goto out;
        }
        j = ocd_job_new(OCD_JOB_AUTH, c->conn_id);
        if (!j || ocd_job_set_token(j, cbuf, cw.len) != 0) { ocx_e2e_wipe(cbuf, sizeof cbuf); goto fail; }
        ocx_e2e_wipe(cbuf, sizeof cbuf);
        j->method = OCW_AUTH_LOCAL;
        j->web = OCD_WEB_SECURITY;
    }
    memcpy(j->source, c->source, sizeof j->source);
    memcpy(j->device, c->device, sizeof j->device);
    ocd_dbwriter_submit(dbw, j);
    c->web = w;
    c->http_pending = 1;
    rc = 0;
    goto out;
fail:
    if (j) ocd_job_free(j);
    free(w);
    ocd_nl_http_reply(c, 500, "text/plain", "error\n", 6);
out:
    ocx_e2e_wipe(pass, sizeof pass);
    return rc;
}

/* The reset page (AUTH.md §2): the link's token, and a new password twice.
 * Returns 0 to keep, -1 to close. */
static int on_reset_page(conn *c, int post, const char *q, ocd_dbwriter *dbw) {
    char t[80] = "", pass[512] = "", confirm[512] = "", redirect[512] = "", nonce[48] = "";
    ocd_page pg = { .kind = OCD_PAGE_RESET, .redirect_uri = redirect, .nonce = nonce, .username = "",
                   .invite = "", .user_code = "", .reset = t };
    size_t len;
    int rc = -1;
    /* Opened by the member's own client, the page carries that client's sign-in
     * and goes on to it once the password is set; opened from a link, it does
     * not. Either way, a redirect must be a sign-in's. */
    if (field_get(q, "t", t, sizeof t) || field_get(q, "password", pass, sizeof pass) ||
        field_get(q, "confirm", confirm, sizeof confirm) || strlen(t) != 64 ||
        field_get(q, "redirect_uri", redirect, sizeof redirect) || field_get(q, "nonce", nonce, sizeof nonce) ||
        ((redirect[0] || nonce[0]) && (!(is_loopback_redirect(redirect, strlen(redirect)) ||
                                         ocd_webapp_is_redirect(redirect, strlen(redirect), g_req_host)) ||
                                       !is_challenge(nonce, strlen(nonce))))) {
        const char *b = ocd_page_invalid(&len);
        web_reply(c, 400, b, len, NULL, NULL);
        goto out;
    }
    if (!post) { web_page(c, 200, &pg); goto out; }
    if (strcmp(pass, confirm) != 0) { pg.err = OCD_PERR_PW_MISMATCH; web_page(c, 200, &pg); goto out; }
    if (!pass[0]) { pg.err = OCD_PERR_PW_EMPTY; web_page(c, 200, &pg); goto out; }
    {
        char norm[OCD_PW_NORM_MAX];
        ocd_pw_verdict pv = ocd_pw_check(pass, NULL, ocd_config_get()->workspace_name, norm, sizeof norm);
        int ok = pv == OCD_PW_OK && strlen(norm) < sizeof pass;
        if (ok) memcpy(pass, norm, strlen(norm) + 1);
        ocx_e2e_wipe(norm, sizeof norm);
        if (!ok) { pg.err = pv != OCD_PW_OK ? ocd_page_err_pw(pv) : OCD_PERR_PW_LONG; web_page(c, 200, &pg); goto out; }
    }
    web_req *w = calloc(1, sizeof *w);
    ocd_job *j = w ? ocd_job_new(OCD_JOB_RESET_REDEEM, c->conn_id) : NULL;
    if (!j || ocd_job_set_token(j, t, strlen(t)) != 0 || !(j->pf_new_pw = strdup(pass))) {
        if (j) ocd_job_free(j);
        free(w);
        ocd_nl_http_reply(c, 500, "text/plain", "error\n", 6);
        goto out;
    }
    memcpy(j->source, c->source, sizeof j->source);
    memcpy(j->device, c->device, sizeof j->device);
    w->kind = OCD_PAGE_RESET;
    snprintf(w->invite, sizeof w->invite, "%s", t);   /* the token, for the form again */
    snprintf(w->redirect_uri, sizeof w->redirect_uri, "%s", redirect);
    snprintf(w->nonce, sizeof w->nonce, "%s", nonce);
    ocd_dbwriter_submit(dbw, j);
    c->web = w;
    c->http_pending = 1;
    rc = 0;
out:
    ocx_e2e_wipe(pass, sizeof pass); ocx_e2e_wipe(confirm, sizeof confirm);
    return rc;
}

/* The second step's page, answered (AUTH.md §8.6). */
static void security_result(conn *c, web_req *w, const ocd_dbres *r) {
    ocd_page pg = { .kind = OCD_PAGE_SECURITY, .redirect_uri = "", .nonce = "", .username = w->username,
                   .invite = "", .user_code = "", .ticket = w->step };
    if (r->type == OCD_RES_WEB_SECURITY) {
        /* Past the password: a ticket for the code that comes next. */
        ocd_step_ticket t;
        memset(&t, 0, sizeof t);
        t.page = OCD_PAGE_SECURITY;
        t.uid = r->user_id;
        t.version = r->step_version;
        snprintf(t.rp, sizeof t.rp, "%s", w->rp);           /* passkeys only on a trusted name */
        snprintf(t.origin, sizeof t.origin, "%s", w->origin);
        snprintf(t.user, sizeof t.user, "%s", w->username);
        char key[OCD_SRC_LEN];
        ocd_source_key(c->source, key, sizeof key);
        int put = ocd_nl_websteps ? ocd_websteps_put(ocd_nl_websteps, key, &t, ocd_nl_now_ms(), w->step) : -1;
        if (put != 0) {
            pg.err = OCD_PERR_STEPS_BUSY;
            web_page(c, 429, &pg);
            return;
        }
        char uri[400] = "";
        if (r->step_pw) { pg.sec = OCD_SEC_ON; pg.pk_rp = w->rp; }
        else {
            /* otpauth's label is "issuer:account"; the name is the username, whose
             * characters a URI path takes as they are but for these. */
            char esc_user[256] = "";
            size_t o = 0;
            for (const char *u = w->username; *u && o + 4 < sizeof esc_user; u++) {
                unsigned char ch = (unsigned char)*u;
                if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                    ch == '-' || ch == '.' || ch == '_') esc_user[o++] = (char)ch;
                else o += (size_t)snprintf(esc_user + o, 4, "%%%02X", ch);
            }
            esc_user[o] = '\0';
            snprintf(uri, sizeof uri, "otpauth://totp/OpenChime:%s?secret=%.*s&issuer=OpenChime",
                     esc_user, (int)r->body_len, r->body ? (const char *)r->body : "");
            pg.sec = OCD_SEC_SETUP;
            pg.secret = r->body ? (const char *)r->body : "";
            pg.otpauth = uri;
        }
        web_page(c, 200, &pg);
        ocx_e2e_wipe(uri, sizeof uri);
        return;
    }
    if (r->type == OCD_RES_WEB_OK && r->step_pw == OCD_SEC_PASSKEY_ASK) {
        /* The code was right: a new ticket, allowed to add a passkey, and the
         * ceremony for it. The person's handle is their id; it names nobody. */
        ocd_step_ticket t, old;
        int had = ocd_nl_websteps && ocd_websteps_get(ocd_nl_websteps, w->step, ocd_nl_now_ms(), &old);
        if (ocd_nl_websteps) ocd_websteps_drop(ocd_nl_websteps, w->step);
        memset(&t, 0, sizeof t);
        if (had) t = old;
        t.stage = 1;
        char key[OCD_SRC_LEN], handle[24];
        ocd_source_key(c->source, key, sizeof key);
        uint8_t hb[8];
        for (int i = 0; i < 8; i++) hb[i] = (uint8_t)(r->user_id >> (56 - 8 * i));
        ocd_base64url_encode(hb, sizeof hb, handle);
        if (r->pk_creds && strlen(r->pk_creds) < sizeof t.creds) snprintf(t.creds, sizeof t.creds, "%s", r->pk_creds);
        if (!had || pk_challenge(t.challenge) != 0 || ocd_websteps_put(ocd_nl_websteps, key, &t, ocd_nl_now_ms(), w->step) != 0) {
            size_t len; const char *b = ocd_page_invalid(&len); web_reply(c, 400, b, len, NULL, NULL);
            ocx_e2e_wipe(&t, sizeof t); ocx_e2e_wipe(&old, sizeof old);
            return;
        }
        pg.sec = OCD_SEC_PASSKEY;
        pg.ticket = w->step;
        pg.pk_mode = 2;
        pg.pk_challenge = t.challenge;
        pg.pk_rp = t.rp;
        pg.pk_creds = t.creds;
        pg.pk_user = handle;
        pg.pk_name = t.user[0] ? t.user : "OpenChime";
        web_page(c, 200, &pg);
        ocx_e2e_wipe(&t, sizeof t); ocx_e2e_wipe(&old, sizeof old);
        return;
    }
    if (r->type == OCD_RES_WEB_OK) {
        if (ocd_nl_websteps) ocd_websteps_drop(ocd_nl_websteps, w->step);
        if (r->step_pw == OCD_SEC_PASSKEY_ADD) { pg.sec = OCD_SEC_PASSKEY_DONE; web_page(c, 200, &pg); return; }
        pg.sec = r->body && r->body_len ? OCD_SEC_CODES : OCD_SEC_OFF;
        pg.codes = r->body ? (const char *)r->body : "";
        web_page(c, 200, &pg);
        return;
    }
    if (!w->step[0]) {
        /* The password, refused. */
        int status = r->err_code == OCW_ERR_AUTH_RATE_LIMITED ? 429 : r->err_code == OCW_ERR_INTERNAL ? 500 : 200;
        pg.err = status == 429 ? OCD_PERR_RATE_LIMITED :
                     status == 500 ? OCD_PERR_INTERNAL :
                                     OCD_PERR_BAD_CREDENTIALS;
        web_page(c, status, &pg);
        return;
    }
    int status = 200, left = 1;
    pg.err = OCD_PERR_CODE_WRONG;
    if (r->err_code == OCW_ERR_AUTH_RATE_LIMITED) { status = 429; pg.err = OCD_PERR_CODE_LIMITED; }
    else if (r->err_code == OCW_ERR_INTERNAL) { status = 500; pg.err = OCD_PERR_INTERNAL; }
    else left = ocd_nl_websteps ? ocd_websteps_fail(ocd_nl_websteps, w->step, ocd_nl_now_ms()) : 0;
    if (left <= 0) { size_t len; const char *b = ocd_page_invalid(&len); web_reply(c, 400, b, len, NULL, NULL); return; }
    if (w->redirect_uri[0] == 'a') {
        /* The passkey was not taken: the ticket is spent; start again from the code. */
        if (ocd_nl_websteps) ocd_websteps_drop(ocd_nl_websteps, w->step);
        size_t len; const char *b = ocd_page_invalid(&len); web_reply(c, 400, b, len, NULL, NULL);
        return;
    }
    pg.sec = w->redirect_uri[0] == 'c' ? OCD_SEC_CONFIRM : OCD_SEC_ON;
    if (pg.sec == OCD_SEC_ON) pg.pk_rp = w->rp;
    web_page(c, status, &pg);
}

/* The step page for `w`'s ticket, posting back to `action`, saying why (`err`). */
static void step_page(conn *c, int status, const web_req *w, const char *action, ocd_page_err err) {
    ocd_page pg = { .kind = OCD_PAGE_STEP, .redirect_uri = w->redirect_uri, .nonce = "", .username = "",
                   .invite = "", .err = err, .user_code = "", .ticket = w->step, .action = action };
    /* A passkey too, where the ticket was earned on a trusted name and the
     * account has one there (AUTH.md §8.6). */
    ocd_step_ticket t;
    if (ocd_nl_websteps && ocd_websteps_get(ocd_nl_websteps, w->step, ocd_nl_now_ms(), &t) && t.challenge[0] && t.creds[0]) {
        pg.pk_mode = 1;
        pg.pk_challenge = t.challenge;
        pg.pk_rp = t.rp;
        pg.pk_creds = t.creds;
        web_page(c, status, &pg);
        ocx_e2e_wipe(&t, sizeof t);
        return;
    }
    web_page(c, status, &pg);
}

/* A passkey ceremony's challenge: 32 random bytes, base64url. 0 or -1. */
static int pk_challenge(char out[48]) {
    uint8_t raw[32];
    char enc[48];
    if (ocd_rand_bytes(raw, sizeof raw) != 0) return -1;
    size_t n = ocd_base64url_encode(raw, sizeof raw, enc);
    if (n == 0 || n >= 48) return -1;
    memcpy(out, enc, n + 1);
    return 0;
}

/* A page's check came back: a sign-in or sign-up goes on to the client's
 * callback with its token; a password change says so; a refusal shows the form
 * again, saying why, and never which half of a credential was wrong. A right
 * password on an account with a second step shows the step page instead, and
 * the step's own answer comes back here too. */
void ocd_nl_web_result(int ep, conn **conns, const ocd_dbres *r) {
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c || !c->web) return;
    web_req *w = c->web;
    if (w->kind == OCD_PAGE_SECURITY) {
        security_result(c, w, r);
        ocd_nl_flush_out(c);
        ocd_nl_conn_close(ep, conns, c->fd);
        return;
    }
    ocd_page pg = { .kind = w->kind, .redirect_uri = w->redirect_uri, .nonce = w->nonce,
                   .username = w->username, .invite = w->invite, .user_code = w->user_code,
                   .workspace = ocd_config_get()->workspace_name, .demo = w->demo, .name = w->name,
                   .terms_url = w->terms, .demo_left_min = w->left_min };
    if (r->type == OCD_RES_WEB_STEP2) {
        /* What the password proved, kept against a ticket for the step page --
         * which posts from the page it replaces, at that page's depth. */
        ocd_step_ticket t;
        memset(&t, 0, sizeof t);
        t.page = w->kind;
        t.uid = r->user_id;
        t.version = r->step_version;
        snprintf(t.redirect_uri, sizeof t.redirect_uri, "%s", w->redirect_uri);
        snprintf(t.nonce, sizeof t.nonce, "%s", w->nonce);
        snprintf(t.user_code, sizeof t.user_code, "%s", w->user_code);
        if (r->step_pw) {
            t.pw = 1;
            t.pw_mem = r->step_mem;
            memcpy(t.pw_salt, r->step_salt, sizeof t.pw_salt);
            memcpy(t.pw_hash, r->step_hash, sizeof t.pw_hash);
        }
        /* Reached on a trusted name, with passkeys there: one may answer. */
        if (w->rp[0] && r->pk_creds && r->pk_creds[0] && strlen(r->pk_creds) < sizeof t.creds &&
            pk_challenge(t.challenge) == 0) {
            snprintf(t.rp, sizeof t.rp, "%s", w->rp);
            snprintf(t.origin, sizeof t.origin, "%s", w->origin);
            snprintf(t.creds, sizeof t.creds, "%s", r->pk_creds);
        }
        char key[OCD_SRC_LEN];
        ocd_source_key(c->source, key, sizeof key);
        int put = ocd_nl_websteps ? ocd_websteps_put(ocd_nl_websteps, key, &t, ocd_nl_now_ms(), w->step) : -1;
        ocx_e2e_wipe(&t, sizeof t);
        if (put == 0) step_page(c, 200, w, w->kind == OCD_PAGE_PASSWORD ? "../signin/verify" : "signin/verify", OCD_PERR_NONE);
        else { pg.err = OCD_PERR_STEPS_BUSY; web_page(c, 429, &pg); }
        ocd_nl_flush_out(c);
        ocd_nl_conn_close(ep, conns, c->fd);
        return;
    }
    if (w->step[0] && r->type == OCD_RES_WEB_ERR) {
        /* A wrong code: the step again while its ticket has tries left. */
        ocd_page_err msg = OCD_PERR_CODE_WRONG;
        int status = 200, left = 1;
        if (r->err_code == OCW_ERR_AUTH_RATE_LIMITED) { status = 429; msg = OCD_PERR_CODE_LIMITED; }
        else if (r->err_code == OCW_ERR_INTERNAL) { status = 500; msg = OCD_PERR_INTERNAL; }
        else left = ocd_nl_websteps ? ocd_websteps_fail(ocd_nl_websteps, w->step, ocd_nl_now_ms()) : 0;
        if (left > 0) step_page(c, status, w, "verify", msg);
        else { size_t len; const char *b = ocd_page_invalid(&len); web_reply(c, 400, b, len, NULL, NULL); }
        ocd_nl_flush_out(c);
        ocd_nl_conn_close(ep, conns, c->fd);
        return;
    }
    if (w->step[0] && ocd_nl_websteps) ocd_websteps_drop(ocd_nl_websteps, w->step);   /* passed: spent */
    if (w->kind == OCD_PAGE_RESET) {
        pg.reset = w->invite;
        if (r->type == OCD_RES_WEB_OK && w->redirect_uri[0]) {
            /* On to the sign-in it carries, with the new password. */
            char loc[1200];
            size_t o = (size_t)snprintf(loc, sizeof loc, "../signin?redirect_uri=");
            int ok = ocd_nl_pct_append(loc, sizeof loc, &o, w->redirect_uri, strlen(w->redirect_uri)) == 0 &&
                     o + 7 < sizeof loc;
            if (ok) {
                memcpy(loc + o, "&nonce=", 8); o += 7;
                ok = ocd_nl_pct_append(loc, sizeof loc, &o, w->nonce, strlen(w->nonce)) == 0 && o + 6 < sizeof loc;
            }
            if (ok) {
                memcpy(loc + o, "&set=1", 7);
                web_reply(c, 303, "", 0, NULL, loc);
            } else {
                pg.done = 1;
                web_page(c, 200, &pg);
            }
            ocd_nl_flush_out(c);
            ocd_nl_conn_close(ep, conns, c->fd);
            return;
        }
        if (r->type == OCD_RES_WEB_OK) pg.done = 1;
        else if (r->pw_verdict) pg.err = ocd_page_err_pw(r->pw_verdict);   /* the form again, with its token */
        else pg.err = r->err_code == OCW_ERR_AUTH_INVALID_TOKEN
                        ? OCD_PERR_RESET_SPENT
                        : OCD_PERR_INTERNAL;
        web_page(c, r->type == OCD_RES_WEB_OK ? 200 : r->err_code == OCW_ERR_INTERNAL ? 500 : 200, &pg);
        ocd_nl_flush_out(c);
        ocd_nl_conn_close(ep, conns, c->fd);
        return;
    }
    if (r->type == OCD_RES_WEB_OK && w->kind == OCD_PAGE_PASSWORD) {
        pg.done = 1;
        web_page(c, 200, &pg);
    } else if (r->type == OCD_RES_WEB_OK && w->kind == OCD_PAGE_DEVICE) {
        /* The terminal's next poll collects the token -- unless the request went
         * meanwhile (expired, or denied from another tab). */
        char tok[4096];
        snprintf(tok, sizeof tok, "%.*s", (int)r->body_len, r->body ? (const char *)r->body : "");
        if (ocd_devcodes_approve(ocd_nl_devcodes, w->user_code, tok, ocd_nl_now_ms()) == 0) pg.done = 1;
        else { pg.user_code = ""; pg.err = OCD_PERR_DEVICE_EXPIRED; }
        ocx_e2e_wipe(tok, sizeof tok);
        web_page(c, 200, &pg);
    } else if (r->type == OCD_RES_WEB_OK && r->body && r->body_len) {
        char loc[2600];
        int n = snprintf(loc, sizeof loc, "%s%ctoken=%.*s", w->redirect_uri,
                         strchr(w->redirect_uri, '?') ? '&' : '?', (int)r->body_len, (const char *)r->body);
        if (n > 0 && (size_t)n < sizeof loc) web_reply(c, 303, "", 0, w->redirect_uri, loc);
        else ocd_nl_http_reply(c, 500, "text/plain", "error\n", 6);
        ocx_e2e_wipe(loc, sizeof loc);
    } else {
        int status = 200;
        ocd_dev_info info;
        if (w->kind == OCD_PAGE_DEVICE) {
            /* The form again, still saying who is asking -- if they still are. */
            if (ocd_nl_devcodes && ocd_devcodes_find(ocd_nl_devcodes, w->user_code, ocd_nl_now_ms(), &info)) {
                pg.from = info.addr;
                pg.minutes_ago = (unsigned)((ocd_nl_now_ms() - info.created_ms) / 60000u);
            } else {
                pg.user_code = "";
            }
        }
        switch (r->err_code) {
        case OCW_ERR_AUTH_RATE_LIMITED: status = 429; pg.err = OCD_PERR_RATE_LIMITED; break;
        case OCW_ERR_USER_LIMIT:        pg.err = OCD_PERR_WORKSPACE_FULL; break;
        /* A demo visitor's name that is an owner's or an admin's (AUTH.md §8.12). */
        case OCW_ERR_GROUP_HANDLE_TAKEN: pg.err = w->demo ? OCD_PERR_NAME_RESERVED : OCD_PERR_SIGNUP_REFUSED; break;
        case OCW_ERR_SIGNUP_LIMITED:
            status = 429; pg.err = OCD_PERR_SIGNUP_LIMITED; break;
        case OCW_ERR_AUTH_SETUP_REQUIRED:
            pg.err = OCD_PERR_STEP_REQUIRED;
            break;
        case OCW_ERR_INTERNAL:          status = 500; pg.err = OCD_PERR_INTERNAL; break;
        default:
            pg.err = w->kind == OCD_PAGE_SIGNUP   ? OCD_PERR_SIGNUP_REFUSED :
                         w->kind == OCD_PAGE_PASSWORD ? OCD_PERR_BAD_CURRENT :
                                                       OCD_PERR_BAD_CREDENTIALS;
            break;
        }
        web_page(c, status, &pg);
    }
    ocd_nl_flush_out(c);
    ocd_nl_conn_close(ep, conns, c->fd);
}

/* Central's check of the address this workspace reported (AUTH.md §3.6): it
 * posts {"nonce": <base64url of 32 bytes>} and gets back the enrollment key's
 * signature over openchime-address-proof-v1|<aud>|<nonce>. Answered only once
 * the binding is active, and a few times a minute per caller. Returns -1: the
 * answer is queued and the connection closes. */
int ocd_nl_on_address_proof(conn *c, const ocd_http_req *req) {
    const enroll_ident *e = __atomic_load_n(&ocd_nl_enroll, __ATOMIC_ACQUIRE);
    if (!e) { ocd_nl_http_reply(c, 404, "text/plain", "not found\n", 10); return -1; }
    uint64_t now = ocd_nl_now_ms();
    if (ocd_nl_proof_rl && ocd_ratelimit_blocked(ocd_nl_proof_rl, c->source, now)) {
        ocd_nl_http_reply(c, 429, "text/plain", "rate limited\n", 13);
        return -1;
    }
    if (ocd_nl_proof_rl) ocd_ratelimit_record(ocd_nl_proof_rl, c->source, now);

    char nonce[OCD_ADDRESS_NONCE_LEN + 2];
    oct_json d;
    int ok = req->body && req->body_len && oct_json_parse(&d, req->body, req->body_len) == 0;
    if (ok) {
        ok = d.n > 0 && d.t[0].type == JSMN_OBJECT &&
             oct_json_get_str(&d, 0, "nonce", nonce, sizeof nonce) == 0 &&
             ocd_enroll_nonce_ok(nonce, strlen(nonce));
        oct_json_free(&d);
    }
    if (!ok) { ocd_nl_http_reply(c, 400, "text/plain", "bad nonce\n", 10); return -1; }

    char sig[256];
    if (ocd_enroll_sign_address_proof(e->privkey, e->audience, nonce, sig, sizeof sig) != 0) {
        ocd_nl_http_reply(c, 500, "text/plain", "error\n", 6);
        return -1;
    }
    char body[320];
    int n = snprintf(body, sizeof body, "{\"signature\":\"%s\"}", sig);
    if (n <= 0 || (size_t)n >= sizeof body) { ocd_nl_http_reply(c, 500, "text/plain", "error\n", 6); return -1; }
    ocd_nl_http_reply(c, 200, "application/json", body, (size_t)n);
    return -1;
}

void ocd_nl_result_auth_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocd_nl_user_unlink(c);   /* a second sign-in on one connection moves it */
    c->authed = 1;
    if (!c->busy) { c->busy = 1; ocd_activity_begin(OCD_BUSY_SESSIONS); }
    c->user_id = r->user_id;
    ocd_nl_user_link(c);
    c->session_id = r->session_id;   /* REQ-182 */
    c->seen_ms = ocd_nl_now_ms();           /* the sign-in wrote last_seen_ms */
    c->used = 0;
    c->presence = OCW_PRESENCE_ONLINE;
    c->dnd_until_ms = r->snooze_until_ms;   /* REQ-278, already expiry-checked */
    ocd_nl_cache_schedule(conns, r->user_id, r);   /* REQ-136, the other DND half */
    int fd = c->fd;
    uint64_t uid = r->user_id;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    /* Fresh auth carries the session token; a session re-auth omits it
     * (PROTOCOL.md §4.3). */
    ocw_slice tok = r->has_session_token
                 ? (ocw_slice){ r->session_token, OCW_SESSION_TOKEN_LEN }
                 : (ocw_slice){ NULL, 0 };
    ocw_auth_ok m = { r->user_id, r->role, r->session_expiry, tok };
    ocw_encode_auth_ok(&w, OCW_PROTOCOL_VERSION, &m);
    ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
    if (!conns[fd]) return;   /* dropped on the AUTH_OK write */

    /* Workspace facts from static config (deployment mode / user cap / name),
     * so the client can render a branded header instead of a bare host. */
    {
        const ocd_config *cfg = ocd_config_get();
        const enroll_ident *ei = __atomic_load_n(&ocd_nl_enroll, __ATOMIC_ACQUIRE);
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_workspace_info wi = { (uint8_t)cfg->deployment_mode,
                                 (uint32_t)(cfg->max_users > 0 ? cfg->max_users : 0),
                                 ocw_slice_str(cfg->workspace_name ? cfg->workspace_name : ""),
                                 (uint8_t)cfg->call_max,
                                 (uint8_t)(cfg->mode == OCD_MODE_DEMO ? OCW_WS_MODE_DEMO
                                           : cfg->mode == OCD_MODE_DEVELOPMENT ? OCW_WS_MODE_DEVELOPMENT
                                           : OCW_WS_MODE_NORMAL),
                                 cfg->max_video_size,
                                 /* What an email link names this workspace by
                                  * (CLIENT.md, "Links"): its enrollment's audience,
                                  * else the one it was started with (a managed box's). */
                                 ocw_slice_str(ei ? ei->audience
                                              : cfg->oidc.audience ? cfg->oidc.audience : "") };
        ocw_encode_workspace_info(&w, OCW_PROTOCOL_VERSION, &wi);
        ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
        if (!conns[fd]) return;   /* dropped on the WORKSPACE_INFO write */

        /* The workspace's settings, read-only: the configuration rows
         * marked for clients (OCD_CFG_VISIBLE). Set by the control plane or
         * the operator, so they cannot change while this daemon runs. */
        {
            static char keys[OCW_WS_SETTINGS_MAX][64], vals[OCW_WS_SETTINGS_MAX][1024];
            ocw_workspace_settings ws;
            memset(&ws, 0, sizeof ws);
            for (size_t i = 0; i < OCW_WS_SETTINGS_MAX &&
                 ocd_config_visible(i, keys[i], sizeof keys[i], vals[i], sizeof vals[i]); i++) {
                ws.keys[i] = ocw_slice_str(keys[i]);
                ws.values[i] = ocw_slice_str(vals[i]);
                ws.count++;
            }
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            ocw_encode_workspace_settings(&w, OCW_PROTOCOL_VERSION, &ws);
            ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
            if (!conns[fd]) return;
        }

        /* Where the workspace is now, when the deployment says or the daemon
         * took a name from central: a client that dialled a former address,
         * or an IP address, files its workspace under this one. */
        const char *now_at = ocd_nl_workspace_address_now(cfg);
        if (now_at && now_at[0]) {
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            ocw_workspace_address wa = { ocw_slice_str(now_at) };
            ocw_encode_workspace_address(&w, OCW_PROTOCOL_VERSION, &wa);
            ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
            if (!conns[fd]) return;
        }

        /* Which build this is, for the client's About: a person reporting a
         * problem reads both builds off one screen. Signed in only, so an
         * address alone does not learn what to probe for. */
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_server_build sb = { ocw_slice_str(OCW_BUILD_ID) };
        ocw_encode_server_build(&w, OCW_PROTOCOL_VERSION, &sb);
        ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
        if (!conns[fd]) return;
    }

    /* What this daemon offers, by name (REQ-295). Always sent, and sent
     * before the frames that describe each feature, so a client knows what
     * to expect: a name absent means the client shows nothing of it rather
     * than offering something that would fail. "tts" is present exactly when
     * read-aloud is running -- built in, turned on, and its voice data found
     * and verified; "stt" exactly when voice input is, on the same terms. */
    {
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_capabilities caps;
        memset(&caps, 0, sizeof caps);
        if (ocd_nl_tts && ocd_nl_tts_engine) caps.names[caps.count++] = ocw_slice_str(OCW_CAP_TTS);
        /* Offered while they come up, too: a request then waits in the queue. */
        if (ocd_nl_sum_offered()) caps.names[caps.count++] = ocw_slice_str(OCW_CAP_SUMMARIZE);
        if (ocd_nl_stt && ocd_nl_stt_engine) caps.names[caps.count++] = ocw_slice_str(OCW_CAP_STT);
        /* Calls, whenever the relay is up to carry them (REQ-150). */
        if (ocd_nl_relay) {
            caps.names[caps.count++] = ocw_slice_str(OCW_CAP_CALLS);
            caps.names[caps.count++] = ocw_slice_str(OCW_CAP_CALLS_TCP);
        }
        /* Recording calls, where it is offered (CALLS.md §8). */
        if (ocd_nl_recording_offered()) caps.names[caps.count++] = ocw_slice_str(OCW_CAP_CALL_RECORDING);
        caps.names[caps.count++] = ocw_slice_str(OCW_CAP_PDM);
        /* The export of a video message, when built in and turned on (ARCH-135). */
        if (ocd_nl_export) caps.names[caps.count++] = ocw_slice_str(OCW_CAP_H264_EXPORT);
        /* Always: named so a client offers "Create a poll" only to a
         * daemon that can store one (REQ-225). */
        caps.names[caps.count++] = ocw_slice_str(OCW_CAP_POLLS);
        ocw_encode_capabilities(&w, OCW_PROTOCOL_VERSION, &caps);
        ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
        if (!conns[fd]) return;   /* dropped on the CAPABILITIES write */
    }

    /* Which voices read messages aloud (REQ-291/292). Always sent, empty when
     * read-aloud is not offered; whether it is offered is CAPABILITIES' to say. */
    {
        ocw_tts_info ti;
        memset(&ti, 0, sizeof ti);
        ti.model_version = ocw_slice_str("");
        ti.preview = ocw_slice_str("");
        if (ocd_nl_tts && ocd_nl_tts_engine) {
            ti.model_version = ocw_slice_str(ocd_nl_tts_engine->version);
            ti.preview = ocw_slice_str(ocd_nl_tts_engine->preview ? ocd_nl_tts_engine->preview : "");
            int n = ocd_nl_tts_engine->voices;
            if (n > OCW_TTS_VOICE_MAX) n = OCW_TTS_VOICE_MAX;
            for (int i = 0; i < n; i++) {
                const char *id = ocd_nl_tts_engine->voice_id ? ocd_nl_tts_engine->voice_id(i) : NULL;
                const char *lb = ocd_nl_tts_engine->voice_label ? ocd_nl_tts_engine->voice_label(i) : NULL;
                if (!id) break;
                ti.voices[ti.count].id = ocw_slice_str(id);
                ti.voices[ti.count].label = ocw_slice_str(lb ? lb : id);
                /* Every voice of this engine speaks the engine's language;
                 * per-voice is where a multilingual engine would differ. */
                ti.voices[ti.count].lang = ocw_slice_str(ocd_nl_tts_engine->lang ? ocd_nl_tts_engine->lang : "");
                ti.count++;
            }
        }
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_encode_tts_info(&w, OCW_PROTOCOL_VERSION, &ti);
        ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
        if (!conns[fd]) return;   /* dropped on the TTS_INFO write */
    }

    /* The recognizer, its language and the segment cap (REQ-298). Always
     * sent, empty when voice input is not offered -- CAPABILITIES says whether
     * it is. */
    {
        ocw_stt_info si = { ocw_slice_str(""), ocw_slice_str(""), 0 };
        if (ocd_nl_stt && ocd_nl_stt_engine) {
            si.model_version = ocw_slice_str(ocd_nl_stt_engine->version);
            si.lang = ocw_slice_str(ocd_nl_stt_engine->lang ? ocd_nl_stt_engine->lang : "");
            si.max_segment_ms = (uint32_t)OCD_STT_MAX_SECS * 1000u;
        }
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_encode_stt_info(&w, OCW_PROTOCOL_VERSION, &si);
        ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
        if (!conns[fd]) return;   /* dropped on the STT_INFO write */
    }

    /* A pause outlives the session that set it (REQ-278), so the client is
     * told at auth rather than only when it opens its notification
     * settings — otherwise a restart shows "not paused" to somebody who is. */
    {
        uint8_t sbuf[32]; ocw_wbuf sw; ocw_wbuf_init(&sw, sbuf, sizeof sbuf);
        ocw_snooze sn = { r->snooze_until_ms };
        ocw_encode_snooze(&sw, OCW_PROTOCOL_VERSION, &sn);
        ocd_nl_send_bytes(ep, conns, fd, sbuf, sw.len);
        if (!conns[fd]) return;
    }
    /* An owner or admin learns at once what the daemon has failed at
     * (REQ-263); nobody else is sent anything. */
    if (r->alerts_admin) {
        ocw_alerts_summary sm = { r->alerts_unacked, r->alerts_current };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_encode_alerts_summary(&w, OCW_PROTOCOL_VERSION, &sm);
        ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
        if (!conns[fd]) return;
    }
    /* The workspace's own profile fields, which every card and the profile
     * editor show. Always, empty when there are none: a client never has
     * to infer "none" from silence. */
    {
        ocw_profile_field pf[OCW_MAX_PROFILE_FIELDS];
        uint8_t npf = 0;
        for (size_t i = 0; i < r->n_pfd && npf < OCW_MAX_PROFILE_FIELDS; i++, npf++) {
            pf[npf].field_id = r->pfd[i].id;
            pf[npf].kind     = r->pfd[i].kind;
            pf[npf].position = r->pfd[i].position;
            pf[npf].label    = ocw_slice_str(r->pfd[i].label);
            pf[npf].section  = ocw_slice_str(r->pfd[i].section);
        }
        ocw_profile_fields fl = { npf, pf };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_profile_fields(&w, OCW_PROTOCOL_VERSION, &fl) == OCW_OK)
            ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
        if (!conns[fd]) return;
    }
    {   /* The workspace's linkifiers (MARKDOWN.md §4), always, empty when none. */
        size_t ll = ocd_nl_linkifiers_frame(r);
        if (ll) ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, ll);
        if (!conns[fd]) return;
    }
    /* Summaries made while they were away, not yet seen (REQ-310). */
    for (size_t i = 0; i < r->n_sum_notices && conns[fd]; i++) {
        const struct ocd_sum_notice_row *sn = &r->sum_notices[i];
        ocw_summary_ready rd = { sn->id, sn->channel_id, sn->scope, sn->status, sn->start_ms, sn->end_ms,
                                sn->made_at_ms };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_summary_ready(&w, OCW_PROTOCOL_VERSION, &rd) == OCW_OK)
            ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
    }
    if (!conns[fd]) return;

    /* The calls running that this user was asked to, as Calls home lists
     * them (CALLS.md §1): one CALL_STATE each. */
    for (int i = 0; i < MAX_CALLS && conns[fd]; i++) {
        const call_t *cl = &ocd_nl_calls[i];
        if (!cl->call_id || !ocd_nl_call_audience(cl, uid)) continue;
        uint8_t cbuf[1536];
        size_t clen = ocd_nl_call_encode_state(cl, 0, cbuf, sizeof cbuf);
        if (clen) ocd_nl_send_bytes(ep, conns, fd, cbuf, clen);
    }
    if (!conns[fd]) return;

    /* Its private DMs, and the invitations still open to it (PRIVATE-DM.md). */
    ocd_nl_pdm_attach(ep, conns, conns[fd]);
    if (!conns[fd]) return;
    ocd_nl_recap_signed_in(dbw, conns[fd]);   /* its daily recap (REQ-310) */

    /* Presence (REQ-120): send the new client a snapshot of who is currently
     * online/away, then — if this is the user's first connection — announce
     * them online to everyone. */
    LIVE_EACH(li) {
        if (!conns[fd]) return;
        conn *v = ocd_nl_live[li];
        /* Once per user: their first connection in the index speaks for all. */
        if (!v || !v->authed || v->user_id == uid || ocd_nl_user_head(v->user_id) != v) continue;
        uint8_t pbuf[32]; size_t plen = 0;
        ocd_nl_encode_presence(pbuf, sizeof pbuf, &plen, v->user_id, ocd_nl_presence_of(conns, v->user_id),
                        ocd_nl_dnd_of(conns, v->user_id));
        ocd_nl_presence_send(ep, conns[fd], pbuf, plen);
    }
    int others = 0;
    for (conn *o = ocd_nl_user_head(uid); o; o = o->u_next)
        if (o != conns[fd]) { others = 1; break; }
    if (!others) ocd_nl_broadcast_presence(ep, conns, uid, OCW_PRESENCE_ONLINE);
}

void ocd_nl_result_auth_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Fatal, and meant: another try is on a new connection, which the
     * limiters and the unauthenticated timeout see afresh. */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_error e = { r->err_code, 1, { NULL, 0 }, ocw_slice_str("auth failed") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    int fd = c->fd;
    ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
    if (conns[fd] == c) ocd_nl_conn_close(ep, conns, fd);
}

void ocd_nl_result_logout_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    /* The session is revoked; drop the connection (the client re-auths to
     * continue). Any queued output is discarded with the conn. Signing out
     * everywhere drops the user's other connections too (`revoked`). */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (c) ocd_nl_conn_close(ep, conns, c->fd);
}

/* Sessions in use (REQ-181): every connection that has sent a frame since its
 * session's last_seen_ms was written, and not within the interval, goes into one
 * writer job -- so an idle limit measures disuse, and a busy workspace pays one
 * statement per session an hour, not one per message. Checked once a second. */
void ocd_nl_sessions_seen(conn **conns, ocd_dbwriter *dbw) {
    (void)conns;
    static __thread uint64_t last;
    uint64_t now = ocd_nl_now_ms();
    if (now - last < 1000) return;
    last = now;
    uint64_t every = __atomic_load_n(&ocd_nl_seen_ms, __ATOMIC_RELAXED);
    if (!every) every = OCD_SESSION_SEEN_MS;
    uint64_t *ids = NULL;
    uint16_t n = 0, cap = 0;
    for (size_t i = 0; i < ocd_nl_nlive; i++) {
        conn *c = ocd_nl_live[i];
        if (!c || !c->authed || !c->used || !c->session_id) continue;
        /* Within the interval, unless a UTC day has turned since: the first use
         * in a new day is marked at once, so the member counts as active that
         * day (REQ-043's usage figures). */
        if (now - c->seen_ms < every && now / 86400000ull == c->seen_ms / 86400000ull) continue;
        if (n == cap) {
            if (cap == 4096) break;   /* the rest go next second */
            uint16_t nc = cap ? (uint16_t)(cap * 2) : 64;
            uint64_t *g = realloc(ids, (size_t)nc * sizeof *g);
            if (!g) break;
            ids = g; cap = nc;
        }
        ids[n++] = c->session_id;
        c->seen_ms = now;
        c->used = 0;
    }
    if (!n) { free(ids); return; }
    ocd_job *j = ocd_job_new(OCD_JOB_SESSIONS_SEEN, 0);
    if (!j) { free(ids); return; }
    j->grp_uids = ids;
    j->n_grp_uids = n;
    ocd_dbwriter_submit(dbw, j);
}

/* Whether `user` may do one more `k` today; always, outside a demo. */
int ocd_nl_demo_ok(ocd_dl_kind k, uint64_t user) {
    return !ocd_nl_demo_limits || ocd_dl_take(ocd_nl_demo_limits, k, user, ocd_nl_now_ms());
}
