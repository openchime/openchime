/* The event loop (netloop.h): the MCP endpoint and its authorization server
 * (MCP.md, AUTH.md §8.13). */

#include "ocd/netloop.priv.h"
#include "ocd/harness.h"
#include "ocd/dlp.h"

#include <mbedtls/base64.h>

static const char *mcp_action(const mcp_req *m);

__thread ocd_ratelimit *ocd_nl_mcp_fail_rl; /* /mcp, failed sign-ins per source */

__thread ocd_ratelimit *ocd_nl_oa_reg_rl;   /* /oauth/register, registrations per source */

__thread ocd_ratelimit *ocd_nl_oa_begin_rl; /* /oauth/authorize, requests begun per source */

__thread mcp_tok *ocd_nl_mcp_toks;

__thread size_t   ocd_nl_mcp_ntoks;

static pthread_mutex_t g_oa_fetch_mu = PTHREAD_MUTEX_INITIALIZER;

static pthread_cond_t  g_oa_fetch_cv = PTHREAD_COND_INITIALIZER;

static int             g_oa_fetching;

static const char OA_PAGE_HDRS[] =
    "Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; frame-ancestors 'none'; base-uri 'none';"
    " form-action 'none'\r\n"
    "X-Frame-Options: DENY\r\nX-Content-Type-Options: nosniff\r\nCache-Control: no-store\r\nReferrer-Policy: no-referrer\r\n";

static const char OA_JSON_HDRS[] = "Cache-Control: no-store\r\nPragma: no-cache\r\n";

int ocd_nl_frame_create_agent(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    ocd_job *j = NULL;
    if (hdr.msg_type == OCW_MSG_CREATE_AGENT) {
        ocw_create_agent m;
        if (ocw_decode_create_agent(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_AGENT_CREATE, c->conn_id))) return -1;
        j->agent_name = ocd_nl_slice_dup(m.name);
        j->token_name = ocd_nl_slice_dup(m.token_name);
        j->token_scopes = ocd_nl_slice_dup(m.scopes);
    } else if (hdr.msg_type == OCW_MSG_MINT_AGENT_TOKEN) {
        ocw_mint_agent_token m;
        if (ocw_decode_mint_agent_token(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_TOKEN_MINT, c->conn_id))) return -1;
        j->target_user_id = m.agent_id;
        j->token_name = ocd_nl_slice_dup(m.name);
        j->token_scopes = ocd_nl_slice_dup(m.scopes);
    } else if (hdr.msg_type == OCW_MSG_REMOVE_AGENT) {
        ocw_remove_agent m;
        if (ocw_decode_remove_agent(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_AGENT_REMOVE, c->conn_id))) return -1;
        j->target_user_id = m.agent_id;
    } else if (hdr.msg_type == OCW_MSG_LIST_AGENT_TOKENS) {
        ocw_list_agent_tokens m;
        if (ocw_decode_list_agent_tokens(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_TOKEN_LIST, c->conn_id))) return -1;
        j->target_user_id = m.agent_id;
    } else {
        ocw_revoke_agent_token m;
        if (ocw_decode_revoke_agent_token(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_TOKEN_REVOKE, c->conn_id))) return -1;
        j->target_user_id = m.agent_id;
        j->token_id = m.token_id;
    }
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_agent_token(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* A token minted: to the connection that minted it, once. A new
     * agent's roster row goes to everyone. */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (c) {
        char tok[sizeof OCW_PRINCIPAL_TOKEN_PREFIX + 4 * OCW_SESSION_TOKEN_LEN / 3 + 4];
        size_t pl = strlen(OCW_PRINCIPAL_TOKEN_PREFIX);
        memcpy(tok, OCW_PRINCIPAL_TOKEN_PREFIX, pl);
        size_t tl = pl + ocd_base64url_encode(r->session_token, OCW_SESSION_TOKEN_LEN, tok + pl);
        ocw_agent_token at = { r->user_id, r->message_id, { (const uint8_t *)tok, tl },
                              ocw_slice_str(r->tok_scopes ? r->tok_scopes : "") };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_agent_token(&w, OCW_PROTOCOL_VERSION, &at) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
        for (volatile char *z = tok; z < tok + sizeof tok; z++) *z = 0;   /* not left in this frame's stack */
    }
    if (r->n_ulist) {
        size_t len = ocd_nl_encode_user_list(r);
        if (len) ocd_nl_send_to_all_authed(ep, conns, ocd_nl_enc, len);
    }
}

