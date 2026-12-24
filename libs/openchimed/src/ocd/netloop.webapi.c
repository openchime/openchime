/* The event loop (netloop.h): the HTTP API (docs/details/API.md, ARCH-123).
 *
 * `/api/<method>`, with POST and a form or JSON body, or GET and a query. The
 * caller is an agent holding a token: it is looked up by the writer, as over
 * MCP, then the method's scope checked, then its budget -- reads, searches
 * and posts each counted apart -- then the call goes to a reader
 * (OCD_JOB_WEBAPI) or the writer (OCD_JOB_WEBAPI_WRITE), whose answer comes
 * back as OCD_RES_WEBAPI; a write's own results follow it to their fan-out.
 * Every call, refused or not, is one audit row in MCP's family. */

#include "ocd/netloop.priv.h"
#include "ocd/webapi.h"

#define WA_TOKENS_MAX 1024u   /* budgets kept; the least recently used goes */

typedef struct wa_req {
    const ocd_webapi_method *m;
    char             name[64];       /* the method as asked, for an unknown one's audit */
    ocd_webapi_args  args;
    const char      *arg_error;      /* the request's arguments could not be read: this error */
    uint64_t         agent, token_id;
    char             scopes[1024];
    char             purpose[8];     /* the token's: "api" an agent's, "bot" or "app" an app's, "user" a person's */
    char             base[300];      /* "https://<host>" */
    char            *idem;           /* Idempotency-Key, if sent */
    char             limits[160];    /* the budget's headers, once taken */
    uint64_t         presence_of;    /* users.getPresence: whose */
    /* A file over HTTP (API.md §9): a download of file_id, or an upload. */
    int              file_op;
    uint64_t         file_id;
    const char      *action;         /* the audit row's, where it is not the method's */
    uint64_t         stream_len;     /* an upload: its body's declared length */
    uint8_t         *buf;            /* an upload: bytes come and not yet stored */
    size_t           blen, bcap;
    int              hold;           /* an upload: unread until its address is looked up */
    int              sent;           /* a download: all queued; the connection closes once written */
} wa_req;

enum { WA_FILE_GET = 1, WA_FILE_PUT = 2 };

/* One token's budgets: reads, searches, posts (REQ-354); and its posts' window (REQ-190). */
typedef struct { uint64_t token_id, used_ms; ocd_mcp_bucket b[3]; struct rate_win sends; } wa_tok;

static __thread wa_tok *g_toks;
static __thread size_t  g_ntoks;

void ocd_nl_webapi_reset(void) {
    free(g_toks);
    g_toks = NULL;
    g_ntoks = 0;
}

void ocd_nl_webapi_req_free(wa_req *w) {
    if (!w) return;
    ocd_webapi_args_free(&w->args);
    free(w->idem);
    free(w->buf);
    free(w);
}

static wa_tok *tok_of(uint64_t token_id, uint64_t now) {
    if (!g_toks && !(g_toks = calloc(WA_TOKENS_MAX, sizeof *g_toks))) return NULL;
    size_t lru = 0;
    for (size_t i = 0; i < g_ntoks; i++) {
        if (g_toks[i].token_id == token_id) { g_toks[i].used_ms = now; return &g_toks[i]; }
        if (g_toks[i].used_ms < g_toks[lru].used_ms) lru = i;
    }
    wa_tok *t = g_ntoks < WA_TOKENS_MAX ? &g_toks[g_ntoks++] : &g_toks[lru];
    memset(t, 0, sizeof *t);
    t->token_id = token_id;
    t->used_ms = now;
    return t;
}

/* Answer `body` with `status`, the budget's headers and `extra`, and close. */
static void wa_send(int ep, conn **conns, conn *c, int status, const char *body, size_t len, const char *extra) {
    static const char OOM[] = "{\"ok\":false,\"error\":\"internal_error\"}";
    if (!body) { body = OOM; len = sizeof OOM - 1; status = 500; }
#ifdef OC_TEST_SEAMS
    ocd_webapi_seam_answered(c->wa && c->wa->m ? c->wa->m->name : NULL, body, len);
#endif
    if (c->app_call) {
        /* An in-workspace app's call: its answer to the worker that waits. */
        ocd_nl_apprt_answer(c->conn_id, body, len);
        ocd_idmap_del(&ocd_nl_by_id, c->conn_id);
        ocd_nl_webapi_req_free(c->wa);
        free(c);
        return;
    }
    char hdrs[400];
    snprintf(hdrs, sizeof hdrs, "Cache-Control: no-store\r\n%s%s", c->wa ? c->wa->limits : "", extra ? extra : "");
    char head[OCD_HTTP_HEAD_MAX];
    size_t n = ocd_http_head_ex(head, sizeof head, status, "application/json; charset=utf-8", len, hdrs);
    if (n) {
        ocd_nl_out_append(c, (const uint8_t *)head, n);
        ocd_nl_out_append(c, (const uint8_t *)body, len);
    }
    if (ep < 0) return;                               /* answered as the request came in: the caller closes */
    ocd_nl_flush_out(c);
    ocd_nl_conn_close(ep, conns, c->fd);
}

static void wa_send_buf(int ep, conn **conns, conn *c, int status, ocd_mcp_buf *b, const char *extra) {
    if (b->failed || !b->p) wa_send(ep, conns, c, 500, NULL, 0, extra);
    else wa_send(ep, conns, c, status, b->p, b->len, extra);
    ocd_mcp_buf_free(b);
}

/* One audit row (MCP's family; OCD_AUDIT_SECURITY for a refused token): the
 * method as "api.<method>", the conversation, the outcome; `detail` names ids,
 * counts or an error code, never text, a query or a token. Fire and forget. */
