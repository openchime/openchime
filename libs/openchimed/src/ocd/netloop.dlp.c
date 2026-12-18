/* The event loop (netloop.h): send-time data-loss prevention (REQ-277,
 * docs/details/DLP.md). Every job that would store what someone wrote -- a
 * message, a reply, an edit, a poll, a task, a scheduled message, a webhook's
 * or a widget visitor's post, a call's transcript -- and every upload is held
 * here while the DLP workers (dlp.h) ask the endpoint, then stored as it was,
 * stored with the endpoint's text in place of the original, or refused. Nothing
 * of a held job reaches the writer before its verdict.
 *
 * Order: each job waits in its lane (its connection, its call, its visitor),
 * and only a lane's first is with the workers, so a connection's messages are
 * stored in the order sent; a job that needs no scan but must follow the ones
 * before it (a transcript's post) waits in the lane too. */

#include "ocd/netloop.priv.h"

#include "ocd/dlp.h"
#include "ocd/harness.h"
#include "ocd/heavy_budget.h"
#include "ocd/hookfwd.h"

/* The pool, NULL when DLP is off. */
__thread ocd_dlp *ocd_nl_dlp;
__thread int      ocd_nl_dlp_fd = -1;

enum { PEND_JOB = 1, PEND_FOLLOW, PEND_UPLOAD };

typedef struct dlp_pend {
    uint64_t  tag;
    uint64_t  lane;
    int       what;           /* PEND_* */
    int       sent;           /* with the workers */
    ocd_job  *job;            /* PEND_JOB, PEND_FOLLOW, and an upload's finalize */
    const char *event;        /* static */
    uint64_t  conn_id;        /* who is answered; 0 none */
    /* PEND_UPLOAD's. */
    uint64_t  attachment_id;
    uint32_t  gen;
    uint64_t  channel_id;
    char     *key, *name, *mime;
    struct dlp_pend *next;
} dlp_pend;

static __thread dlp_pend *g_pends, *g_pends_tail;
static __thread uint64_t  g_tag;
static __thread int       g_npend;

/* The lanes besides a connection's. */
#define LANE_CALL    (1ull << 61)
#define LANE_VISITOR (2ull << 61)

uint64_t ocd_nl_dlp_lane_call(uint64_t call_id) { return LANE_CALL | call_id; }
uint64_t ocd_nl_dlp_lane_visitor(uint64_t visitor) { return LANE_VISITOR | visitor; }

int ocd_nl_dlp_on(void) { return ocd_nl_dlp != NULL; }

/* ---- the pool's life ---- */

static char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *b = NULL;
    size_t n = 0, cap = 0;
    for (;;) {
        if (n + 4096 > cap) {
            char *g = realloc(b, cap = cap ? cap * 2 : 8192);
            if (!g) { free(b); fclose(f); return NULL; }
            b = g;
        }
        size_t got = fread(b + n, 1, cap - n, f);
        n += got;
        if (got == 0) break;
    }
    fclose(f);
    *len = n;
    return b;
}