void ocd_nl_result_token_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    size_t n = r->n_ptokens > OCW_AGENT_TOKEN_LIST_MAX ? OCW_AGENT_TOKEN_LIST_MAX : r->n_ptokens;
    ocw_agent_token_entry ents[OCW_AGENT_TOKEN_LIST_MAX];
    for (size_t i = 0; i < n; i++) {
        const ocd_token_row *t = &r->ptokens[i];
        ents[i] = (ocw_agent_token_entry){ t->id, ocw_slice_str(t->name ? t->name : ""),
                                          ocw_slice_str(t->scopes ? t->scopes : ""), t->created_by, t->created_at_ms,
                                          t->last_used_at_ms, ocw_slice_str(t->last_used_from ? t->last_used_from : "") };
    }
    ocw_agent_token_list l = { r->user_id, (uint16_t)n, ents };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_agent_token_list(&w, OCW_PROTOCOL_VERSION, &l) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_agent_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("agent operation refused") };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_oauth_approval(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_connection_request m = { ocw_slice_str(r->oa_code ? r->oa_code : ""), ocw_slice_str(r->oa_name ? r->oa_name : ""),
                                ocw_slice_str(r->oa_redirect ? r->oa_redirect : "") };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_connection_request(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_oauth_decided(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_connection_decided m = { r->oa_approve_echo, ocw_slice_str(r->oa_name ? r->oa_name : "") };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_connection_decided(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_oauth_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    /* As many as fit a frame, newest first. */
    size_t n = r->n_oa_conns > OCW_CONNECTION_LIST_MAX ? OCW_CONNECTION_LIST_MAX : r->n_oa_conns;
    ocw_connection_entry *ents = n ? calloc(n, sizeof *ents) : NULL;
    if (n && !ents) return;
    size_t bytes = 16;
    size_t k = 0;
    for (; k < n; k++) {
        const ocd_conn_row *x = &r->oa_conns[k];
        size_t need = 48 + 4 + strlen(x->user_name ? x->user_name : "") + strlen(x->client_name ? x->client_name : "");
        if (bytes + need > OCW_MAX_FRAME_SIZE - 64) break;
        bytes += need;
        ents[k] = (ocw_connection_entry){ x->id, x->user_id, ocw_slice_str(x->user_name ? x->user_name : ""),
                                         ocw_slice_str(x->client_name ? x->client_name : ""), x->created_ms,
                                         x->last_used_ms, x->expires_ms, x->lifetime_days };
    }
    ocw_connection_list l = { r->oa_approve_echo, (uint16_t)k, ents };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_connection_list(&w, OCW_PROTOCOL_VERSION, &l) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    free(ents);
}

void ocd_nl_result_oauth_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c || !r->err_code) return;
    ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("connection refused") };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

/*
 * POST /mcp, one JSON-RPC request and one JSON answer, as an agent holding a
 * token. The request is read and checked by libs/openchimed/src/ocd/mcp.c; here it is
 * authenticated (OCD_JOB_TOKEN_LOOKUP, never cached), budgeted per token, sent
 * to the writer's readers or its send path as the agent, audited (one row per
 * tool call, OCD_AUDIT_MCP) and answered. Each step's result comes back through
 * ocd_nl_deliver_result_to, which hands it to ocd_nl_mcp_result while the connection carries
 * an mcp_req. */



void ocd_nl_mcp_req_free(mcp_req *m) {
    if (!m) return;
    ocd_mcp_call_free(&m->call);
    for (size_t i = 0; i < m->n_chans; i++) free(m->chans[i].name);
    free(m->chans);
    free(m->via);
    free(m);
}

/* A conversation as the MCP surface names it: "#name", or a DM's "@alice". */
static void mcp_label(const ocd_mcp_chan *ch, char *out, size_t cap) {
    snprintf(out, cap, "%c%s", ch->is_dm ? '@' : '#', ch->name ? ch->name : "");
}

static mcp_tok *mcp_tok_of(uint64_t token_id, uint64_t now) {
    if (!ocd_nl_mcp_toks && !(ocd_nl_mcp_toks = calloc(MCP_TOKENS_MAX, sizeof *ocd_nl_mcp_toks))) return NULL;
    size_t lru = 0;
    for (size_t i = 0; i < ocd_nl_mcp_ntoks; i++) {
        if (ocd_nl_mcp_toks[i].token_id == token_id) { ocd_nl_mcp_toks[i].used_ms = now; return &ocd_nl_mcp_toks[i]; }
        if (ocd_nl_mcp_toks[i].used_ms < ocd_nl_mcp_toks[lru].used_ms) lru = i;
    }
    mcp_tok *t = ocd_nl_mcp_ntoks < MCP_TOKENS_MAX ? &ocd_nl_mcp_toks[ocd_nl_mcp_ntoks++] : &ocd_nl_mcp_toks[lru];
    memset(t, 0, sizeof *t);
    t->token_id = token_id;
    t->used_ms = now;
    return t;
}

static const char *our_mcp_version(void) {
    static char v[16];
    if (!v[0]) snprintf(v, sizeof v, "%u", (unsigned)OCW_PROTOCOL_VERSION);
    return v;
}

/* Queue an answer of `b` (or `body`) with `status`, plus `extra` headers. */
static void mcp_reply(conn *c, int status, const ocd_mcp_buf *b, const char *extra) {
    static const char OOM[] = "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32603,\"message\":\"Internal error\"}}";
    const char *body = b && b->p && !b->failed ? b->p : OOM;
    size_t len = b && b->p && !b->failed ? b->len : sizeof OOM - 1;
    if (!(b && b->p && !b->failed)) status = 500;
    char hdr[OCD_HTTP_HEAD_MAX];
    size_t n = ocd_http_head_ex(hdr, sizeof hdr, status, "application/json", len, extra ? extra : "");
    if (!n) return;
    ocd_nl_out_append(c, (const uint8_t *)hdr, n);
    ocd_nl_out_append(c, (const uint8_t *)body, len);
}

/* Answer a request whose result came back, and close its connection. */
static void mcp_finish(int ep, conn **conns, conn *c, int status, ocd_mcp_buf *b, const char *extra) {
    mcp_reply(c, status, b, extra);
    ocd_mcp_buf_free(b);
    ocd_nl_flush_out(c);
    ocd_nl_conn_close(ep, conns, c->fd);
}

/* A 401 that says where to get a token: the protected resource's metadata
 * (RFC 9728), for a client to find this workspace's authorization server. */
static void mcp_challenge(int ep, conn **conns, conn *c, const char *id, const char *base) {
    ocd_mcp_buf b = { 0 };
    char hdr[400] = "WWW-Authenticate: Bearer\r\n";
    if (base && base[0])
        snprintf(hdr, sizeof hdr, "WWW-Authenticate: Bearer resource_metadata=\"%s" OCD_OAUTH_RESOURCE_PATH "\"\r\n", base);
    ocd_mcp_error(&b, id, -32001, "Unauthorized", NULL);
    if (ep < 0) { mcp_reply(c, 401, &b, hdr); ocd_mcp_buf_free(&b); return; }
    mcp_finish(ep, conns, c, 401, &b, hdr);
}

/* One audit row: `family` OCD_AUDIT_MCP for a tool call, OCD_AUDIT_SECURITY for a
 * refused token. `detail` names ids and counts, never text, a query or a token;
 * the writer puts the token's name in front. Fire and forget. */
static void mcp_audit(ocd_dbwriter *dbw, int family, const mcp_req *m, const char *action, int ok,
                      const char *detail) {
    ocd_job *j = ocd_job_new(OCD_JOB_MCP_AUDIT, 0);
    if (!j) return;
    j->user_id = m ? m->agent : 0;
    j->token_id = m && !m->person ? m->token_id : 0;
    j->mcp_family = family;
    j->mcp_outcome = (uint8_t)(ok ? 1 : 0);
    j->mcp_action = strdup(action);
    j->mcp_target = m && m->channel[0] ? strdup(m->channel) : NULL;
    if (m && m->person) {
        /* A person through a client: the person is the actor, the client named. */
        char d[512];
        snprintf(d, sizeof d, "client=%s%s%s", m->via ? m->via : "", detail ? " " : "", detail ? detail : "");
        j->mcp_detail = strdup(d);
    } else j->mcp_detail = detail ? strdup(detail) : NULL;
    ocd_dbwriter_submit(dbw, j);
}

static const char *mcp_action(const mcp_req *m) {
    return m->call.tool == OCD_MCP_READ_HISTORY ? "mcp.read_history" : m->call.tool == OCD_MCP_SEARCH ? "mcp.search"
                                                                                                    : "mcp.post";
}

/* A tool call refused as a tool error: answered 200, audited as not done. */
static void mcp_tool_refuse(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, const char *why) {
    mcp_req *m = c->mcp;
    ocd_mcp_buf b = { 0 };
    ocd_mcp_tool_error(&b, m->call.id, our_mcp_version(), why);
    mcp_audit(dbw, OCD_AUDIT_MCP, m, mcp_action(m), 0, "refused");
    mcp_finish(ep, conns, c, 200, &b, NULL);
}

int ocd_nl_mcp_refused(int ep, conn **conns, ocd_dbwriter *dbw, uint64_t conn_id, int blocked, const char *reason) {
    conn *c = conn_id ? ocd_nl_find_by_id(conns, conn_id) : NULL;
    if (!c || !c->mcp) return 0;
    char why[OCD_DLP_REASON_MAX * 4 + 16];
    if (blocked && reason && reason[0]) snprintf(why, sizeof why, "blocked: %s", reason);
    else snprintf(why, sizeof why, "%s", ocw_error_text(blocked ? OCW_ERR_DLP_BLOCKED : OCW_ERR_DLP_UNAVAILABLE));
    mcp_tool_refuse(ep, conns, dbw, c, why);
    return 1;
}

int ocd_nl_on_mcp(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw) {
    ocd_mcp_headers h = { req->mcp_version, req->mcp_version_len, req->mcp_method, req->mcp_method_len,
                         req->mcp_name, req->mcp_name_len, req->origin, req->origin_len, req->host, req->host_len };
    mcp_req *m = calloc(1, sizeof *m);
    ocd_mcp_buf b = { 0 };
    if (!m) { mcp_reply(c, 500, &b, NULL); return -1; }
    if (ocd_oauth_base(req->host, req->host_len, m->base, sizeof m->base) != 0) m->base[0] = '\0';
    int rc = ocd_mcp_parse(req->body, req->body_len, &h, &m->call, &b);
    if (rc) { mcp_reply(c, rc, &b, NULL); ocd_mcp_buf_free(&b); ocd_nl_mcp_req_free(m); return -1; }
    if (m->call.method == OCD_MCP_DISCOVER) {              /* asks no token: it says how to get one */
        ocd_mcp_discover(&b, m->call.id, our_mcp_version());
        mcp_reply(c, 200, &b, NULL);
        ocd_mcp_buf_free(&b);
        ocd_nl_mcp_req_free(m);
        return -1;
    }
    uint64_t now = ocd_nl_now_ms();
    if (ocd_nl_mcp_fail_rl && ocd_ratelimit_blocked(ocd_nl_mcp_fail_rl, c->source, now)) {
        ocd_mcp_error(&b, m->call.id, -32000, "Too many failed sign-ins", NULL);
        mcp_reply(c, 429, &b, "Retry-After: 60\r\n");
        ocd_mcp_buf_free(&b);
        ocd_nl_mcp_req_free(m);
        return -1;
    }
    const char *a = NULL;
    size_t al = 0;
    if (!ocd_nl_bearer(req, &a, &al)) {
        mcp_challenge(-1, NULL, c, m->call.id, m->base);
        ocd_nl_mcp_req_free(m);
        return -1;
    }
    /* A person's access token (AUTH.md §8.13), or an agent's. While people's
     * connections are off, every one is refused as if unknown. */
    int person = ocd_oauth_token_of(a, al) == OCD_OAUTH_TOKEN_PERSON;
    if (person && !ocd_config_get()->mcp.connections) {
        mcp_challenge(-1, NULL, c, m->call.id, m->base);
        ocd_nl_mcp_req_free(m);
        return -1;
    }
    ocd_job *j = ocd_job_new(person ? OCD_JOB_OAUTH_LOOKUP : OCD_JOB_TOKEN_LOOKUP, c->conn_id);
    if (!j || !(j->token = malloc(al + 1))) { ocd_job_free(j); mcp_reply(c, 500, &b, NULL); ocd_nl_mcp_req_free(m); return -1; }
    memcpy(j->token, a, al);
    j->token[al] = '\0';
    j->token_len = al;
    j->token_from = strdup(c->source);
    c->mcp = m;
    c->http_pending = 1;
    ocd_dbwriter_submit(dbw, j);
    return 0;
}

/* The conversation `want` names among the caller's (its name as shown --
 * "#name", "@alice" -- or without its sign, or an id): its index, or -1. */
static long mcp_find_channel(const ocd_mcp_chan *chans, size_t n, const char *want) {
    uint64_t id = 0;
    int numeric = want[0] != '\0';
    for (const char *p = want; *p; p++) {
        if (*p < '0' || *p > '9') { numeric = 0; break; }
        id = id * 10 + (uint64_t)(*p - '0');
    }
    char label[200];
    for (size_t i = 0; i < n; i++) {
        if (numeric && chans[i].id == id) return (long)i;
        mcp_label(&chans[i], label, sizeof label);
        if (strcmp(label, want) == 0) return (long)i;
        if (want[0] != '#' && want[0] != '@' && chans[i].name && strcmp(chans[i].name, want) == 0) return (long)i;
    }
    return -1;
}

static void mcp_channels(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, ocd_dbres *r) {
    mcp_req *m = c->mcp;
    ocd_mcp_buf b = { 0 };
    /* Kept: a search names each result's conversation from it. */
    m->chans = r->mcp_chans; m->n_chans = r->n_mcp_chans;
    r->mcp_chans = NULL; r->n_mcp_chans = 0;
    if (m->call.method == OCD_MCP_TOOLS_LIST) {
        size_t n = m->n_chans;
        char **names = n ? calloc(n, sizeof *names) : NULL;
        size_t k = 0;
        for (size_t i = 0; names && i < n; i++) {
            char label[200];
            mcp_label(&m->chans[i], label, sizeof label);
            if ((names[k] = strdup(label))) k++;
        }
        ocd_mcp_tools_list(&b, m->call.id, our_mcp_version(), (const char *const *)names, k);
        for (size_t i = 0; i < k; i++) free(names[i]);
        free(names);
        mcp_finish(ep, conns, c, 200, &b, NULL);
        return;
    }
    ocd_mcp_call *q = &m->call;
    if (q->arg_error[0]) { mcp_tool_refuse(ep, conns, dbw, c, q->arg_error); return; }
    long ci = -1;
    if (q->channel[0]) {
        ci = mcp_find_channel(m->chans, m->n_chans, q->channel);
        /* The same words whether it exists or not: an agent learns nothing of a
         * conversation it is not in. */
        if (ci < 0) { mcp_tool_refuse(ep, conns, dbw, c, "no such conversation"); return; }
        m->channel_id = m->chans[ci].id;
        mcp_label(&m->chans[ci], m->channel, sizeof m->channel);
    }
    int pub = ocw_scopes_has(m->scopes, "channels:history"), priv = ocw_scopes_has(m->scopes, "groups:history");
    if (q->tool == OCD_MCP_POST) {
        if (!ocw_scopes_has(m->scopes, "chat:write")) { mcp_tool_refuse(ep, conns, dbw, c, "this token lacks the chat:write scope"); return; }
        if (q->text_len > OCW_MAX_BODY_SIZE) { mcp_tool_refuse(ep, conns, dbw, c, "text is longer than 64 KiB"); return; }
        if (!ocd_nl_demo_ok(OCD_DL_MESSAGE, m->agent)) { mcp_tool_refuse(ep, conns, dbw, c, "posting is closed here"); return; }
        ocd_job *j = ocd_job_new(q->thread ? OCD_JOB_SEND_REPLY : OCD_JOB_SEND, c->conn_id);
        if (!j) { mcp_tool_refuse(ep, conns, dbw, c, "the post could not be made"); return; }
        j->user_id = m->agent;
        j->channel_id = m->channel_id;
        j->parent_id = q->thread;
        if (m->person && m->via) j->via = strdup(m->via);   /* "via <client>" beside the post */
        /* The same key from the same token is the same post (ARCH-44): its
         * idempotency token is the key hashed with the token's id. */
        uint8_t idem[OCD_SHA256_LEN];
        if (q->key[0]) {
            char seed[128];
            int sn = snprintf(seed, sizeof seed, "mcp:%llu:%s", (unsigned long long)m->token_id, q->key);
            if (sn < 0 || ocd_sha256(seed, (size_t)sn, idem) != 0) memset(idem, 0, sizeof idem);
        } else if (ocd_rand_bytes(idem, OCD_IDEM_LEN) != 0) memset(idem, 0, sizeof idem);
        memcpy(j->idem, idem, OCD_IDEM_LEN);
        if (ocd_job_set_body(j, q->text, q->text_len) != 0) { ocd_job_free(j); mcp_tool_refuse(ep, conns, dbw, c, "the post could not be made"); return; }
        /* Through the content check, where one is set, as every other post is. */
        ocd_nl_submit_content(ep, conns, dbw, j, "send", c->conn_id);
        return;
    }
    if (ci >= 0) {
        int is_pub = m->chans[ci].is_public || m->chans[ci].is_dm;
        if (is_pub && !pub) { mcp_tool_refuse(ep, conns, dbw, c, "this token lacks the channels:history scope"); return; }
        if (!is_pub && !priv) { mcp_tool_refuse(ep, conns, dbw, c, "this token lacks the groups:history scope"); return; }
    } else if (!pub && !priv) {
        mcp_tool_refuse(ep, conns, dbw, c, "this token lacks the channels:history and groups:history scopes");
        return;
    }
    ocd_job *j = ocd_job_new(q->tool == OCD_MCP_SEARCH ? OCD_JOB_MCP_SEARCH : OCD_JOB_MCP_READ, c->conn_id);
    if (!j) { mcp_tool_refuse(ep, conns, dbw, c, "the read could not be made"); return; }
    j->user_id = m->agent;
    j->channel_id = m->channel_id;
    j->mcp_person = (uint8_t)m->person;
    j->mcp_limit = (uint16_t)q->limit;
    j->mcp_since = q->since_ms; j->mcp_has_since = (uint8_t)q->has_since;
    if (q->tool == OCD_MCP_READ_HISTORY) {
        j->mcp_thread = q->thread;
        j->mcp_before = q->before; j->mcp_has_before = (uint8_t)q->has_before;
        j->mcp_after = q->after;   j->mcp_has_after = (uint8_t)q->has_after;
    } else {
        j->mcp_until = q->until_ms; j->mcp_has_until = (uint8_t)q->has_until;
        j->mcp_pub = (uint8_t)pub;
        j->mcp_priv = (uint8_t)priv;
        j->mcp_query = strdup(q->query);
        j->mcp_from = q->from[0] ? strdup(q->from) : NULL;
        if (q->cursor[0]) {
            double rank = 0;
            unsigned long long after = 0;
            char tail = 0;
            if (sscanf(q->cursor, "%lf/%llu%c", &rank, &after, &tail) != 2) {
                ocd_job_free(j);
                mcp_tool_refuse(ep, conns, dbw, c, "cursor is not one this gave");
                return;
            }
            j->mcp_has_cursor = 1;
            j->mcp_rank = rank;
            j->mcp_after = after;
        }
    }
    ocd_dbwriter_submit(dbw, j);
}

static void mcp_messages(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, ocd_dbres *r) {
    mcp_req *m = c->mcp;
    if (r->err_code) {
        mcp_tool_refuse(ep, conns, dbw, c, r->err_code == OCW_ERR_UNKNOWN_MESSAGE ? "no such thread" : "no such conversation");
        return;
    }
    int search = m->call.tool == OCD_MCP_SEARCH;
    size_t n = r->n_mcp_rows;
    ocd_mcp_msg *msgs = n ? calloc(n, sizeof *msgs) : NULL;
    char (*chn)[168] = search && n ? calloc(n, sizeof *chn) : NULL;
    if (n && (!msgs || (search && !chn))) { free(msgs); free(chn); mcp_tool_refuse(ep, conns, dbw, c, "the read could not be made"); return; }
    for (size_t i = 0; i < n; i++) {
        const ocd_mcp_row *w = &r->mcp_rows[i];
        ocd_mcp_msg *x = &msgs[i];
        x->id = w->id; x->author = w->author; x->handle = w->handle; x->author_kind = w->kind;
        x->at_ms = w->at_ms; x->text = w->text; x->text_len = w->text_len; x->edited = w->edited;
        x->replies = w->replies; x->channel_id = w->channel_id;
        x->n_files = w->n_files;
        x->file_names = (const char *const *)w->file_names;
        x->file_types = (const char *const *)w->file_types;
        x->file_sizes = w->file_sizes;
        if (search) {
            long ci = -1;
            for (size_t k = 0; k < m->n_chans && ci < 0; k++) if (m->chans[k].id == w->channel_id) ci = (long)k;
            if (ci >= 0) mcp_label(&m->chans[ci], chn[i], sizeof chn[i]);
            else snprintf(chn[i], sizeof chn[i], "#%s", w->channel ? w->channel : "");
            x->channel = chn[i];
        }
    }
    ocd_mcp_buf s = { 0 };
    ocd_mcp_put(&s, "{");
    size_t kept = ocd_mcp_page(&s, msgs, n, search ? 0 : r->mcp_newest_kept, r->mcp_more_older, search ? 0 : r->mcp_more_newer,
                              search, m->call.query);
    char detail[160];
    if (search) {
        /* The next page starts after the last result kept, by its rank. */
        if (kept && (kept < n || r->mcp_more_newer))
            ocd_mcp_putf(&s, ",\"cursor\":\"%.17g/%llu\"", r->mcp_rows[kept - 1].rank, (unsigned long long)r->mcp_rows[kept - 1].id);
        size_t convs = 0;
        for (size_t i = 0; i < kept; i++) {
            size_t k = 0;
            while (k < i && r->mcp_rows[k].channel_id != r->mcp_rows[i].channel_id) k++;
            if (k == i) convs++;
        }
        snprintf(detail, sizeof detail, "results=%zu conversations=%zu", kept, convs);
    } else {
        size_t lo = r->mcp_newest_kept ? n - kept : 0;
        snprintf(detail, sizeof detail, "first=%llu last=%llu count=%zu",
                 (unsigned long long)(kept ? msgs[lo].id : 0), (unsigned long long)(kept ? msgs[lo + kept - 1].id : 0), kept);
    }
    ocd_mcp_put(&s, "}");
    free(msgs);
    free(chn);
    ocd_mcp_buf b = { 0 };
    if (s.failed) b.failed = 1;
    else ocd_mcp_tool_result(&b, m->call.id, our_mcp_version(), s.p, 0);
    ocd_mcp_buf_free(&s);
    mcp_audit(dbw, OCD_AUDIT_MCP, m, mcp_action(m), 1, detail);
    mcp_finish(ep, conns, c, 200, &b, NULL);
}

/* A result for a connection carrying an MCP request: 1 when it is consumed,
 * 0 when the ordinary handling goes on (a post's fan-out, the connection by
 * then answered and closed, so no frame is written to it). */
int ocd_nl_mcp_result(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c || !c->mcp) return 0;
    mcp_req *m = c->mcp;
    switch (r->type) {
    case OCD_RES_AGENT_ERR:
        if (ocd_nl_mcp_fail_rl) ocd_ratelimit_record(ocd_nl_mcp_fail_rl, c->source, ocd_nl_now_ms());
        mcp_audit(dbw, OCD_AUDIT_SECURITY, NULL, "mcp.auth_failed", 0, NULL);
        mcp_challenge(ep, conns, c, m->call.id, m->base);
        return 1;
    case OCD_RES_TOKEN_PRINCIPAL: {
        m->agent = r->user_id;
        m->token_id = r->message_id;
        snprintf(m->scopes, sizeof m->scopes, "%s", r->tok_scopes ? r->tok_scopes : "");
        if (r->oa_person) {
            /* A person, through a client: exactly their access, every kind of
             * conversation they read and post in. Turned off meanwhile: refused.
             * The budget is the connection's, apart from any agent token's. */
            if (!ocd_config_get()->mcp.connections) { mcp_challenge(ep, conns, c, m->call.id, m->base); return 1; }
            m->person = 1;
            m->via = r->oa_name; r->oa_name = NULL;
            m->token_id = r->message_id | (1ull << 63);
            snprintf(m->scopes, sizeof m->scopes, "channels:history groups:history im:history mpim:history chat:write");
        }
        if (ocd_nl_mcp_fail_rl) ocd_ratelimit_reset(ocd_nl_mcp_fail_rl, c->source);
        if (m->call.method == OCD_MCP_TOOLS_CALL) {
            /* The budget, before anything is read: a search costs three; a post
             * also counts against the agent's sends (REQ-190). */
            const ocd_config *cfg = ocd_config_get();
            uint64_t now = ocd_nl_now_ms();
            mcp_tok *t = mcp_tok_of(m->token_id, now);
            unsigned wait = t ? ocd_mcp_bucket_take(&t->bucket, now, m->call.tool == OCD_MCP_SEARCH ? OCD_MCP_SEARCH_COST : 1,
                                                   (unsigned)cfg->mcp.per_minute, (unsigned)cfg->mcp.burst) : 1;
            if (!wait && t && m->call.tool == OCD_MCP_POST && c->send_rate_max &&
                !ocd_nl_win_ok(&t->sends, c->send_rate_max, SEND_RATE_WINDOW_MS))
                wait = (unsigned)(SEND_RATE_WINDOW_MS / 1000);
            if (wait) {
                ocd_mcp_buf b = { 0 };
                char extra[48];
                snprintf(extra, sizeof extra, "Retry-After: %u\r\n", wait);
                ocd_mcp_error(&b, m->call.id, -32000, "Rate limited", NULL);
                /* Refused over a limit is still a tool call: its row, not done. */
                mcp_audit(dbw, OCD_AUDIT_MCP, m, mcp_action(m), 0, "over the limit");
                mcp_finish(ep, conns, c, 429, &b, extra);
                return 1;
            }
        }
        ocd_job *j = ocd_job_new(OCD_JOB_MCP_CHANNELS, c->conn_id);
        if (!j) { ocd_mcp_buf b = { 0 }; b.failed = 1; mcp_finish(ep, conns, c, 500, &b, NULL); return 1; }
        j->user_id = m->agent;
        j->mcp_person = (uint8_t)m->person;
        ocd_dbwriter_submit(dbw, j);
        return 1;
    }
    case OCD_RES_MCP_CHANNELS: mcp_channels(ep, conns, dbw, c, r); return 1;
    case OCD_RES_MCP_MESSAGES: mcp_messages(ep, conns, dbw, c, r); return 1;
    case OCD_RES_SEND_OK:
    case OCD_RES_REPLY_OK: {
        ocd_mcp_buf s = { 0 }, b = { 0 };
        ocd_mcp_putf(&s, "{\"id\":%llu,\"at\":", (unsigned long long)r->message_id);
        ocd_mcp_put_time(&s, r->server_time);
        ocd_mcp_put(&s, "}");
        if (s.failed) b.failed = 1;
        else ocd_mcp_tool_result(&b, m->call.id, our_mcp_version(), s.p, 0);
        ocd_mcp_buf_free(&s);
        char detail[64];
        snprintf(detail, sizeof detail, "message=%llu", (unsigned long long)r->message_id);
        mcp_audit(dbw, OCD_AUDIT_MCP, m, "mcp.post", 1, detail);
        mcp_finish(ep, conns, c, 200, &b, NULL);
        return 0;                                    /* the fan-out goes on */
    }
    case OCD_RES_SEND_ERR:
    case OCD_RES_REPLY_ERR:
        mcp_tool_refuse(ep, conns, dbw, c,
                        r->err_code == OCW_ERR_UNKNOWN_MESSAGE ? "no such thread"
                        : r->err_code == OCW_ERR_CHANNEL_ARCHIVED ? "the conversation is archived"
                        : r->err_code == OCW_ERR_UNKNOWN_CHANNEL || r->err_code == OCW_ERR_NOT_A_MEMBER ? "no such conversation"
                        : "the post was refused");
        return 1;
    default:
        return 0;
    }
}