static void wa_audit(ocd_dbwriter *dbw, int family, const wa_req *w, int ok, const char *target, const char *detail) {
    ocd_job *j = ocd_job_new(OCD_JOB_MCP_AUDIT, 0);
    if (!j) return;
    char action[96];
    snprintf(action, sizeof action, "api.%s", w && w->action ? w->action : w && w->m ? w->m->name : w && w->name[0] ? w->name : "auth_failed");
    j->user_id = w ? w->agent : 0;
    j->token_id = w ? w->token_id : 0;
    j->mcp_family = family;
    j->mcp_outcome = (uint8_t)(ok ? 1 : 0);
    j->mcp_action = strdup(action);
    j->mcp_target = target && target[0] ? strdup(target) : NULL;
    j->mcp_detail = detail && detail[0] ? strdup(detail) : NULL;
    ocd_dbwriter_submit(dbw, j);
}

/* Refused with `error` (answered 200, as the convention does), audited. */
static void wa_refuse(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, const char *error) {
    ocd_mcp_buf b = { 0 };
    ocd_webapi_error(&b, error);
    char d[80];
    snprintf(d, sizeof d, "error=%s", error);
    wa_audit(dbw, OCD_AUDIT_MCP, c->wa, 0, NULL, d);
    wa_send_buf(ep, conns, c, 200, &b, NULL);
}

static void wa_invalid_auth(int ep, conn **conns, conn *c) {
    ocd_mcp_buf b = { 0 };
    ocd_webapi_error(&b, "invalid_auth");
    wa_send_buf(ep, conns, c, 200, &b, NULL);
}

/* --- files over HTTP (API.md §9) ------------------------------------------- */

/* An upload's answer, plain text as the convention's upload address gives
 * one ("OK - <bytes>"), and the connection closed. */
static void wa_plain(int ep, conn **conns, conn *c, int status, const char *text) {
    char head[OCD_HTTP_HEAD_MAX];
    size_t len = strlen(text);
    size_t n = ocd_http_head_ex(head, sizeof head, status, "text/plain; charset=utf-8", len, "Cache-Control: no-store\r\n");
    if (n) {
        ocd_nl_out_append(c, (const uint8_t *)head, n);
        ocd_nl_out_append(c, (const uint8_t *)text, len);
    }
    if (ep < 0) return;
    ocd_nl_flush_out(c);
    ocd_nl_conn_close(ep, conns, c->fd);
}

int ocd_nl_webapi_hold(const conn *c) { return c->wa && c->wa->hold; }

int ocd_nl_webapi_sent(const conn *c) { return c->wa && c->wa->sent && !ocd_nl_pending_out(c); }

/* POST /api/file/upload/<ticket>: the address is looked up (and taken) by
 * the writer while the body waits unread; then its bytes go to the store as
 * a client's do, in pieces, the connection unread while each is stored. */
static int wa_on_upload(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw) {
    wa_req *w = calloc(1, sizeof *w);
    if (!w) { wa_plain(-1, NULL, c, 500, "internal_error"); return -1; }
    c->wa = w;
    w->file_op = WA_FILE_PUT;
    w->action = "files.upload";
    const char *t = req->path + sizeof OCD_WEBAPI_UPLOAD_PATH - 1;
    size_t tl = req->path_len - (sizeof OCD_WEBAPI_UPLOAD_PATH - 1), k = 0;
    while (k < tl && t[k] != '?') k++;
    if (k != OCD_WEBAPI_TICKET_LEN) { wa_plain(-1, NULL, c, 404, "invalid upload address"); return -1; }
    if (!req->content_length) { wa_plain(-1, NULL, c, 400, "no file"); return -1; }
    if (ocd_storage_must_refuse(&ocd_nl_sstat, &ocd_nl_spol)) { wa_plain(-1, NULL, c, 507, "storage_full"); return -1; }
    w->stream_len = req->content_length;
    ocd_job *j = ocd_job_new(OCD_JOB_WEBAPI_UPLOAD, c->conn_id);
    if (!j || !(j->token = strndup(t, k))) { ocd_job_free(j); wa_plain(-1, NULL, c, 500, "internal_error"); return -1; }
    j->token_len = k;
    w->hold = 1;
    c->http_pending = 1;
    ocd_nl_xfer_submit(dbw, &c->xfer, j);
    return 0;
}

/* GET /api/file/F<id>: which file. The token, scope and budget are then a
 * files.info's; the file is looked up as a client's download is. */
static void wa_file_path(wa_req *w, const ocd_http_req *req) {
    const char *p = req->path + sizeof OCD_WEBAPI_FILE_PATH - 1;
    size_t n = req->path_len - (sizeof OCD_WEBAPI_FILE_PATH - 1), i = 1;
    uint64_t id = 0;
    w->file_op = WA_FILE_GET;
    w->action = "files.download";
    w->m = ocd_webapi_method_find("files.info", 10);
    if (!n || p[0] != 'F') return;
    for (; i < n && p[i] != '?'; i++) {
        if (p[i] < '0' || p[i] > '9' || id > (UINT64_MAX - 9u) / 10u) return;
        id = id * 10u + (uint64_t)(p[i] - '0');
    }
    w->file_id = i > 1 ? id : 0;
}

static void wa_download_begin(int ep, conn **conns, ocd_dbwriter *dbw, conn *c) {
    wa_req *w = c->wa;
    if (!w->file_id || c->xfer.state != XFER_NONE) {
        wa_audit(dbw, OCD_AUDIT_MCP, w, 0, NULL, "error=file_not_found");
        wa_send(ep, conns, c, 404, "{\"ok\":false,\"error\":\"file_not_found\"}", 37, NULL);
        return;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_ATTACH_LOOKUP, c->conn_id);
    if (!j) { wa_send(ep, conns, c, 500, NULL, 0, NULL); return; }
    j->user_id = w->agent;
    j->attachment_id = w->file_id;
    j->wa_method = (uint16_t)OCD_WA_FILES_INFO;   /* an agent's: its memberships narrow it */
    ocd_nl_xfer_submit(dbw, &c->xfer, j);
    c->xfer.state = XFER_DOWN_AWAIT_LOOKUP;
    c->xfer.attachment_id = w->file_id;
}

/* The upload's next step, when nothing is out: a piece to store, or, all
 * stored, the commit. */