int ocd_nl_dlp_start(ocd_dbwriter *dbw, int threaded) {
    const ocd_config *cfg = ocd_config_get();
    ocd_nl_dlp = NULL;
    ocd_nl_dlp_fd = -1;
    g_pends = g_pends_tail = NULL;
    g_npend = 0;
    if (!cfg->dlp.url) return 0;
    ocd_dlp_config dc;
    memset(&dc, 0, sizeof dc);
    dc.url = cfg->dlp.url;
    dc.secret = cfg->dlp.central ? NULL : cfg->dlp.secret;
    enroll_ident *en = __atomic_load_n(&ocd_nl_enroll, __ATOMIC_ACQUIRE);
    if (cfg->dlp.central && en) { dc.audience = en->audience; dc.privkey_pem = en->privkey; }
    char *anchor = NULL;
    size_t alen = 0;
    if (cfg->dlp.ca && !(anchor = read_file(cfg->dlp.ca, &alen))) {
        fprintf(stderr, "dlp: cannot read OPENCHIME_DLP_CA %s; every message is refused until it can be\n", cfg->dlp.ca);
    }
    dc.anchor_pem = anchor;
    dc.anchor_len = alen;
    dc.timeout_ms = cfg->dlp.timeout_ms;
    dc.file_timeout_ms = cfg->dlp.file_timeout_ms;
    dc.max_file_bytes = (uint64_t)cfg->dlp.max_file_mb * 1024u * 1024u;
    dc.workspace = cfg->workspace_name && cfg->workspace_name[0] ? cfg->workspace_name : (en ? en->audience : "");
    dc.db_path = ocd_dbwriter_db_path(dbw);
    dc.blobs = ocd_nl_blobs;
    dc.heavy = ocd_heavy_global();
    ocd_nl_dlp = threaded ? ocd_dlp_start(&dc) : ocd_dlp_new(&dc);
    free(anchor);
    if (!ocd_nl_dlp) {
        fprintf(stderr, "dlp: cannot start the workers; every message is refused\n");
        return -1;
    }
    ocd_nl_dlp_fd = ocd_dlp_eventfd(ocd_nl_dlp);
    fprintf(stderr, "dlp: on, %s, failing %s, %d ms a message, %d ms a file, files to %d MB, encrypted DMs %s\n",
            cfg->dlp.central ? "through the OpenChime services" : "to the operator's endpoint",
            cfg->dlp.failure ? "open" : "closed", cfg->dlp.timeout_ms, cfg->dlp.file_timeout_ms,
            cfg->dlp.max_file_mb, cfg->dlp.e2e ? "refused" : "allowed unscanned");
    return 0;
}

/* ---- audit and log ---- */

/* One row in the DLP family: who, where, what was decided -- never content. */
static void audit(ocd_dbwriter *dbw, const char *action, uint64_t author, uint64_t channel, int stored,
                  const char *event, const char *request_id, const char *cause) {
    char target[48], detail[200];
    snprintf(target, sizeof target, "channel %llu", (unsigned long long)channel);
    snprintf(detail, sizeof detail, "event=%s%s%s%s%s", event ? event : "send",
             request_id && request_id[0] ? " request=" : "", request_id ? request_id : "",
             cause ? " cause=" : "", cause ? cause : "");
    fprintf(stderr, "dlp: %s %s, channel %llu, author %llu%s%s%s%s\n", action, stored ? "stored" : "refused",
            (unsigned long long)channel, (unsigned long long)author,
            request_id && request_id[0] ? ", request " : "", request_id ? request_id : "",
            cause ? ", " : "", cause ? cause : "");
    ocd_job *j = ocd_job_new(OCD_JOB_MCP_AUDIT, 0);
    if (!j) return;
    j->user_id = author;
    j->mcp_family = OCD_AUDIT_DLP;
    j->mcp_outcome = (uint8_t)(stored ? 1 : 0);
    j->mcp_action = strdup(action);
    j->mcp_target = strdup(target);
    j->mcp_detail = strdup(detail);
    ocd_dbwriter_submit(dbw, j);
}

/* ---- what a job carries ---- */

static uint64_t job_channel(const ocd_job *j) { return j->channel_id; }

/* The request a job makes; its strings point into the job, which outlives the
 * submit (dlp copies). `lines` is a transcript's lines, made here. */