/*
 * A person's own AI client connects as them: it finds this server from /mcp's
 * challenge and the two metadata documents, identifies itself (registered here,
 * or by a metadata document fetched off this loop), and sends the person to
 * /oauth/authorize. That page signs nobody in and runs no script: it names the
 * client, shows an eight-letter code and reloads itself every three seconds
 * until the person approves or declines the code in their signed-in app; then
 * it sends them back with a one-minute authorization code, which /oauth/token
 * exchanges, with PKCE, for an hour's access token and a refresh token. The
 * writer keeps every piece of state, hashed; this only reads and answers. */



void ocd_nl_oa_req_free(oa_req *o) { free(o); }

/* A test's knob: a metadata document at http://127.0.0.1, and on a private
 * address, is fetched -- the loopback server a test serves one from. */
#ifdef OC_TEST_SEAMS

static int g_oa_test_docs;

void ocd_netloop_seam_oauth_documents(int on) { __atomic_store_n(&g_oa_test_docs, on, __ATOMIC_RELAXED); }

#define OA_TEST_DOCS() __atomic_load_n(&g_oa_test_docs, __ATOMIC_RELAXED)

#else

#define OA_TEST_DOCS() 0   /* a shipped build always checks the address */

#endif

void ocd_nl_oa_fetches_wait(void) {
    pthread_mutex_lock(&g_oa_fetch_mu);
    while (g_oa_fetching > 0) pthread_cond_wait(&g_oa_fetch_cv, &g_oa_fetch_mu);
    pthread_mutex_unlock(&g_oa_fetch_mu);
}