static int wa_up_pump(conn *c) {
    conn_xfer *x = &c->xfer;
    wa_req *w = c->wa;
    if (x->state != XFER_UP_ACTIVE || x->in_flight) return 0;
    uint64_t left = x->declared_size - x->received;
    if (w->blen && (w->blen >= OCW_ATTACH_CHUNK_SIZE || w->blen >= left)) {
        size_t n = w->blen < OCW_ATTACH_CHUNK_SIZE ? w->blen : OCW_ATTACH_CHUNK_SIZE;
        ocd_xfer_job *wj = ocd_xfer_job_new(OCD_XFER_WRITE, c->conn_id);
        if (!wj || !(wj->data = malloc(n))) { ocd_xfer_job_free(wj); return -1; }
        memcpy(wj->data, w->buf, n);
        memmove(w->buf, w->buf + n, w->blen - n);
        w->blen -= n;
        wj->len = n;
        wj->bw = x->bw;
        wj->attachment_id = x->attachment_id;
        wj->sha = x->sha;
        x->sha = NULL;
        x->in_flight = 1;
        ocd_xferpool_submit(ocd_nl_xfers, wj);
        return 0;
    }
    if (left || w->blen) return 0;
    if (!x->sha) return -1;
    mbedtls_sha256_finish(x->sha, x->digest);
    mbedtls_sha256_free(x->sha); free(x->sha); x->sha = NULL;
    ocd_xfer_job *cj = ocd_xfer_job_new(OCD_XFER_COMMIT, c->conn_id);
    if (!cj) return -1;
    cj->bw = x->bw;
    x->bw = NULL;
    cj->attachment_id = x->attachment_id;
    x->state = XFER_UP_AWAIT_COMMIT;
    x->in_flight = 1;
    ocd_xferpool_submit(ocd_nl_xfers, cj);
    return 0;
}

int ocd_nl_webapi_body(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, const uint8_t *data, size_t len) {
    (void)ep; (void)conns; (void)dbw;
    wa_req *w = c->wa;
    if (w->file_op != WA_FILE_PUT) return -1;
    if (w->blen + len > w->bcap) {
        size_t nc = w->bcap ? w->bcap : OCW_ATTACH_CHUNK_SIZE;
        while (nc < w->blen + len) nc *= 2;
        uint8_t *g = realloc(w->buf, nc);
        if (!g) return -1;
        w->buf = g;
        w->bcap = nc;
    }
    memcpy(w->buf + w->blen, data, len);
    w->blen += len;
    return wa_up_pump(c);
}

/* The writer's answer about an upload's address: open the store for it, or refuse. */
static void wa_upload_found(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, const ocd_dbres *r) {
    wa_req *w = c->wa;
    conn_xfer *x = &c->xfer;
    w->hold = 0;
    if (r->err_code) {
        wa_audit(dbw, OCD_AUDIT_MCP, w, 0, NULL, "error=invalid_upload");
        wa_plain(ep, conns, c, 404, "invalid upload address");
        return;
    }
    w->agent = r->user_id;
    w->token_id = r->message_id;
    if (w->stream_len != r->att_size) {
        wa_audit(dbw, OCD_AUDIT_MCP, w, 0, NULL, "error=length_mismatch");
        wa_plain(ep, conns, c, 400, "the file is not the length given");
        return;
    }
    ocd_xfer_job *j = ocd_xfer_job_new(OCD_XFER_OPEN_W, c->conn_id);
    if (!j || !(j->key = strdup(r->storage_key))) {
        ocd_xfer_job_free(j);
        wa_plain(ep, conns, c, 500, "internal_error");
        return;
    }
    j->size_hint = r->att_size;
    j->attachment_id = r->attachment_id;
    j->held = ocd_nl_dlp_on();                   /* held from the store until its check allows it */
    free(x->up_key); free(x->up_name); free(x->up_mime);
    x->up_key = strdup(r->storage_key);
    x->up_name = strdup(r->filename ? r->filename : "");
    x->up_mime = strdup(r->mime ? r->mime : "");
    x->up_channel = 0;                           /* not shared yet: completeUploadExternal shares it */
    x->attachment_id = r->attachment_id;
    x->declared_size = r->att_size;
    x->received = 0;
    x->state = XFER_UP_AWAIT_OPEN;
    x->in_flight = 1;
    ocd_xferpool_submit(ocd_nl_xfers, j);
    ocd_nl_update_interest(ep, c);
}

/* A file's lookup refused, a download's or an upload's finalize. */
static void wa_file_refused(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, uint16_t code) {
    wa_req *w = c->wa;
    ocd_nl_xfer_reset(&c->xfer);
    if (w->file_op == WA_FILE_GET) {
        const char *e = code == OCW_ERR_ATTACHMENT_GONE ? "file_deleted" : "file_not_found";
        char body[64], d[40];
        int n = snprintf(body, sizeof body, "{\"ok\":false,\"error\":\"%s\"}", e);
        snprintf(d, sizeof d, "error=%s", e);
        wa_audit(dbw, OCD_AUDIT_MCP, w, 0, NULL, d);
        wa_send(ep, conns, c, 404, body, (size_t)n, NULL);
        return;
    }
    wa_audit(dbw, OCD_AUDIT_MCP, w, 0, NULL, "error=upload_failed");
    wa_plain(ep, conns, c, code == OCW_ERR_TRANSFER_PROTOCOL ? 400 : 500, "upload failed");
}

void ocd_nl_webapi_uploaded(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, uint64_t attachment_id, uint64_t size) {
    char d[80], text[48];
    snprintf(d, sizeof d, "file=%llu size=%llu", (unsigned long long)attachment_id, (unsigned long long)size);
    wa_audit(dbw, OCD_AUDIT_MCP, c->wa, 1, NULL, d);
    snprintf(text, sizeof text, "OK - %llu", (unsigned long long)size);
    wa_plain(ep, conns, c, 200, text);
}