static int job_request(const ocd_job *j, const char *event, uint64_t tag, ocd_dlp_request *rq,
                       const char ***lines) {
    memset(rq, 0, sizeof *rq);
    *lines = NULL;
    rq->tag = tag;
    rq->kind = OCD_DLP_MESSAGE;
    rq->event = event;
    rq->channel_id = j->channel_id;
    rq->author_id = j->user_id;
    rq->thread_root = j->parent_id;
    rq->message_id = j->message_id;
    switch (j->type) {
    case OCD_JOB_SEND: case OCD_JOB_SEND_REPLY: case OCD_JOB_EDIT:
    case OCD_JOB_SCHEDULE: case OCD_JOB_UPDATE_SCHEDULED: case OCD_JOB_WEBAPI_WRITE:
        rq->text = j->body; rq->text_len = j->body_len;
        rq->attach_ids = j->attach_ids; rq->n_attach = j->n_attach;
        rq->extra = (const char *const *)j->poll_opts; rq->n_extra = j->n_poll_opts;
        break;
    case OCD_JOB_EDIT_POLL:
        rq->extra = (const char *const *)j->poll_opts; rq->n_extra = j->n_poll_opts;
        break;
    case OCD_JOB_TODO_ADD:
        rq->text = (const uint8_t *)j->todo_name; rq->text_len = j->todo_name ? strlen(j->todo_name) : 0;
        rq->extra = (const char *const *)&j->todo_desc; rq->n_extra = j->todo_desc ? 1 : 0;
        break;
    case OCD_JOB_TODO_RENAME:
        rq->text = (const uint8_t *)j->todo_name; rq->text_len = j->todo_name ? strlen(j->todo_name) : 0;
        break;
    case OCD_JOB_WEBHOOK_POST:
        rq->text = j->body; rq->text_len = j->body_len;
        rq->webhook_token = (const uint8_t *)j->token; rq->token_len = j->token_len;
        break;
    case OCD_JOB_MAIL_POST:                 /* an email's post: its files are left out while content is checked */
        rq->text = j->body; rq->text_len = j->body_len;
        break;
    case OCD_JOB_CALL_TRANSCRIPT: {
        rq->channel_id = 0;
        rq->message_id = 0;
        rq->call_id = j->call_id;
        /* Only the lines not checked before: the rest passed already. */
        size_t from = j->tr_checked < j->n_tr_lines ? j->tr_checked : j->n_tr_lines;
        if (j->n_tr_lines > from) {
            const char **l = calloc(j->n_tr_lines - from, sizeof *l);
            if (!l) return -1;
            for (size_t i = from; i < j->n_tr_lines; i++) l[i - from] = j->tr_lines[i].text ? j->tr_lines[i].text : "";
            *lines = l;
            rq->extra = l; rq->n_extra = j->n_tr_lines - from;
        }
        break;
    }
    default:
        return -1;
    }
    return 0;
}

/* The endpoint's text in place of the job's: 0, or -1 when it does not fit
 * the job (a message over the body cap, the wrong number of extra texts). */
static int job_replace(ocd_job *j, const ocd_dlp_result *r) {
    if (r->text_len > OCW_MAX_BODY_SIZE) return -1;
    switch (j->type) {
    case OCD_JOB_SEND: case OCD_JOB_SEND_REPLY: case OCD_JOB_EDIT:
    case OCD_JOB_SCHEDULE: case OCD_JOB_UPDATE_SCHEDULED: case OCD_JOB_WEBHOOK_POST: case OCD_JOB_MAIL_POST:
    case OCD_JOB_WEBAPI_WRITE: case OCD_JOB_EDIT_POLL: {
        if (r->n_extra != j->n_poll_opts) return -1;
        if (j->type != OCD_JOB_EDIT_POLL) {
            uint8_t *b = malloc(r->text_len ? r->text_len : 1);
            if (!b) return -1;
            memcpy(b, r->text, r->text_len);
            free(j->body);
            j->body = b;
            j->body_len = r->text_len;
        }
        for (size_t i = 0; i < r->n_extra; i++) {
            char *o = strdup(r->extra[i]);
            if (!o) return -1;
            free(j->poll_opts[i]);
            j->poll_opts[i] = o;
        }
        return 0;
    }
    case OCD_JOB_TODO_ADD: case OCD_JOB_TODO_RENAME: {
        if (r->n_extra != (j->type == OCD_JOB_TODO_ADD && j->todo_desc ? 1u : 0u)) return -1;
        char *n = strdup(r->text);
        if (!n) return -1;
        free(j->todo_name);
        j->todo_name = n;
        if (r->n_extra) {
            char *d = strdup(r->extra[0]);
            if (!d) return -1;
            free(j->todo_desc);
            j->todo_desc = d;
        }
        return 0;
    }
    case OCD_JOB_CALL_TRANSCRIPT: {
        size_t from = j->tr_checked < j->n_tr_lines ? j->tr_checked : j->n_tr_lines;
        if (r->n_extra != j->n_tr_lines - from) return -1;
        for (size_t i = 0; i < r->n_extra; i++) {
            char *t = strdup(r->extra[i]);
            if (!t) return -1;
            free(j->tr_lines[from + i].text);
            j->tr_lines[from + i].text = t;
        }
        return 0;
    }
    default:
        return -1;
    }
}