static void oa_send(conn *c, int status, const char *ctype, const ocd_mcp_buf *b, const char *extra) {
    static const char OOM[] = "{\"error\":\"server_error\"}";
    int ok = b && b->p && !b->failed;
    char hdr[OCD_HTTP_HEAD_MAX];
    size_t len = ok ? b->len : sizeof OOM - 1;
    size_t n = ocd_http_head_ex(hdr, sizeof hdr, ok ? status : 500, ok ? ctype : "application/json", len, extra ? extra : "");
    if (!n) return;
    ocd_nl_out_append(c, (const uint8_t *)hdr, n);
    ocd_nl_out_append(c, (const uint8_t *)(ok ? b->p : OOM), len);
}

static void oa_json(conn *c, int status, ocd_mcp_buf *b) { oa_send(c, status, "application/json", b, OA_JSON_HDRS); }

static void oa_json_error(conn *c, int status, const char *error, const char *description) {
    ocd_mcp_buf b = { 0 };
    ocd_oauth_error_json(&b, error, description);
    oa_json(c, status, &b);
    ocd_mcp_buf_free(&b);
}

static void oa_page(conn *c, int status, ocd_oauth_page_kind kind, const char *name, const char *code, const char *reload,
                    const char *message) {
    ocd_mcp_buf b = { 0 };
    ocd_oauth_page(&b, kind, name, code, reload, message);
    oa_send(c, status, "text/html; charset=utf-8", &b, OA_PAGE_HDRS);
    ocd_mcp_buf_free(&b);
}