void ocd_nl_webapi_upload_refused(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, int blocked, const char *reason) {
    const char *code = blocked ? "content_blocked" : "content_check_unavailable";
    char d[48], text[600];
    snprintf(d, sizeof d, "error=%s", code);
    wa_audit(dbw, OCD_AUDIT_MCP, c->wa, 0, NULL, d);
    if (blocked && reason && reason[0]) snprintf(text, sizeof text, "%s: %s", code, reason);
    else snprintf(text, sizeof text, "%s", code);
    wa_plain(ep, conns, c, blocked ? 403 : 503, text);
}

/* The download's next step: a piece read, or, all sent, the end. */
void ocd_nl_webapi_pump(conn *c) {
    conn_xfer *x = &c->xfer;
    if (!c->wa || c->wa->file_op != WA_FILE_GET || x->state != XFER_DOWN_ACTIVE || x->in_flight) return;
    if (!x->remaining) {
        if (x->br) {
            ocd_xfer_job *cl = ocd_xfer_job_new(OCD_XFER_CLOSE, 0);
            if (cl) { cl->br = x->br; ocd_xferpool_submit(ocd_nl_xfers, cl); }
            x->br = NULL;
        }
        ocd_nl_xfer_reset(x);
        c->wa->sent = 1;
        return;
    }
    if (ocd_nl_pending_out(c) >= DOWNLOAD_SOFT_CAP) return;   /* resumed by WRITTEN */
    size_t want = x->remaining < OCW_ATTACH_CHUNK_SIZE ? (size_t)x->remaining : OCW_ATTACH_CHUNK_SIZE;
    ocd_xfer_job *j = ocd_xfer_job_new(OCD_XFER_READ, c->conn_id);
    if (!j || !(j->data = malloc(want))) { ocd_xfer_job_free(j); return; }
    j->br = x->br;
    j->attachment_id = x->attachment_id;
    j->len = want;
    x->in_flight = 1;
    ocd_xferpool_submit(ocd_nl_xfers, j);
}

/* A file's header line's name: printable ASCII, quotes and backslashes made safe. */
static void wa_disposition(char *out, size_t cap, const char *name) {
    size_t o = (size_t)snprintf(out, cap, "Content-Disposition: attachment; filename=\"");
    for (const char *p = name ? name : ""; *p && o + 6 < cap; p++)
        out[o++] = (*p >= 0x20 && *p < 0x7f && *p != '"' && *p != '\\') ? *p : '_';
    snprintf(out + o, cap - o, "\"\r\n");
}

int ocd_nl_webapi_xfer(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, ocd_xfer_job *j) {
    wa_req *w = c->wa;
    conn_xfer *x = &c->xfer;
    if (!w->file_op) return 0;
    int fd = c->fd;
    switch (j->op) {
    case OCD_XFER_OPEN_W:
        if (j->rc != 0 || !j->bw || x->state != XFER_UP_AWAIT_OPEN) {
            if (j->bw) {
                ocd_xfer_job *ab = ocd_xfer_job_new(OCD_XFER_ABORT, 0);
                if (ab) { ab->bw = j->bw; ocd_xferpool_submit(ocd_nl_xfers, ab); }
            }
            wa_file_refused(ep, conns, dbw, c, OCW_ERR_INTERNAL);
            return 1;
        }
        x->bw = j->bw;
        if (!(x->sha = malloc(sizeof *x->sha))) { wa_file_refused(ep, conns, dbw, c, OCW_ERR_INTERNAL); return 1; }
        mbedtls_sha256_init(x->sha);
        mbedtls_sha256_starts(x->sha, 0);
        x->state = XFER_UP_ACTIVE;
        if (wa_up_pump(c) != 0) { wa_file_refused(ep, conns, dbw, c, OCW_ERR_INTERNAL); return 1; }
        break;
    case OCD_XFER_WRITE:
        if (j->rc != 0 || x->state != XFER_UP_ACTIVE) { wa_file_refused(ep, conns, dbw, c, OCW_ERR_INTERNAL); return 1; }
        x->sha = j->sha;
        j->sha = NULL;
        x->received += j->len;
        if (wa_up_pump(c) != 0) { wa_file_refused(ep, conns, dbw, c, OCW_ERR_INTERNAL); return 1; }
        break;
    case OCD_XFER_COMMIT: {
        if (j->rc != 0 || x->state != XFER_UP_AWAIT_COMMIT) { wa_file_refused(ep, conns, dbw, c, OCW_ERR_INTERNAL); return 1; }
        ocd_job *fj = ocd_job_new(OCD_JOB_ATTACH_FINALIZE, c->conn_id);
        if (!fj) { wa_file_refused(ep, conns, dbw, c, OCW_ERR_INTERNAL); return 1; }
        fj->user_id = w->agent;
        fj->attachment_id = x->attachment_id;
        fj->att_size = x->received;
        memcpy(fj->att_sha256, x->digest, 32);
        x->state = XFER_UP_AWAIT_FINAL;
        /* Its content checked first, when DLP is on (DLP.md). */
        if (!ocd_nl_dlp_upload(ep, conns, dbw, c, fj)) ocd_nl_xfer_submit(dbw, x, fj);
        break;
    }
    case OCD_XFER_OPEN_R: {
        if (j->rc != 0 || !j->br || x->state != XFER_DOWN_AWAIT_OPEN) {
            if (j->br) {
                ocd_xfer_job *cl = ocd_xfer_job_new(OCD_XFER_CLOSE, 0);
                if (cl) { cl->br = j->br; ocd_xferpool_submit(ocd_nl_xfers, cl); }
            }
            wa_file_refused(ep, conns, dbw, c, j->rc == OCD_XFER_GONE ? OCW_ERR_ATTACHMENT_GONE : OCW_ERR_INTERNAL);
            return 1;
        }
        x->br = j->br;
        x->state = XFER_DOWN_ACTIVE;
        char extra[400], d[48];
        size_t n = (size_t)snprintf(extra, sizeof extra, "Cache-Control: private, no-store\r\nX-Content-Type-Options: nosniff\r\n");
        wa_disposition(extra + n, sizeof extra - n, x->dl_filename);
        char head[OCD_HTTP_HEAD_MAX];
        size_t hl = ocd_http_head_ex(head, sizeof head, 200, x->dl_mime && x->dl_mime[0] ? x->dl_mime : "application/octet-stream",
                                     (size_t)x->remaining, extra);
        if (!hl || ocd_nl_out_append(c, (const uint8_t *)head, hl) != 0) { ocd_nl_conn_close(ep, conns, fd); return 1; }
        snprintf(d, sizeof d, "file=%llu", (unsigned long long)x->attachment_id);
        wa_audit(dbw, OCD_AUDIT_MCP, w, 1, NULL, d);
        ocd_nl_webapi_pump(c);
        break;
    }
    case OCD_XFER_READ:
        /* Its head is sent: a failure now can only end the connection short. */
        if (j->rc != 0 || j->len == 0 || x->state != XFER_DOWN_ACTIVE) { ocd_nl_conn_close(ep, conns, fd); return 1; }
        if (ocd_nl_out_append(c, j->data, j->len) != 0) { ocd_nl_conn_close(ep, conns, fd); return 1; }
        x->remaining -= (uint64_t)j->len;
        ocd_nl_webapi_pump(c);
        break;
    default:
        return 0;
    }
    if (!conns[fd]) return 1;
    if (ocd_nl_flush_out(c) < 0) { ocd_nl_conn_close(ep, conns, fd); return 1; }
    if (ocd_nl_webapi_sent(c)) { ocd_nl_conn_close(ep, conns, fd); return 1; }
    ocd_nl_update_interest(ep, c);
    return 1;
}