/* The context a refusal echoes: a send's idempotency token, or nothing. */
static int job_has_idem(const ocd_job *j) {
    return j->type == OCD_JOB_SEND || j->type == OCD_JOB_SEND_REPLY;
}

/* ---- refusing ---- */

static void refuse_frame(int ep, conn **conns, conn *c, int code, const uint8_t *ctx, size_t ctx_len, const char *text) {
    uint8_t tmp[OCD_DLP_REASON_MAX * 4 + 128];
    ocw_wbuf w;
    ocw_wbuf_init(&w, tmp, sizeof tmp);
    ocw_error e = { (uint16_t)code, 0, { ctx, ctx_len }, ocw_slice_str(text) };
    if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) != OCW_OK) return;
    int fd = c->fd;
    if (ocd_nl_out_append(c, tmp, w.len) != 0) { ocd_nl_conn_close(ep, conns, fd); return; }
    ocd_nl_flush_out(c);
    ocd_nl_update_interest(ep, c);
}

/* A refused job's answer, to whoever sent it: a client's error frame, the
 * voice input segment it was, or a webhook's HTTP answer. */
static void refuse_job(int ep, conn **conns, ocd_dbwriter *dbw, ocd_job *j, uint64_t conn_id, int code, const char *reason) {
    if (!conns) return;
    const char *text = code == OCW_ERR_DLP_BLOCKED && reason && reason[0] ? reason : ocw_error_text((uint16_t)code);
    if (j->type == OCD_JOB_MAIL_POST) { ocd_nl_mail_refused(j->mail_ticket, code == OCW_ERR_DLP_BLOCKED ? OCD_MAIL_NONE : OCD_MAIL_RETRY); return; }
    if (j->type == OCD_JOB_WEBHOOK_POST) {
        char body[OCD_DLP_REASON_MAX * 4 + 64];
        int status = code == OCW_ERR_DLP_BLOCKED ? 403 : 503;
        int n = snprintf(body, sizeof body, "%s%s\n", code == OCW_ERR_DLP_BLOCKED ? "blocked: " : "", text);
        if (conn_id & OCD_HOOKFWD_CONN_BIT) {
            ocd_hookfwd *hf = __atomic_load_n(&ocd_nl_hfw, __ATOMIC_ACQUIRE);
            if (hf) ocd_hookfwd_answer(hf, conn_id, status, "text/plain", body, (size_t)n);
            return;
        }
        conn *c = ocd_nl_find_by_id(conns, conn_id);
        if (!c) return;
        ocd_nl_http_reply(c, status, "text/plain", body, (size_t)n);
        ocd_nl_flush_out(c);
        ocd_nl_conn_close(ep, conns, c->fd);
        return;
    }
    if (j->widget) { ocd_nl_widget_refused(conns, j->widget); return; }
    if (j->type == OCD_JOB_WEBAPI_WRITE) {
        ocd_nl_webapi_refused(ep, conns, dbw, conn_id, code == OCW_ERR_DLP_BLOCKED, code == OCW_ERR_DLP_BLOCKED ? reason : NULL);
        return;
    }
    if (ocd_nl_mcp_refused(ep, conns, dbw, conn_id, code == OCW_ERR_DLP_BLOCKED, code == OCW_ERR_DLP_BLOCKED ? reason : NULL)) return;
    conn *c = conn_id ? ocd_nl_find_by_id(conns, conn_id) : NULL;
    if (!c) return;
    if (job_has_idem(j)) {
        /* Voice input's free talk: the segment is refused, not a frame. */
        ocd_dbres fake;
        memset(&fake, 0, sizeof fake);
        fake.conn_id = conn_id;
        memcpy(fake.idem, j->idem, OCD_IDEM_LEN);
        fake.err_code = (uint16_t)code;
        if (ocd_nl_stt_post_failed(ep, conns, c, &fake)) return;
        refuse_frame(ep, conns, c, code, j->idem, OCD_IDEM_LEN, text);
        return;
    }
    refuse_frame(ep, conns, c, code, NULL, 0, text);
}