/* Done with an answer that came back from the writer: sent, and closed. */
static void oa_done(int ep, conn **conns, conn *c) {
    ocd_nl_flush_out(c);
    ocd_nl_conn_close(ep, conns, c->fd);
}

static int oa_path_is(const ocd_http_req *req, const char *path, int prefix) {
    size_t n = strlen(path), pl = req->path_len;
    const char *q = memchr(req->path, '?', req->path_len);
    if (q) pl = (size_t)(q - req->path);
    if (pl < n || memcmp(req->path, path, n) != 0) return 0;
    return pl == n || (prefix && req->path[n] == '/');
}

int ocd_nl_is_oauth_path(const ocd_http_req *req) {
    return oa_path_is(req, OCD_OAUTH_RESOURCE_PATH, 1) || oa_path_is(req, OCD_OAUTH_SERVER_PATH, 1) ||
           oa_path_is(req, OCD_OAUTH_AUTHORIZE_PATH, 0) || oa_path_is(req, OCD_OAUTH_TOKEN_PATH, 0) ||
           oa_path_is(req, OCD_OAUTH_REGISTER_PATH, 0);
}

/* A Client ID Metadata Document, fetched off the loop: 64 KiB at most, five
 * seconds, its client_id its own URL. Whatever comes of it goes to the writer,
 * which stores it and answers the loop. */