int ocd_nl_on_webapi(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw) {
    if (req->path_len > sizeof OCD_WEBAPI_UPLOAD_PATH - 1 &&
        memcmp(req->path, OCD_WEBAPI_UPLOAD_PATH, sizeof OCD_WEBAPI_UPLOAD_PATH - 1) == 0)
        return wa_on_upload(c, req, dbw);
    wa_req *w = calloc(1, sizeof *w);
    if (!w) { wa_send(-1, NULL, c, 500, NULL, 0, NULL); return -1; }
    const char *name = req->path + sizeof OCD_WEBAPI_PREFIX - 1;
    size_t plen = req->path_len - (sizeof OCD_WEBAPI_PREFIX - 1), nlen = 0;
    while (nlen < plen && name[nlen] != '?') nlen++;
    const char *query = nlen < plen ? name + nlen + 1 : NULL;
    size_t qlen = query ? plen - nlen - 1 : 0;
    w->m = ocd_webapi_method_find(name, nlen);
    if (req->path_len >= sizeof OCD_WEBAPI_FILE_PATH - 1 &&
        memcmp(req->path, OCD_WEBAPI_FILE_PATH, sizeof OCD_WEBAPI_FILE_PATH - 1) == 0)
        wa_file_path(w, req);
    /* An unknown name is kept for its audit row only as the table spells names. */
    size_t k = 0;
    for (; k < nlen && k < sizeof w->name - 1; k++) {
        char ch = name[k];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '.')) break;
    }
    if (k == nlen && nlen < sizeof w->name) { memcpy(w->name, name, nlen); w->name[nlen] = '\0'; }
    else snprintf(w->name, sizeof w->name, "unknown");
    if (ocd_webapi_args_read(query, qlen, req->body, req->body_len, req->is_json, req->is_form, &w->args) != 0)
        w->arg_error = req->is_json ? "invalid_json" : req->is_form || !req->body_len ? "invalid_form_data" : "invalid_post_type";
    if (ocd_oauth_base(req->host, req->host_len, w->base, sizeof w->base) != 0) w->base[0] = '\0';
    /* oauth.v2.access is a service's, holding no token yet (APPS.md §9.2). */
    if (nlen == sizeof OCD_APP_ACCESS_METHOD - 1 && memcmp(name, OCD_APP_ACCESS_METHOD, nlen) == 0 && !w->arg_error) {
        int rc = ocd_nl_on_app_access(c, req, &w->args, dbw);
        ocd_nl_webapi_req_free(w);
        return rc;
    }
    if (req->idem_key_len) {
        if (req->idem_key_len > 255) w->arg_error = "invalid_arguments";
        else if ((w->idem = malloc(req->idem_key_len + 1))) {
            memcpy(w->idem, req->idem_key, req->idem_key_len);
            w->idem[req->idem_key_len] = '\0';
        }
    }
    c->wa = w;
    uint64_t now = ocd_nl_now_ms();
    if (ocd_nl_mcp_fail_rl && ocd_ratelimit_blocked(ocd_nl_mcp_fail_rl, c->source, now)) {
        ocd_mcp_buf b = { 0 };
        ocd_webapi_error(&b, "ratelimited");
        wa_send_buf(-1, NULL, c, 429, &b, "Retry-After: 60\r\n");
        return -1;
    }
    const char *a = NULL;
    size_t al = 0;
    /* An agent's, a bot's or an app's token opens the API, and an app's user
     * token: a person's session, or the access token a person's AI client
     * holds, is refused as an unknown token is. */
    if (!ocd_nl_bearer(req, &a, &al) || ocd_oauth_token_of(a, al) == OCD_OAUTH_TOKEN_PERSON) {
        if (ocd_nl_mcp_fail_rl) ocd_ratelimit_record(ocd_nl_mcp_fail_rl, c->source, now);
        wa_audit(dbw, OCD_AUDIT_SECURITY, NULL, 0, NULL, "api");
        wa_invalid_auth(-1, NULL, c);
        return -1;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_TOKEN_LOOKUP, c->conn_id);
    if (!j || !(j->token = malloc(al + 1))) { ocd_job_free(j); wa_send(-1, NULL, c, 500, NULL, 0, NULL); return -1; }
    memcpy(j->token, a, al);
    j->token[al] = '\0';
    j->token_len = al;
    j->token_from = strdup(c->source);
    c->http_pending = 1;
    ocd_dbwriter_submit(dbw, j);
    return 0;
}