/* ---- the lanes ---- */

static void pend_free(dlp_pend *p) {
    if (!p) return;
    if (p->job) ocd_job_free(p->job);
    free(p->key);
    free(p->name);
    free(p->mime);
    free(p);
}

static void pend_unlink(dlp_pend *p) {
    dlp_pend **pp = &g_pends, *prev = NULL;
    while (*pp && *pp != p) { prev = *pp; pp = &(*pp)->next; }
    if (!*pp) return;
    *pp = p->next;
    if (g_pends_tail == p) g_pends_tail = prev;
    g_npend--;
    OCD_HARNESS_WORK_END();
}

static int lane_first(const dlp_pend *p) {
    for (dlp_pend *q = g_pends; q && q != p; q = q->next) if (q->lane == p->lane) return 0;
    return 1;
}

static void resolve(int ep, conn **conns, ocd_dbwriter *dbw, dlp_pend *p, ocd_dlp_result *r);

/* Hand a lane's first to the workers, or, needing no scan, on to the writer. */
static void kick(int ep, conn **conns, ocd_dbwriter *dbw, dlp_pend *p) {
    if (p->sent) return;
    if (p->what == PEND_FOLLOW) {
        ocd_job *j = p->job;
        p->job = NULL;
        ocd_dbwriter_submit(dbw, j);
        uint64_t lane = p->lane;
        pend_unlink(p);
        pend_free(p);
        for (dlp_pend *q = g_pends; q; q = q->next) if (q->lane == lane) { kick(ep, conns, dbw, q); break; }
        return;
    }
    ocd_dlp_request rq;
    const char **lines = NULL;
    int ok;
    if (p->what == PEND_UPLOAD) {
        memset(&rq, 0, sizeof rq);
        rq.tag = p->tag;
        rq.kind = OCD_DLP_FILE;
        rq.event = "upload";
        rq.channel_id = p->channel_id;
        rq.author_id = p->job->user_id;
        rq.file_id = p->attachment_id;
        rq.file_size = p->job->att_size;
        rq.file_key = p->key;
        rq.file_name = p->name;
        rq.file_mime = p->mime;
        memcpy(rq.file_sha256, p->job->att_sha256, 32);
        ok = 1;
    } else {
        ok = job_request(p->job, p->event, p->tag, &rq, &lines) == 0;
    }
    p->sent = 1;
    if (!ok || ocd_dlp_submit(ocd_nl_dlp, &rq) != 0) {
        ocd_dlp_result r;
        memset(&r, 0, sizeof r);
        r.tag = p->tag;
        r.verdict = OCD_DLP_FAILED;
        r.cause = OCD_DLP_F_QUEUE_FULL;
        r.channel_id = rq.channel_id;
        r.author_id = rq.author_id;
        free(lines);
        resolve(ep, conns, dbw, p, &r);
        return;
    }
    free(lines);
}

static dlp_pend *pend_new(int what, uint64_t lane, ocd_job *j, const char *event, uint64_t conn_id) {
    dlp_pend *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->tag = ++g_tag;
    p->lane = lane;
    p->what = what;
    p->job = j;
    p->event = event;
    p->conn_id = conn_id;
    if (g_pends_tail) g_pends_tail->next = p; else g_pends = p;
    g_pends_tail = p;
    g_npend++;
    OCD_HARNESS_WORK_BEGIN();
    return p;
}

/* Whether channel `cid` is an encrypted DM with a live session: the daemon
 * holds ciphertext it cannot read. */