static void *oa_fetch_main(void *arg) {
    oa_fetch *f = arg;
    ocd_job *j = ocd_job_new(OCD_JOB_OAUTH_DOC_STORE, f->conn_id);
    char err[200] = "";
    /* Why, for the operator's log: the request's error, the reply's status or
     * the parser's sentence (none of them: the address check refused it). */
    char herr[160] = "", perr[200] = "";
    int status = 0;
    ocd_oauth_client_meta meta;
    if (!f->test && !ocd_unfurl_url_public(f->url)) {
        snprintf(err, sizeof err, "The client's metadata document is not on a public address.");
    } else {
        ocd_https_resp resp;
        memset(&resp, 0, sizeof resp);
        if (ocd_https_request("GET", f->url, NULL, NULL, 0, "Accept: application/json\r\n", OCD_OAUTH_DOC_TIMEOUT_MS, &resp,
                             herr, sizeof herr) != 0) {
            snprintf(err, sizeof err, "The client's metadata document could not be fetched.");
            if (!herr[0]) snprintf(herr, sizeof herr, "the request failed");
        } else {
            if (resp.status != 200) {
                snprintf(err, sizeof err, "The client's metadata document could not be fetched.");
                status = resp.status;
            } else if (ocd_oauth_parse_document(resp.body, resp.body_len, f->url, f->test, &meta, err, sizeof err) != 0) {
                if (!err[0]) snprintf(err, sizeof err, "The client's metadata document is not one this workspace reads.");
                snprintf(perr, sizeof perr, "%s", err);
            }
            ocd_https_resp_free(&resp);
        }
    }
    if (err[0]) {
        char line[OCD_OAUTH_URI_MAX + 512];
        ocd_oauth_fetch_failure(f->url, herr, status, perr, line, sizeof line);
        fprintf(stderr, "%s\n", line);
    }
    if (j) {
        j->oa_client_id = strdup(f->url);
        if (!err[0]) {
            char uris[OCD_OAUTH_URIS_MAX * (OCD_OAUTH_URI_MAX + 1) + 1];
            ocd_oauth_uris_join(&meta, uris, sizeof uris);
            j->oa_name = strdup(meta.name);
            j->oa_uris = strdup(uris);
        } else j->oa_state = strdup(err);
        ocd_dbwriter_submit(f->dbw, j);
    }
    free(f);
    OCD_HARNESS_WORK_END();                 /* what it found is with the writer */
    pthread_mutex_lock(&g_oa_fetch_mu);
    g_oa_fetching--;
    pthread_cond_broadcast(&g_oa_fetch_cv);
    pthread_mutex_unlock(&g_oa_fetch_mu);
    return NULL;
}

static int oa_fetch_start(ocd_dbwriter *dbw, uint64_t conn_id, const char *url) {
    pthread_mutex_lock(&g_oa_fetch_mu);
    int busy = g_oa_fetching >= OA_FETCH_MAX;
    if (!busy) g_oa_fetching++;
    pthread_mutex_unlock(&g_oa_fetch_mu);
    if (busy) return -1;
    oa_fetch *f = calloc(1, sizeof *f);
    pthread_t t;
    pthread_attr_t at;
    int started = 0;
    if (f) {
        f->dbw = dbw;
        f->conn_id = conn_id;
        f->test = OA_TEST_DOCS();
        snprintf(f->url, sizeof f->url, "%s", url);
        /* The test seam fetches on the caller's thread: what it found is with
         * the writer when this returns. */
        OCD_HARNESS_WORK_BEGIN();            /* until it has handed the writer what it found (harness.h) */
        if (ocd_nl_seam) { oa_fetch_main(f); return 0; }
        if (pthread_attr_init(&at) == 0) {
            pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
            started = pthread_create(&t, &at, oa_fetch_main, f) == 0;
            pthread_attr_destroy(&at);
        }
    }
    if (!started) {
        if (f) OCD_HARNESS_WORK_END();
        free(f);
        pthread_mutex_lock(&g_oa_fetch_mu);
        g_oa_fetching--;
        pthread_cond_broadcast(&g_oa_fetch_cv);
        pthread_mutex_unlock(&g_oa_fetch_mu);
        return -1;
    }
    return 0;
}

static ocd_job *oa_begin_job(const oa_req *o, uint64_t conn_id, const char *source) {
    ocd_job *j = ocd_job_new(OCD_JOB_OAUTH_BEGIN, conn_id);
    if (!j) return NULL;
    j->oa_client_id = strdup(o->az.client_id);
    j->oa_redirect = strdup(o->az.redirect_uri);
    j->oa_challenge = strdup(o->az.challenge);
    j->oa_state = strdup(o->az.state);
    j->oa_resource = strdup(o->az.resource);
    j->token_from = strdup(source);
    return j;
}

int ocd_nl_on_oauth(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw) {
    char base[300];
    if (ocd_oauth_base(req->host, req->host_len, base, sizeof base) != 0) {
        ocd_nl_http_reply(c, 400, "text/plain", "bad host\n", 9);
        return -1;
    }
    ocd_mcp_buf b = { 0 };
    if (oa_path_is(req, OCD_OAUTH_RESOURCE_PATH, 1)) {
        ocd_oauth_resource_metadata(&b, base);
        oa_send(c, 200, "application/json", &b, "Access-Control-Allow-Origin: *\r\n");
        ocd_mcp_buf_free(&b);
        return -1;
    }
    if (oa_path_is(req, OCD_OAUTH_SERVER_PATH, 1)) {
        ocd_oauth_server_metadata(&b, base);
        oa_send(c, 200, "application/json", &b, "Access-Control-Allow-Origin: *\r\n");
        ocd_mcp_buf_free(&b);
        return -1;
    }
    int on = ocd_config_get()->mcp.connections;
    uint64_t now = ocd_nl_now_ms();
    oa_req *o = calloc(1, sizeof *o);
    if (!o) { ocd_nl_http_reply(c, 500, "text/plain", "out of memory\n", 14); return -1; }
    snprintf(o->base, sizeof o->base, "%s", base);
    ocd_job *j = NULL;
    if (oa_path_is(req, OCD_OAUTH_AUTHORIZE_PATH, 0)) {
        o->kind = OA_AUTHORIZE;
        if (!on) { oa_page(c, 403, OCD_OAUTH_PAGE_OFF, NULL, NULL, NULL, NULL); ocd_nl_oa_req_free(o); return -1; }
        const char *q = memchr(req->path, '?', req->path_len);
        size_t ql = q ? req->path_len - (size_t)(q + 1 - req->path) : 0;
        char resource[320], err[200];
        snprintf(resource, sizeof resource, "%s/mcp", base);
        if (ocd_oauth_parse_authorize(q ? q + 1 : "", ql, resource, &o->az, err, sizeof err) != 0) {
            oa_page(c, 400, OCD_OAUTH_PAGE_REFUSED, NULL, NULL, NULL, err);
            ocd_nl_oa_req_free(o);
            return -1;
        }
        if (o->az.request[0]) {
            if ((j = ocd_job_new(OCD_JOB_OAUTH_POLL, c->conn_id))) j->oa_request = strdup(o->az.request);
        } else {
            if (ocd_nl_oa_begin_rl && ocd_ratelimit_blocked(ocd_nl_oa_begin_rl, c->source, now)) {
                oa_page(c, 429, OCD_OAUTH_PAGE_REFUSED, NULL, NULL, NULL, "Too many requests from here: wait a minute and start again.");
                ocd_nl_oa_req_free(o);
                return -1;
            }
            if (ocd_nl_oa_begin_rl) ocd_ratelimit_record(ocd_nl_oa_begin_rl, c->source, now);
            j = oa_begin_job(o, c->conn_id, c->source);
        }
    } else if (oa_path_is(req, OCD_OAUTH_TOKEN_PATH, 0)) {
        o->kind = OA_TOKEN;
        ocd_oauth_token_req t;
        const char *e = req->is_form ? ocd_oauth_parse_token(req->body, req->body_len, &t) : "invalid_request";
        if (e) { oa_json_error(c, 400, e, NULL); ocd_nl_oa_req_free(o); return -1; }
        if (!on) { oa_json_error(c, 400, "invalid_grant", "this workspace does not let people connect AI clients"); ocd_nl_oa_req_free(o); return -1; }
        if ((j = ocd_job_new(t.grant == OCD_OAUTH_GRANT_CODE ? OCD_JOB_OAUTH_EXCHANGE : OCD_JOB_OAUTH_REFRESH, c->conn_id))) {
            j->oa_client_id = strdup(t.client_id);
            j->oa_resource = strdup(t.resource);
            if (t.grant == OCD_OAUTH_GRANT_CODE) {
                j->oa_code = strdup(t.code);
                j->oa_verifier = strdup(t.verifier);
                j->oa_redirect = strdup(t.redirect_uri);
            } else j->oa_refresh = strdup(t.refresh);
        }
    } else {
        o->kind = OA_REGISTER;
        if (!on) { oa_json_error(c, 403, "access_denied", "this workspace does not let people connect AI clients"); ocd_nl_oa_req_free(o); return -1; }
        if (ocd_nl_oa_reg_rl && ocd_ratelimit_blocked(ocd_nl_oa_reg_rl, c->source, now)) {
            oa_json_error(c, 429, "slow_down", "too many registrations from this address");
            ocd_nl_oa_req_free(o);
            return -1;
        }
        if (ocd_nl_oa_reg_rl) ocd_ratelimit_record(ocd_nl_oa_reg_rl, c->source, now);
        ocd_oauth_client_meta meta;
        char err[200];
        if (ocd_oauth_parse_registration(req->body, req->body_len, &meta, err, sizeof err) != 0) {
            oa_json_error(c, 400, strstr(err, "redirect") ? "invalid_redirect_uri" : "invalid_client_metadata", err);
            ocd_nl_oa_req_free(o);
            return -1;
        }
        char uris[OCD_OAUTH_URIS_MAX * (OCD_OAUTH_URI_MAX + 1) + 1];
        ocd_oauth_uris_join(&meta, uris, sizeof uris);
        if ((j = ocd_job_new(OCD_JOB_OAUTH_REGISTER, c->conn_id))) {
            j->oa_name = strdup(meta.name);
            j->oa_uris = strdup(uris);
            j->token_from = strdup(c->source);
        }
    }
    if (!j) { ocd_nl_http_reply(c, 500, "text/plain", "out of memory\n", 14); ocd_nl_oa_req_free(o); return -1; }
    c->oa = o;
    c->http_pending = 1;
    ocd_dbwriter_submit(dbw, j);
    return 0;
}

