/*
 * Mail into the workspace, on the loop (docs/details/EMAIL.md §10): the frames that
 * show and change its addresses, the webhook, and the pipeline's posts, which its
 * threads hand over here to be checked and written as any other is.
 */

#include "ocd/netloop.priv.h"
#include "ocd/mailaddr.h"

#include <sys/eventfd.h>

int ocd_nl_mail_fd = -1;

typedef struct queued { struct queued *next; ocd_job *j; uint64_t conn_id; int status; } queued;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static queued *g_head, *g_tail;
static int g_fd = -1, g_sources;
static ocd_netloop_mail_start g_start;
static void *g_ctx;
static ocd_mail_in *g_in;

void ocd_netloop_mail(ocd_netloop_mail_start start, void *ctx, int sources) {
    g_start = start; g_ctx = ctx; g_sources = sources;
    if (g_fd < 0) g_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
}

void ocd_netloop_mail_stop(void) { __atomic_store_n(&g_in, NULL, __ATOMIC_RELEASE); }

void ocd_nl_mail_storage(void) {
    if (g_start && !g_in) __atomic_store_n(&g_in, g_start(g_ctx, ocd_nl_blobs), __ATOMIC_RELEASE);
}

void ocd_nl_mail_sync(int ep) {
    if (g_fd < 0 || ocd_nl_mail_fd >= 0) return;
    struct epoll_event ev;
    memset(&ev, 0, sizeof ev);
    ev.events = EPOLLIN; ev.data.fd = ocd_nl_mail_fd = g_fd;
    epoll_ctl(ep, EPOLL_CTL_ADD, g_fd, &ev);
}

void ocd_nl_mail_refused(uint64_t ticket, int status) { ocd_mail_in_done(__atomic_load_n(&g_in, __ATOMIC_ACQUIRE), ticket, status); }

static void hand(ocd_job *j, uint64_t conn_id, int status) {
    queued *q = calloc(1, sizeof *q);
    uint64_t one = 1;
    if (!q) {                                        /* it cannot be posted now: said, as something waits for it */
        if (j) { ocd_nl_mail_refused(j->mail_ticket, OCD_MAIL_RETRY); ocd_job_free(j); }
        return;
    }
    q->j = j; q->conn_id = conn_id; q->status = status;
    pthread_mutex_lock(&g_mu);
    if (g_tail) g_tail->next = q; else g_head = q;
    g_tail = q;
    pthread_mutex_unlock(&g_mu);
    if (g_fd >= 0 && write(g_fd, &one, sizeof one) < 0) { /* full: it is readable already */ }
}

void ocd_netloop_mail_submit(void *ctx, ocd_job *j) { (void)ctx; hand(j, 0, 0); }

/* The webhook's answer, from the pipeline's thread. */
static void answered(void *ctx, uint64_t id, int status) { (void)ctx; hand(NULL, id, status); }

static const char *said(int status) {
    switch (status) {
    case OCD_MAIL_TAKEN: return "taken\n";
    case 401:            return "bad signature\n";
    case OCD_MAIL_NONE:  return "no such address\n";
    case OCD_MAIL_OVER:  return "too large\n";
    case OCD_MAIL_BUSY:  return "too many\n";
    default:             return "try again\n";
    }
}

void ocd_nl_mail_drain(int ep, conn **conns, ocd_dbwriter *dbw) {
    uint64_t cnt;
    while (read(g_fd, &cnt, sizeof cnt) > 0) {}
    for (;;) {
        pthread_mutex_lock(&g_mu);
        queued *q = g_head;
        if (q && !(g_head = q->next)) g_tail = NULL;
        pthread_mutex_unlock(&g_mu);
        if (!q) return;
        if (q->j) ocd_nl_submit_content(ep, conns, dbw, q->j, "email", 0);
        else {
            conn *c = ocd_nl_find_by_id(conns, q->conn_id);
            if (c) {
                ocd_nl_http_reply(c, q->status, "text/plain", said(q->status), strlen(said(q->status)));
                ocd_nl_flush_out(c);
                ocd_nl_conn_close(ep, conns, c->fd);
            }
        }
        free(q);
    }
}

int ocd_nl_on_mail_inbound(conn *c, const ocd_http_req *req) {
    const char *secret = ocd_config_get()->mail.webhook_secret;
    ocd_mail_in *in = __atomic_load_n(&g_in, __ATOMIC_ACQUIRE);
    char t[32], sig[96];
    int status = 404;
    if (in && secret && secret[0]) {
        snprintf(t, sizeof t, "%.*s", (int)req->hook_time_len, req->hook_time ? req->hook_time : "");
        snprintf(sig, sizeof sig, "%.*s", (int)req->hook_sig_len, req->hook_sig ? req->hook_sig : "");
        ocd_mail_trust trust = { NULL, -1 };
        if (!ocd_mail_signed(secret, t, sig, req->body, req->body_len, (int64_t)(ocs_clock_wall_ms() / 1000))) status = 401;
        else if (ocd_mail_in_later(in, req->body, req->body_len, &trust, answered, NULL, c->conn_id) == 0) { c->http_pending = 1; return 0; }
        else status = OCD_MAIL_RETRY;
    }
    ocd_nl_http_reply(c, status, "text/plain", said(status), strlen(said(status)));
    return -1;
}

/* --- frames ------------------------------------------------------------------------------------ */

int ocd_nl_frame_mail_address(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_mail_address m;
    if (ocw_decode_mail_address(&p, &m) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_MAIL_ADDRESS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = m.channel_id;
    j->mail_op = m.op;
    j->mail_policy = m.policy;
    if (m.allow.len) j->mail_allow = strndup((const char *)m.allow.ptr, m.allow.len);
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_open_email_conversation(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame, size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_slice a;
    if (ocw_decode_open_email_conversation(&p, &a) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_MAIL_OPEN, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    if (ocd_job_set_email(j, a.ptr, a.len) != 0) { ocd_job_free(j); return -1; }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_mail_address(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_mail_address_info m = { r->channel_id, (uint8_t)(g_sources != 0), r->mail_on, r->mail_policy, ocw_slice_str(r->mail_address), ocw_slice_str(r->mail_allow ? r->mail_allow : "") };
    if (ocw_encode_mail_address_info(&w, OCW_PROTOCOL_VERSION, &m) != OCW_OK) return;
    /* One's own, on every device; a channel's, whoever asked. */
    if (!r->channel_id) ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, w.len);
    else {
        conn *c = ocd_nl_find_by_id(conns, r->conn_id);
        if (c) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    }
}

void ocd_nl_result_mail_posted(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    if (r->type == OCD_RES_MAIL_POSTED) {
        ocw_wbuf w;
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_slice body = { r->body, r->body_len };
        ocw_broadcast b = { r->message_id, r->channel_id, r->author_id, r->server_time, OCW_MSG_KIND_MESSAGE, body, 0, {{0}}, {0}, r->broadcast_stored, 0, 0, {0}, {0} };
        b.author_name = ocw_slice_str(r->author_name ? r->author_name : "");
        ocd_nl_broadcast_set_attach(&b, r->attach, r->n_attach);
        ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &b);
        size_t n = w.len;
        ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, n);
        ocd_nl_fanout_actions(ep, conns, r);
    }
    ocd_mail_in_done(__atomic_load_n(&g_in, __ATOMIC_ACQUIRE), r->mail_ticket, r->mail_status);
}