static int is_e2e(uint64_t cid) { return cid && ocd_nl_pdm_find(cid) != NULL; }

void ocd_nl_submit_content(int ep, conn **conns, ocd_dbwriter *dbw, ocd_job *j, const char *event, uint64_t lane) {
    if (!j) return;
    /* A caller with no connections at hand (a webhook's, a widget's) answers
     * through the loop's. */
    if (!conns) { conns = ocd_nl_rec_conns; ep = ocd_nl_rec_ep; }
    if (!ocd_nl_dlp) { ocd_dbwriter_submit(dbw, j); return; }
    const ocd_config *cfg = ocd_config_get();
    if (j->type != OCD_JOB_CALL_TRANSCRIPT && j->type != OCD_JOB_WEBHOOK_POST && j->type != OCD_JOB_MAIL_POST && is_e2e(job_channel(j))) {
        /* Nothing to read: allowed unscanned and audited, or refused. */
        if (cfg->dlp.e2e) {
            audit(dbw, "dlp.unscanned_e2e", j->user_id, j->channel_id, 0, event, NULL, NULL);
            refuse_job(ep, conns, dbw, j, j->conn_id, OCW_ERR_DLP_UNAVAILABLE, NULL);
            ocd_job_free(j);
            return;
        }
        audit(dbw, "dlp.unscanned_e2e", j->user_id, j->channel_id, 1, event, NULL, NULL);
        ocd_dbwriter_submit(dbw, j);
        return;
    }
    dlp_pend *p = pend_new(PEND_JOB, lane, j, event, j->conn_id);
    if (!p) {
        refuse_job(ep, conns, dbw, j, j->conn_id, OCW_ERR_DLP_UNAVAILABLE, NULL);
        ocd_job_free(j);
        return;
    }
    if (lane_first(p)) kick(ep, conns, dbw, p);
}

void ocd_nl_submit_after(int ep, conn **conns, ocd_dbwriter *dbw, ocd_job *j, uint64_t lane) {
    if (!j) return;
    int waiting = 0;
    for (dlp_pend *q = g_pends; q; q = q->next) if (q->lane == lane) { waiting = 1; break; }
    if (!ocd_nl_dlp || !waiting) { ocd_dbwriter_submit(dbw, j); return; }
    dlp_pend *p = pend_new(PEND_FOLLOW, lane, j, NULL, 0);
    if (!p) { ocd_dbwriter_submit(dbw, j); return; }
    (void)ep; (void)conns;
}

int ocd_nl_dlp_upload(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, ocd_job *fin) {
    if (!ocd_nl_dlp || !fin) return 0;
    dlp_pend *p = pend_new(PEND_UPLOAD, c->conn_id, fin, "upload", c->conn_id);
    if (!p) return 0;
    p->attachment_id = fin->attachment_id;
    p->gen = c->xfer.gen;
    p->channel_id = c->xfer.up_channel;
    p->key = strdup(c->xfer.up_key ? c->xfer.up_key : "");
    p->name = strdup(c->xfer.up_name ? c->xfer.up_name : "");
    p->mime = strdup(c->xfer.up_mime ? c->xfer.up_mime : "");
    if (lane_first(p)) kick(ep, conns, dbw, p);
    return 1;
}

/* An upload's verdict: allowed, the blob goes to the store and the upload is
 * finalized; refused, the blob is deleted and the uploader told. */