/* --- An app's install by OAuth (APPS.md §9.2) ---------------------------- */

static int app_page_kind(int page) {
    return page == OCD_OAUTH_PAGE_APP_AS_YOU ? OCD_OAUTH_PAGE_APP_AS_YOU
         : page == OCD_OAUTH_PAGE_PENDING || page == OCD_OAUTH_PAGE_APP_PENDING ? OCD_OAUTH_PAGE_APP_PENDING
                                                                              : OCD_OAUTH_PAGE_APP_EXPIRED;
}

int ocd_nl_on_app_authorize(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw) {
    char base[300];
    if (ocd_oauth_base(req->host, req->host_len, base, sizeof base) != 0) {
        ocd_nl_http_reply(c, 400, "text/plain", "bad host\n", 9);
        return -1;
    }
    oa_req *o = calloc(1, sizeof *o);
    if (!o) { ocd_nl_http_reply(c, 500, "text/plain", "out of memory\n", 14); return -1; }
    snprintf(o->base, sizeof o->base, "%s", base);
    o->kind = OA_APP_AUTHORIZE;
    const char *q = memchr(req->path, '?', req->path_len);
    size_t ql = q ? req->path_len - (size_t)(q + 1 - req->path) : 0;
    char err[200];
    if (ocd_oauth_parse_app_authorize(q ? q + 1 : "", ql, &o->az, err, sizeof err) != 0) {
        oa_page(c, 400, OCD_OAUTH_PAGE_REFUSED, NULL, NULL, NULL, err);
        ocd_nl_oa_req_free(o);
        return -1;
    }
    ocd_job *j = NULL;
    if (o->az.request[0]) {
        if ((j = ocd_job_new(OCD_JOB_OAUTH_POLL, c->conn_id))) j->oa_request = strdup(o->az.request);
    } else {
        uint64_t now = ocd_nl_now_ms();
        if (ocd_nl_oa_begin_rl && ocd_ratelimit_blocked(ocd_nl_oa_begin_rl, c->source, now)) {
            oa_page(c, 429, OCD_OAUTH_PAGE_REFUSED, NULL, NULL, NULL, "Too many requests from here: wait a minute and start again.");
            ocd_nl_oa_req_free(o);
            return -1;
        }
        if (ocd_nl_oa_begin_rl) ocd_ratelimit_record(ocd_nl_oa_begin_rl, c->source, now);
        if ((j = oa_begin_job(o, c->conn_id, c->source))) {
            j->oa_app = 1;
            j->oa_user_scope = strdup(o->az.user_scope);
        }
    }
    if (!j) { ocd_nl_http_reply(c, 500, "text/plain", "out of memory\n", 14); ocd_nl_oa_req_free(o); return -1; }
    c->oa = o;
    c->http_pending = 1;
    ocd_dbwriter_submit(dbw, j);
    return 0;
}

static void app_access_reply(conn *c, int status, const char *error) {
    ocd_mcp_buf b = { 0 };
    ocd_webapi_error(&b, error);
    oa_send(c, status, "application/json; charset=utf-8", &b, OA_JSON_HDRS);
    ocd_mcp_buf_free(&b);
}

static char *app_arg(const ocd_webapi_args *a, const char *name) {
    size_t n = 0;
    const char *v = ocd_webapi_get(a, name, &n);
    return v && n && n < 2048 ? strndup(v, n) : NULL;
}

/* HTTP Basic credentials (RFC 6749 §2.3.1): "Basic base64(id:secret)". An
 * app's id and secret are plain (a key and hex), so nothing in them is
 * encoded. 1 with both (heap), else 0. */
static int basic_client(const ocd_http_req *req, char **id, char **secret) {
    static const char BASIC[] = "basic ";
    const char *a = req->authorization;
    size_t al = req->authorization_len;
    *id = *secret = NULL;
    if (!a || al <= sizeof BASIC - 1 || al > 600 || strncasecmp(a, BASIC, sizeof BASIC - 1) != 0) return 0;
    a += sizeof BASIC - 1;
    al -= sizeof BASIC - 1;
    while (al && *a == ' ') { a++; al--; }
    unsigned char raw[450];
    size_t n = 0;
    if (mbedtls_base64_decode(raw, sizeof raw - 1, &n, (const unsigned char *)a, al) != 0) return 0;
    raw[n] = '\0';
    char *colon = memchr(raw, ':', n);
    int ok = colon && colon != (char *)raw && colon[1] != '\0' && strlen((char *)raw) == n;
    if (ok) {
        *colon = '\0';
        *id = strdup((char *)raw);
        *secret = strdup(colon + 1);
        if (!*id || !*secret) { free(*id); free(*secret); *id = *secret = NULL; ok = 0; }
    }
    memset(raw, 0, sizeof raw);
    return ok;
}

int ocd_nl_on_app_access(conn *c, const ocd_http_req *req, const ocd_webapi_args *args, ocd_dbwriter *dbw) {
    char *grant = app_arg(args, "grant_type");
    int refresh = grant && strcmp(grant, "refresh_token") == 0;
    if (grant && !refresh && strcmp(grant, "authorization_code") != 0) {
        free(grant);
        app_access_reply(c, 200, "invalid_grant_type");
        return -1;
    }
    free(grant);
    oa_req *o = calloc(1, sizeof *o);
    ocd_job *j = o ? ocd_job_new(OCD_JOB_APP_OAUTH_ACCESS, c->conn_id) : NULL;
    if (!j) { free(o); app_access_reply(c, 500, "internal_error"); return -1; }
    o->kind = OA_APP_ACCESS;
    /* The client: by HTTP Basic, as the convention prefers, or in the form. */
    if (!basic_client(req, &j->oa_client_id, &j->oa_client_secret)) {
        j->oa_client_id = app_arg(args, "client_id");
        j->oa_client_secret = app_arg(args, "client_secret");
    }
    if (refresh) j->oa_refresh = app_arg(args, "refresh_token");
    else {
        j->oa_code = app_arg(args, "code");
        j->oa_verifier = app_arg(args, "code_verifier");
        j->oa_redirect = app_arg(args, "redirect_uri");
    }
    if (!j->oa_client_id || (refresh ? !j->oa_refresh : !j->oa_code || (!j->oa_verifier && !j->oa_client_secret))) {
        ocd_job_free(j);
        free(o);
        app_access_reply(c, 200, "invalid_arguments");
        return -1;
    }
    c->oa = o;
    c->http_pending = 1;
    ocd_dbwriter_submit(dbw, j);
    return 0;
}