/* The budget a method counts against: its index, the limit a minute. */
static int bucket_of(const ocd_webapi_method *m, unsigned *per_minute) {
    const ocd_config *cfg = ocd_config_get();
    switch (m ? m->bucket : OCD_WEBAPI_FREE) {
    case OCD_WEBAPI_SEARCH: *per_minute = (unsigned)cfg->api.searches; return 1;
    case OCD_WEBAPI_POST:   *per_minute = (unsigned)cfg->api.posts;    return 2;
    default:                *per_minute = (unsigned)cfg->api.reads;    return 0;
    }
}

/* Take the call from its budget; a free method takes nothing but is told the
 * reads'. Writes the headers into w->limits. 0, or the seconds to wait. */
static unsigned take_budget(conn *c, wa_req *w) {
    uint64_t now = ocd_nl_now_ms();
    wa_tok *t = tok_of(w->token_id, now);
    if (!t) return 1;
    unsigned per = 0;
    int i = bucket_of(w->m, &per);
    unsigned cost = w->m && w->m->bucket != OCD_WEBAPI_FREE ? 1 : 0;
    unsigned wait = ocd_mcp_bucket_take(&t->b[i], now, cost, per, per);
    /* A message posted is also one of the agent's sends, as a client's is (REQ-190). */
    if (!wait && w->m && (w->m->id == OCD_WA_CHAT_POST || w->m->id == OCD_WA_CHAT_ME) && c->send_rate_max &&
        !ocd_nl_win_ok(&t->sends, c->send_rate_max, SEND_RATE_WINDOW_MS))
        wait = (unsigned)(SEND_RATE_WINDOW_MS / 1000);
    double level = t->b[i].level < 0 ? 0 : t->b[i].level;
    unsigned reset = (unsigned)(((double)per - level) * 60.0 / per + 0.999999);
    ocd_webapi_limit_headers(w->limits, sizeof w->limits, per, (unsigned)level, reset);
    return wait;
}