static void resolve_upload(int ep, conn **conns, ocd_dbwriter *dbw, dlp_pend *p, int allow, int code,
                           const char *reason) {
    conn *c = ocd_nl_find_by_id(conns, p->conn_id);
    int current = c && c->xfer.attachment_id == p->attachment_id && c->xfer.state == XFER_UP_AWAIT_FINAL &&
                  c->xfer.gen == p->gen;
    if (allow && current) {
        ocd_xfer_job *rj = ocd_xfer_job_new(OCD_XFER_RELEASE, 0);
        if (rj && (rj->key = strdup(p->key))) ocd_xferpool_submit(ocd_nl_xfers, rj);
        else ocd_xfer_job_free(rj);
        ocd_job *fin = p->job;
        p->job = NULL;
        ocd_nl_xfer_submit(dbw, &c->xfer, fin);
        return;
    }
    /* Refused, or nobody left to finish it: the bytes go. */
    ocd_xfer_job *dj = ocd_xfer_job_new(OCD_XFER_DELETE, 0);
    if (dj && (dj->key = strdup(p->key))) ocd_xferpool_submit(ocd_nl_xfers, dj);
    else ocd_xfer_job_free(dj);
    if (current && c->wa) {
        /* An upload through the API: refused over HTTP. */
        ocd_nl_xfer_reset(&c->xfer);
        ocd_nl_webapi_upload_refused(ep, conns, dbw, c, code == OCW_ERR_DLP_BLOCKED, reason);
        return;
    }
    if (current) {
        int fd = c->fd;
        uint8_t ctx[8];
        for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(p->attachment_id >> (56 - 8 * i));   /* as transfer errors carry it */
        ocd_nl_xfer_reset(&c->xfer);
        const char *text = code == OCW_ERR_DLP_BLOCKED && reason && reason[0] ? reason : ocw_error_text((uint16_t)code);
        refuse_frame(ep, conns, c, code, ctx, sizeof ctx, text);
        if (conns[fd]) ocd_nl_update_interest(ep, conns[fd]);
    }
}

/* Apply a verdict to its pend, which leaves the lane; the lane's next starts. */
static void resolve(int ep, conn **conns, ocd_dbwriter *dbw, dlp_pend *p, ocd_dlp_result *r) {
    const ocd_config *cfg = ocd_config_get();
    uint64_t author = p->job ? p->job->user_id : 0;
    uint64_t channel = r->channel_id ? r->channel_id : p->what == PEND_UPLOAD ? p->channel_id : (p->job ? p->job->channel_id : 0);
    if (r->author_id) author = r->author_id;
    int open = cfg->dlp.failure != 0;
    if (p->what == PEND_UPLOAD) {
        switch (r->verdict) {
        case OCD_DLP_ALLOW:
            resolve_upload(ep, conns, dbw, p, 1, 0, NULL);
            break;
        case OCD_DLP_BLOCK:
            audit(dbw, "dlp.block", author, channel, 0, "upload", r->request_id, NULL);
            resolve_upload(ep, conns, dbw, p, 0, OCW_ERR_DLP_BLOCKED, r->reason);
            break;
        default:
            audit(dbw, "dlp.failure", author, channel, open, "upload", r->request_id, ocd_dlp_cause_name(r->cause));
            resolve_upload(ep, conns, dbw, p, open, OCW_ERR_DLP_UNAVAILABLE, NULL);
        }
    } else {
        ocd_job *j = p->job;
        p->job = NULL;
        int submit = 0;
        switch (r->verdict) {
        case OCD_DLP_ALLOW:
            submit = 1;
            break;
        case OCD_DLP_REPLACE:
            if (job_replace(j, r) == 0) {
                audit(dbw, "dlp.replace", author, channel, 1, p->event, r->request_id, NULL);
                if (j->type == OCD_JOB_SEND || j->type == OCD_JOB_SEND_REPLY)
                    ocd_nl_stt_replaced(j->conn_id, j->idem, (const char *)j->body, j->body_len);
                submit = 1;
            } else {
                /* An answer that does not fit what it answers is no verdict. */
                audit(dbw, "dlp.failure", author, channel, open, p->event, r->request_id, "malformed");
                if (open) submit = 1;
                else refuse_job(ep, conns, dbw, j, p->conn_id, OCW_ERR_DLP_UNAVAILABLE, NULL);
            }
            break;
        case OCD_DLP_BLOCK:
            audit(dbw, "dlp.block", author, channel, 0, p->event, r->request_id, NULL);
            refuse_job(ep, conns, dbw, j, p->conn_id, OCW_ERR_DLP_BLOCKED, r->reason);
            break;
        default:
            audit(dbw, "dlp.failure", author, channel, open, p->event, r->request_id, ocd_dlp_cause_name(r->cause));
            if (open) submit = 1;
            else refuse_job(ep, conns, dbw, j, p->conn_id, OCW_ERR_DLP_UNAVAILABLE, NULL);
        }
        if (j->type == OCD_JOB_CALL_TRANSCRIPT) {
            /* What the call keeps follows the verdict: replaced, or dropped when refused. */
            size_t from = j->tr_checked < j->n_tr_lines ? j->tr_checked : j->n_tr_lines;
            if (!submit) ocd_nl_call_tr_checked(j->call_id, from, j->n_tr_lines, NULL, 0);
            else if (r->verdict == OCD_DLP_REPLACE) {
                char **texts = calloc(j->n_tr_lines - from + 1, sizeof *texts);
                if (texts) {
                    for (size_t i = from; i < j->n_tr_lines; i++) texts[i - from] = j->tr_lines[i].text;
                    ocd_nl_call_tr_checked(j->call_id, from, j->n_tr_lines, texts, 1);
                    free(texts);
                }
            } else ocd_nl_call_tr_checked(j->call_id, from, j->n_tr_lines, NULL, 1);
        }
        if (submit) ocd_dbwriter_submit(dbw, j);
        else {
            ocd_job_free(j);
            /* What was to follow it (a transcript's post) goes with it. */
            for (dlp_pend *q = p->next, *nx; q; q = nx) {
                nx = q->next;
                if (q->lane != p->lane) continue;
                if (q->what != PEND_FOLLOW) break;
                pend_unlink(q);
                pend_free(q);
            }
        }
    }
    uint64_t lane = p->lane;
    pend_unlink(p);
    pend_free(p);
    for (dlp_pend *q = g_pends; q; q = q->next) if (q->lane == lane) { kick(ep, conns, dbw, q); break; }
}