/* The writer's answer to an app's request: 1 when consumed. */
static int app_oa_result(int ep, conn **conns, conn *c, ocd_dbres *r) {
    oa_req *o = c->oa;
    if (r->type == OCD_RES_APP_OAUTH) {
        if (r->app_json) {
            ocd_mcp_buf b = { r->app_json, strlen(r->app_json), strlen(r->app_json) + 1, 0 };
            oa_send(c, 200, "application/json; charset=utf-8", &b, OA_JSON_HDRS);
            memset(r->app_json, 0, strlen(r->app_json));
        } else app_access_reply(c, 200, r->app_err && r->app_err[0] ? r->app_err : "internal_error");
        oa_done(ep, conns, c);
        return 1;
    }
    if (r->type == OCD_RES_OAUTH_PAGE) {
        int kind = app_page_kind(r->oa_page);
        if (kind == OCD_OAUTH_PAGE_APP_EXPIRED) {
            oa_page(c, 200, OCD_OAUTH_PAGE_APP_EXPIRED, NULL, NULL, NULL, NULL);
        } else {
            const char *request = r->oa_request ? r->oa_request : o->az.request;
            const char *code = r->oa_code ? r->oa_code : o->az.code;
            char reload[200];
            snprintf(reload, sizeof reload, OCD_APP_AUTHORIZE_PATH "?request=%s&code=%s", request, code);
            oa_page(c, 200, kind, r->oa_name, code, reload, NULL);
        }
        oa_done(ep, conns, c);
        return 1;
    }
    if (r->type == OCD_RES_OAUTH_ERR) {
        oa_page(c, 400, OCD_OAUTH_PAGE_REFUSED, NULL, NULL, NULL, r->oa_error && r->oa_error[0] ? r->oa_error : "The request was refused.");
        oa_done(ep, conns, c);
        return 1;
    }
    return 0;   /* a redirect: as a person's AI client's */
}

/* The writer's answer to a request a connection carries in `oa`: 1 when it is
 * consumed. */
int ocd_nl_oa_result(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c || !c->oa) return 0;
    oa_req *o = c->oa;
    if ((o->kind == OA_APP_AUTHORIZE || o->kind == OA_APP_ACCESS) && app_oa_result(ep, conns, c, r)) return 1;
    ocd_mcp_buf b = { 0 };
    switch (r->type) {
    case OCD_RES_OAUTH_PAGE: {
        if (r->oa_page != OCD_OAUTH_PAGE_PENDING) {
            oa_page(c, 200, OCD_OAUTH_PAGE_EXPIRED, NULL, NULL, NULL, NULL);
            oa_done(ep, conns, c);
            return 1;
        }
        const char *request = r->oa_request ? r->oa_request : o->az.request;
        const char *code = r->oa_code ? r->oa_code : o->az.code;
        char reload[200];
        snprintf(reload, sizeof reload, OCD_OAUTH_AUTHORIZE_PATH "?request=%s&code=%s", request, code);
        oa_page(c, 200, OCD_OAUTH_PAGE_PENDING, r->oa_name, code, reload, NULL);
        oa_done(ep, conns, c);
        return 1;
    }
    case OCD_RES_OAUTH_REDIRECT: {
        ocd_oauth_redirect(&b, r->oa_redirect ? r->oa_redirect : "", r->oa_code, r->oa_error, r->oa_state ? r->oa_state : "",
                          o->base);
        char loc[OCD_HTTP_HEAD_MAX - 160];
        if (b.p && !b.failed && b.len + 80 < sizeof loc) {
            snprintf(loc, sizeof loc, "Location: %s\r\nCache-Control: no-store\r\nReferrer-Policy: no-referrer\r\n", b.p);
            char hdr[OCD_HTTP_HEAD_MAX];
            size_t n = ocd_http_head_ex(hdr, sizeof hdr, 302, "text/plain", 0, loc);
            if (n) ocd_nl_out_append(c, (const uint8_t *)hdr, n);
            else oa_page(c, 500, OCD_OAUTH_PAGE_REFUSED, NULL, NULL, NULL, "The address to return to is too long.");
        } else {
            oa_page(c, 500, OCD_OAUTH_PAGE_REFUSED, NULL, NULL, NULL, "The address to return to is too long.");
        }
        ocd_mcp_buf_free(&b);
        oa_done(ep, conns, c);
        return 1;
    }
    case OCD_RES_OAUTH_NEED_FETCH:
        if (o->fetched || oa_fetch_start(dbw, c->conn_id, o->az.client_id) != 0) {
            oa_page(c, 503, OCD_OAUTH_PAGE_REFUSED, NULL, NULL, NULL, "The client's metadata document could not be fetched just now.");
            oa_done(ep, conns, c);
        }
        return 1;
    case OCD_RES_OAUTH_CLIENT:
        if (o->kind == OA_REGISTER) {
            ocd_oauth_client_meta meta;
            memset(&meta, 0, sizeof meta);
            snprintf(meta.name, sizeof meta.name, "%s", r->oa_name ? r->oa_name : "");
            for (const char *p = r->oa_uris ? r->oa_uris : ""; *p && meta.n_uris < OCD_OAUTH_URIS_MAX;) {
                const char *e = strchr(p, '\n');
                size_t n = e ? (size_t)(e - p) : strlen(p);
                snprintf(meta.uris[meta.n_uris++], sizeof meta.uris[0], "%.*s", (int)n, p);
                p = e ? e + 1 : p + n;
            }
            ocd_oauth_registered(&b, r->oa_client_id ? r->oa_client_id : "", &meta, ocd_nl_now_ms() / 1000);
            oa_json(c, 201, &b);
            ocd_mcp_buf_free(&b);
            oa_done(ep, conns, c);
            return 1;
        }
        {   /* a document stored: the request goes on, once */
            o->fetched = 1;
            ocd_job *j = oa_begin_job(o, c->conn_id, c->source);
            if (!j) { oa_page(c, 500, OCD_OAUTH_PAGE_REFUSED, NULL, NULL, NULL, "Out of memory."); oa_done(ep, conns, c); return 1; }
            ocd_dbwriter_submit(dbw, j);
        }
        return 1;
    case OCD_RES_OAUTH_TOKENS:
        ocd_oauth_token_json(&b, r->oa_access ? r->oa_access : "", r->oa_refresh ? r->oa_refresh : "",
                            OCD_OAUTH_ACCESS_TTL_MS / 1000);
        oa_json(c, 200, &b);
        ocd_mcp_buf_free(&b);
        oa_done(ep, conns, c);
        return 1;
    case OCD_RES_OAUTH_ERR:
        if (o->kind == OA_AUTHORIZE) {
            oa_page(c, 400, OCD_OAUTH_PAGE_REFUSED, NULL, NULL, NULL, r->oa_error && r->oa_error[0] ? r->oa_error : "The request was refused.");
        } else {
            const char *e = r->oa_error && r->oa_error[0] ? r->oa_error : "server_error";
            oa_json_error(c, strcmp(e, "server_error") == 0 ? 500 : 400, e, NULL);
        }
        oa_done(ep, conns, c);
        return 1;
    default:
        return 0;
    }
}