/* Signed in: the method, its scope, its budget; then to a reader or the writer. */
static void wa_dispatch(int ep, conn **conns, ocd_dbwriter *dbw, conn *c) {
    wa_req *w = c->wa;
    unsigned wait = take_budget(c, w);
    if (wait) {
        ocd_mcp_buf b = { 0 };
        char extra[48];
        snprintf(extra, sizeof extra, "Retry-After: %u\r\n", wait);
        ocd_webapi_error(&b, "ratelimited");
        wa_audit(dbw, OCD_AUDIT_MCP, w, 0, NULL, "error=ratelimited");
        wa_send_buf(ep, conns, c, 429, &b, extra);
        return;
    }
    if (!w->m) { wa_refuse(ep, conns, dbw, c, "unknown_method"); return; }
    if (w->arg_error) { wa_refuse(ep, conns, dbw, c, w->arg_error); return; }
    /* An app-level token opens a Socket Mode connection and calls nothing
     * else, and nothing else opens one; opening and joining conversations is
     * a bot's (docs/details/APPS.md §4, §5.4). */
    int bot = strcmp(w->purpose, "bot") == 0, app_level = strcmp(w->purpose, "app") == 0,
        user = strcmp(w->purpose, "user") == 0;
    /* A user token calls what acts for its person and nothing else; those a
     * bot's token may not call, as the convention has it (API.md §2). */
    int for_user = ocd_webapi_user_token_ok(w->m->id);
    if (app_level != ocd_webapi_app_level_only(w->m->id) || (ocd_webapi_bot_only(w->m->id) && !bot) ||
        (user && !for_user) || (bot && for_user && ocd_webapi_person_only(w->m->id)) ||
        (!user && ocd_webapi_user_token_only(w->m->id))) {
        wa_refuse(ep, conns, dbw, c, "not_allowed_token_type");
        return;
    }
    /* A method of two scopes (public and private channels) needs one of them
     * here; which one the conversation asks for is the job's to check. */
    const char *s = w->m->scope, *sp = w->m->scope_private, *dim = NULL, *dmp = NULL;
    /* A bot reads its DMs by the DM scopes instead. */
    int dm_ok = bot && ocd_webapi_dm_scopes(w->m->id, &dim, &dmp) &&
                (ocw_scopes_has(w->scopes, dim) || ocw_scopes_has(w->scopes, dmp));
    if (s && !dm_ok && !ocw_scopes_has(w->scopes, s) && !(sp && ocw_scopes_has(w->scopes, sp))) {
        ocd_mcp_buf b = { 0 };
        char needed[96];
        snprintf(needed, sizeof needed, "%s%s%s", s, sp ? "," : "", sp ? sp : "");
        ocd_webapi_missing_scope(&b, needed, w->scopes);
        wa_audit(dbw, OCD_AUDIT_MCP, w, 0, NULL, "error=missing_scope");
        wa_send_buf(ep, conns, c, 200, &b, NULL);
        return;
    }
    if (w->m->id == OCD_WA_API_TEST) {
        /* Asks nothing of the database: its arguments, back. */
        ocd_mcp_buf b = { 0 };
        ocd_webapi_open(&b);
        const char *e = ocd_webapi_get(&w->args, "error", NULL);
        if (e) { ocd_mcp_buf_free(&b); ocd_webapi_error(&b, e); }
        else {
            ocd_mcp_put(&b, ",\"args\":{");
            for (size_t i = 0; i < w->args.n; i++) {
                if (i) ocd_mcp_put(&b, ",");
                ocd_mcp_put_str(&b, w->args.a[i].name, strlen(w->args.a[i].name));
                ocd_mcp_put(&b, ":");
                ocd_mcp_put_str(&b, w->args.a[i].value, w->args.a[i].value_len);
            }
            ocd_mcp_put(&b, "}");
            ocd_webapi_close(&b);
        }
        wa_audit(dbw, OCD_AUDIT_MCP, w, !e, NULL, e ? "error=api_test" : NULL);
        wa_send_buf(ep, conns, c, 200, &b, NULL);
        return;
    }
    if (w->m->bucket == OCD_WEBAPI_POST && !ocd_nl_demo_ok(OCD_DL_MESSAGE, w->agent)) {
        wa_refuse(ep, conns, dbw, c, "restricted_action");
        return;
    }
    if (w->file_op == WA_FILE_GET) { wa_download_begin(ep, conns, dbw, c); return; }
    if (w->m->id == OCD_WA_FILES_UPLOAD_URL) {
        /* Held to the attachment limits before a byte moves, as a client's
         * upload is at its declaration. */
        uint64_t len = 0;
        if (ocd_webapi_arg_u64(&w->args, "length", &len) == 0) {
            if (len > ocd_nl_max_attach) { wa_refuse(ep, conns, dbw, c, "file_too_large"); return; }
            if (ocd_nl_demo_limits && (len > OCD_DEMO_MAX_UPLOAD || !ocd_nl_demo_ok(OCD_DL_UPLOAD, w->agent))) {
                wa_refuse(ep, conns, dbw, c, "restricted_action");
                return;
            }
            if (ocd_storage_must_refuse(&ocd_nl_sstat, &ocd_nl_spol)) { wa_refuse(ep, conns, dbw, c, "storage_full"); return; }
        }
    }
    /* A modal opened or pushed: its trigger_id, made for this bot, taken
     * here, where triggers live, and refused here as the convention names
     * why: unknown, too late, or used already. None given is the writer's
     * invalid_arguments. */
    uint64_t trigger_user = 0;
    if (w->m->id == OCD_WA_VIEWS_OPEN || w->m->id == OCD_WA_VIEWS_PUSH) {
        const char *tid = ocd_webapi_get(&w->args, "trigger_id", NULL);
        int tr = tid ? ocd_nl_trigger_take(tid, w->agent, &trigger_user) : 0;
        if (tr != 0) {
            wa_refuse(ep, conns, dbw, c, tr == OCD_NL_TRIGGER_EXCHANGED ? "exchanged_trigger_id"
                                         : tr == OCD_NL_TRIGGER_EXPIRED ? "expired_trigger_id" : "invalid_trigger_id");
            return;
        }
    }
    if (w->m->id == OCD_WA_USERS_PRESENCE &&
        ocd_webapi_arg_id(&w->args, "user", 'U', &w->presence_of) == 1)
        w->presence_of = w->agent;
    /* Held to the arguments the method declares (webapi.h): a required one
     * absent, or one not of its form, answered as the method would. */
    const char *bad = ocd_webapi_args_check(w->m, &w->args, NULL);
    if (bad) { wa_refuse(ep, conns, dbw, c, bad); return; }
    if (w->m->id == OCD_WA_USERS_SET_PRESENCE) {
        /* Presence lives here, with the connections that make it: set on
         * each of the caller's as its own SET_PRESENCE would, then told. */
        const char *pr = ocd_webapi_get(&w->args, "presence", NULL);
        int away = pr && !strcmp(pr, "away");
        if (!away && !(pr && !strcmp(pr, "auto"))) { wa_refuse(ep, conns, dbw, c, "invalid_presence"); return; }
        ocd_nl_presence_set_user(ep, conns, w->agent, away ? OCW_PRESENCE_AWAY : OCW_PRESENCE_ONLINE);
        ocd_mcp_buf b = { 0 };
        ocd_webapi_open(&b);
        ocd_webapi_close(&b);
        wa_audit(dbw, OCD_AUDIT_MCP, w, 1, NULL, away ? "presence=away" : "presence=auto");
        wa_send_buf(ep, conns, c, 200, &b, NULL);
        return;
    }
    ocd_job *j = ocd_job_new(w->m->bucket == OCD_WEBAPI_POST ? OCD_JOB_WEBAPI_WRITE : OCD_JOB_WEBAPI, c->conn_id);
    ocd_webapi_args *args = j ? malloc(sizeof *args) : NULL;
    if (!args) { ocd_job_free(j); wa_send(ep, conns, c, 500, NULL, 0, NULL); return; }
    *args = w->args;                                  /* moved: the job frees them */
    memset(&w->args, 0, sizeof w->args);
    j->wa_args = args;
    j->wa_method = (uint16_t)w->m->id;
    j->user_id = w->agent;
    j->token_id = w->token_id;
    j->wa_scopes = strdup(w->scopes);
    j->wa_bot = (uint8_t)bot;
    j->wa_user = (uint8_t)user;
    j->wa_base = strdup(w->base);
    j->target_user_id = trigger_user;
    if (w->idem) j->wa_idem = strdup(w->idem);
    /* A message's text is checked as a client's is (the content check, when
     * one is set), its channel named so the check knows where it goes. */
    ocd_webapi_method_id id = w->m->id;
    if (id == OCD_WA_CHAT_POST || id == OCD_WA_CHAT_UPDATE || id == OCD_WA_CHAT_SCHEDULE || id == OCD_WA_FILES_COMPLETE ||
        id == OCD_WA_CHAT_EPHEMERAL || id == OCD_WA_CHAT_ME) {
        size_t tl = 0;
        int files = id == OCD_WA_FILES_COMPLETE;
        const char *text = ocd_webapi_get(args, files ? "initial_comment" : "text", &tl);
        const char *carg = !files ? "channel" : ocd_webapi_get(args, "channel_id", NULL) ? "channel_id" : "channels";
        uint64_t ch = 0;
        /* A bot names a DM (`D42`), or a person to write to (`U42`), whose DM
         * may not be open yet: checked all the same, its channel the writer's
         * to find. */
        int named = ocd_webapi_arg_id(args, carg, 'C', &ch) == 0;
        if (!named && bot && (ocd_webapi_arg_id(args, carg, 'D', &ch) == 0 || ocd_webapi_arg_id(args, carg, 'U', &ch) == 0)) {
            named = 1;
            if (ocd_webapi_arg_id(args, carg, 'U', &ch) == 0) ch = 0;
        }
        if (text && tl && tl <= OCW_MAX_BODY_SIZE && named) {
            j->channel_id = ch;
            if (ocd_job_set_body(j, text, tl) != 0) { ocd_job_free(j); wa_send(ep, conns, c, 500, NULL, 0, NULL); return; }
            ocd_nl_submit_content(ep, conns, dbw, j, id == OCD_WA_CHAT_UPDATE ? "edit" : id == OCD_WA_CHAT_SCHEDULE ? "schedule" : "send",
                                  c->conn_id);
            return;
        }
    }
    ocd_dbwriter_submit(dbw, j);
}