void ocd_nl_dlp_deliver(int ep, conn **conns, ocd_dbwriter *dbw) {
    ocd_dlp_result r;
    while (ocd_nl_dlp && ocd_dlp_next(ocd_nl_dlp, &r)) {
        dlp_pend *p = g_pends;
        while (p && p->tag != r.tag) p = p->next;
        if (p) resolve(ep, conns, dbw, p, &r);
        ocd_dlp_result_free(&r);
    }
}

size_t ocd_nl_dlp_step(void) { return ocd_nl_dlp ? ocd_dlp_step(ocd_nl_dlp) : 0; }

void ocd_nl_dlp_stop(int ep, conn **conns, ocd_dbwriter *dbw) {
    if (!ocd_nl_dlp && !g_pends) return;
    ocd_dlp_stop(ocd_nl_dlp);
    ocd_nl_dlp = NULL;
    ocd_nl_dlp_fd = -1;
    /* Whatever still waits is refused: nothing is stored half-way. */
    while (g_pends) {
        dlp_pend *p = g_pends;
        if (p->what == PEND_FOLLOW) {
            pend_unlink(p);
            pend_free(p);
            continue;
        }
        ocd_dlp_result r;
        memset(&r, 0, sizeof r);
        r.tag = p->tag;
        r.verdict = OCD_DLP_FAILED;
        r.cause = OCD_DLP_F_STOPPED;
        const ocd_config *cfg = ocd_config_get();
        uint64_t author = p->job ? p->job->user_id : 0;
        uint64_t channel = p->what == PEND_UPLOAD ? p->channel_id : p->job ? p->job->channel_id : 0;
        audit(dbw, "dlp.failure", author, channel, 0, p->event, NULL, "stopped");
        (void)cfg;
        if (p->what == PEND_UPLOAD) resolve_upload(ep, conns, dbw, p, 0, OCW_ERR_DLP_UNAVAILABLE, NULL);
        else if (p->job) refuse_job(ep, conns, dbw, p->job, p->conn_id, OCW_ERR_DLP_UNAVAILABLE, NULL);
        pend_unlink(p);
        pend_free(p);
    }
}

int ocd_nl_dlp_pending(void) { return g_npend; }