void ocd_nl_webapi_refused(int ep, conn **conns, ocd_dbwriter *dbw, uint64_t conn_id, int blocked, const char *reason) {
    conn *c = ocd_nl_find_by_id(conns, conn_id);
    if (!c || !c->wa) return;
    const char *code = blocked ? "content_blocked" : "content_check_unavailable";
    ocd_mcp_buf b = { 0 };
    /* {"ok":false,"error":...} and, blocked, what the check said of it. */
    ocd_mcp_putf(&b, "{\"ok\":false,\"error\":\"%s\"", code);
    if (blocked && reason && reason[0]) {
        ocd_mcp_put(&b, ",\"reason\":");
        ocd_mcp_put_str(&b, reason, strlen(reason));
    }
    ocd_mcp_put(&b, "}");
    char d[64];
    snprintf(d, sizeof d, "error=%s", code);
    wa_audit(dbw, OCD_AUDIT_MCP, c->wa, 0, NULL, d);
    wa_send_buf(ep, conns, c, 200, &b, NULL);
}

int ocd_nl_webapi_result(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c || !c->wa) return 0;
    wa_req *w = c->wa;
    if (w->file_op && r->type == OCD_RES_WEBAPI_UPLOAD) {
        if (ocd_nl_xfer_current(&c->xfer, r)) wa_upload_found(ep, conns, dbw, c, r);
        return 1;
    }
    if (w->file_op && r->type == OCD_RES_ATTACH_ERR) {
        if (ocd_nl_xfer_current(&c->xfer, r)) wa_file_refused(ep, conns, dbw, c, r->err_code);
        return 1;
    }
    switch (r->type) {
    case OCD_RES_AGENT_ERR:
        if (ocd_nl_mcp_fail_rl) ocd_ratelimit_record(ocd_nl_mcp_fail_rl, c->source, ocd_nl_now_ms());
        wa_audit(dbw, OCD_AUDIT_SECURITY, NULL, 0, NULL, "api");
        wa_invalid_auth(ep, conns, c);
        return 1;
    case OCD_RES_TOKEN_PRINCIPAL:
        if (r->oa_person) { wa_invalid_auth(ep, conns, c); return 1; }
        w->agent = r->user_id;
        w->token_id = r->message_id;
        snprintf(w->scopes, sizeof w->scopes, "%s", r->tok_scopes ? r->tok_scopes : "");
        snprintf(w->purpose, sizeof w->purpose, "%s", r->tok_purpose ? r->tok_purpose : "api");
        if (ocd_nl_mcp_fail_rl) ocd_ratelimit_reset(ocd_nl_mcp_fail_rl, c->source);
        wa_dispatch(ep, conns, dbw, c);
        return 1;
    case OCD_RES_WEBAPI:
        wa_audit(dbw, OCD_AUDIT_MCP, w, r->wa_ok, r->wa_target, r->wa_detail);
        if (r->wa_ok && w->m && w->m->id == OCD_WA_USERS_PRESENCE) {
            /* Found by the reader; connected or not is this loop's to say. */
            int on = ocd_nl_presence_of(conns, w->presence_of) == OCW_PRESENCE_ONLINE;
            ocd_mcp_buf b = { 0 };
            ocd_webapi_open(&b);
            ocd_mcp_putf(&b, ",\"presence\":\"%s\",\"online\":%s", on ? "active" : "away", on ? "true" : "false");
            ocd_webapi_close(&b);
            wa_send_buf(ep, conns, c, 200, &b, NULL);
            return 1;
        }
        if (r->wa_ok && w->m && w->m->id == OCD_WA_APPS_CONN_OPEN) {
            /* The install is the writer's to find; its address this loop's to make. */
            ocd_mcp_buf b = { 0 };
            if (ocd_nl_appsock_url(w->base, r->app_install_id, &b) != 0) {
                ocd_mcp_buf_free(&b);
                ocd_webapi_error(&b, "internal_error");
            }
            wa_send_buf(ep, conns, c, 200, &b, NULL);
            return 1;
        }
        wa_send(ep, conns, c, r->wa_status ? r->wa_status : 200, r->wa_body, r->wa_len, NULL);
        return 1;
    default:
        return 0;
    }
}

/* An in-workspace app's Web API call (netloop.apprt.c): run as its bot, as a
 * call over HTTP with the bot's token is, through a connection that has no
 * socket, known only by `call_id`, whose answer goes to the app. */
int ocd_nl_webapi_app_call(int ep, conn **conns, ocd_dbwriter *dbw, uint64_t call_id, uint64_t bot, uint64_t token_id,
                           const char *scopes, const char *base, const char *method, const char *args_json) {
    conn *c = calloc(1, sizeof *c);
    wa_req *w = c ? calloc(1, sizeof *w) : NULL;
    if (!w || !bot) { free(c); free(w); return -1; }
    c->fd = -1;
    c->conn_id = call_id;
    c->app_call = 1;
    c->http = 1;
    snprintf(c->source, sizeof c->source, "app");
    w->m = ocd_webapi_method_find(method, strlen(method));
    snprintf(w->name, sizeof w->name, "%s", w->m ? method : "unknown");
    if (ocd_webapi_args_read(NULL, 0, args_json, strlen(args_json), 1, 0, &w->args) != 0) w->arg_error = "invalid_arguments";
    w->agent = bot;
    w->token_id = token_id;
    snprintf(w->scopes, sizeof w->scopes, "%s", scopes ? scopes : "");
    snprintf(w->purpose, sizeof w->purpose, "bot");
    snprintf(w->base, sizeof w->base, "%s", base ? base : "");
    c->wa = w;
    if (ocd_idmap_put(&ocd_nl_by_id, call_id, c) != 0) { ocd_nl_webapi_req_free(w); free(c); return -1; }
    wa_dispatch(ep, conns, dbw, c);
    return 0;
}
