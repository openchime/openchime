/* The event loop (netloop.h): incoming and outgoing webhooks (WEBHOOKS.md). */

#include "ocd/netloop.priv.h"

/* Outgoing webhooks' delivery worker (webhooks_out.h), NULL = none: without a
 * factor key no secret can be opened, so none is started. Published like push. */
ocd_webhooks_out *ocd_nl_owh;

__thread owh_wait *ocd_nl_owh_waits;

static __thread uint64_t  g_owh_tag;

__thread int       ocd_nl_owh_taking;      /* a TAKE is with the writer */

__thread uint64_t  ocd_nl_owh_last_take;

__thread int       ocd_nl_owh_fd = -1;

/* Outgoing webhooks, each turn: what the worker finished goes to the writer
 * -- a delivery's outcome, or a checked creation to save -- and, once a second
 * while the worker has room, the deliveries due are asked for. */
void ocd_nl_owh_tick(int ep, conn **conns, ocd_dbwriter *dbw) {
    ocd_webhooks_out *o = __atomic_load_n(&ocd_nl_owh, __ATOMIC_ACQUIRE);
    /* No worker: nothing is posted, but in-workspace apps' events are still
     * taken, for their runtime (netloop.apprt.c). */
    if (!o && !ocd_nl_apprt_on()) return;
    ocd_owh_result res;
    while (o && ocd_webhooks_out_next(o, &res)) {
        if (res.run) {
            /* An app's command or shortcut, answered or not. */
            ocd_nl_app_run_answered(ep, conns, dbw, res.check_tag, res.ok, res.reason, res.body);
            continue;
        }
        if (res.vouch) {
            /* A widget visitor's name, vouched for or not (WEB-WIDGET.md §3c). */
            ocd_job *j = ocd_job_new(OCD_JOB_WIDGET_VOUCHED, 0);
            if (!j) continue;
            j->user_id = res.check_tag;
            j->owh_ok = res.ok ? 1 : 0;
            ocd_dbwriter_submit(dbw, j);
            continue;
        }
        if (res.check_tag) {
            owh_wait **pp = &ocd_nl_owh_waits, *x = NULL;
            for (; *pp; pp = &(*pp)->next)
                if ((*pp)->tag == res.check_tag) { x = *pp; *pp = x->next; break; }
            if (!x) continue;
            conn *c = ocd_nl_find_by_id(conns, x->conn_id);
            if (c && res.ok) {
                ocd_job *j = ocd_job_new(OCD_JOB_OUTWH_CREATE, x->conn_id);
                if (j) {
                    j->user_id = x->user_id;
                    j->owh_url = strdup(x->url);
                    j->owh_events = strdup(x->events);
                    j->owh_n_channels = x->n_channels;
                    memcpy(j->owh_channels, x->channels, sizeof j->owh_channels);
                    memcpy(j->owh_secret, x->secret, sizeof j->owh_secret);
                    j->owh_verified = 1;
                    ocd_dbwriter_submit(dbw, j);
                }
            } else if (c) {
                ocw_error e = { OCW_ERR_WEBHOOK_UNVERIFIED, 0, { NULL, 0 }, ocw_slice_str("the endpoint did not answer the check") };
                ocw_wbuf w;
                ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
                if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
            }
            ocd_nl_owh_wait_free(x);
            continue;
        }
        ocd_job *j = ocd_job_new(OCD_JOB_OUTWH_DONE, 0);
        if (!j) continue;
        j->owh_delivery = res.delivery;
        j->owh_app = (uint8_t)(res.app ? 1 : 0);
        j->owh_ok = res.ok ? 1 : 0;
        j->owh_reason = strdup(res.reason);
        ocd_dbwriter_submit(dbw, j);
    }
    uint64_t now = ocd_nl_now_ms();
    int room = OCD_OUTWH_INFLIGHT_MAX - (o ? ocd_webhooks_out_pending(o) : 0);
    if (ocd_nl_owh_taking || room <= 0 || now - ocd_nl_owh_last_take < 1000) return;
    ocd_job *j = ocd_job_new(OCD_JOB_OUTWH_TAKE, 0);
    if (!j) return;
    j->owh_limit = (uint16_t)room;
    ocd_nl_owh_taking = 1;
    ocd_nl_owh_last_take = now;
    ocd_dbwriter_submit(dbw, j);
}

int ocd_nl_frame_create_webhook(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_create_webhook cw;
    if (ocw_decode_create_webhook(&p, &cw) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_CREATE_WEBHOOK, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = cw.channel_id;
    j->ch_name = cw.label.len ? strndup((const char *)cw.label.ptr, cw.label.len) : strdup("");
    if (!j->ch_name) return -1;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_webhook_state(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_webhook_state sw;
    if (ocw_decode_set_webhook_state(&p, &sw) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_WEBHOOK_STATE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->message_id = sw.webhook_id;
    j->hook_disabled = sw.disabled;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_rotate_webhook(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_rotate_webhook rw;
    if (ocw_decode_rotate_webhook(&p, &rw) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_ROTATE_WEBHOOK, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->message_id = rw.webhook_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_list_webhooks(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_list_webhooks lw;
    if (ocw_decode_list_webhooks(&p, &lw) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_WEBHOOKS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->channel_id = lw.channel_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_create_outgoing_webhook(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    ocd_job *j = NULL;
    if (hdr.msg_type == OCW_MSG_CREATE_OUTGOING_WEBHOOK) {
        ocw_create_outgoing_webhook m;
        if (ocw_decode_create_outgoing_webhook(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_OUTWH_CREATE, c->conn_id))) return -1;
        j->owh_url = ocd_nl_slice_dup(m.url);
        j->owh_events = ocd_nl_slice_dup(m.events);
        j->owh_n_channels = m.n_channels;
        memcpy(j->owh_channels, m.channels, m.n_channels * sizeof m.channels[0]);
    } else if (hdr.msg_type == OCW_MSG_LIST_OUTGOING_WEBHOOKS) {
        if (!(j = ocd_job_new(OCD_JOB_OUTWH_LIST, c->conn_id))) return -1;
    } else if (hdr.msg_type == OCW_MSG_SET_OUTGOING_WEBHOOK) {
        ocw_set_outgoing_webhook m;
        if (ocw_decode_set_outgoing_webhook(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_OUTWH_SET, c->conn_id))) return -1;
        j->owh_id = m.webhook_id;
        j->owh_enabled = m.enabled ? 1 : 0;
    } else {
        ocw_delete_outgoing_webhook m;
        if (ocw_decode_delete_outgoing_webhook(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_OUTWH_DELETE, c->conn_id))) return -1;
        j->owh_id = m.webhook_id;
    }
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_delete_webhook(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_delete_webhook dw;
    if (ocw_decode_delete_webhook(&p, &dw) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_DELETE_WEBHOOK, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->message_id = dw.webhook_id;   /* id carried in message_id */
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_outwh_check(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Checked by the writer: the endpoint is asked next, off the loop. */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    ocd_webhooks_out *o = __atomic_load_n(&ocd_nl_owh, __ATOMIC_ACQUIRE);
    owh_wait *x = c && o ? calloc(1, sizeof *x) : NULL;
    if (!x) {
        if (c) {
            ocw_error e = { OCW_ERR_INTERNAL, 0, { NULL, 0 }, ocw_slice_str("outgoing webhooks are not available") };
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
        }
        return;
    }
    x->tag = ++g_owh_tag;
    x->conn_id = r->conn_id;
    x->user_id = r->user_id;
    x->url = strdup(r->owh_url ? r->owh_url : "");
    x->events = strdup(r->owh_events ? r->owh_events : "");
    x->n_channels = r->owh_n_channels;
    memcpy(x->channels, r->owh_channels, sizeof x->channels);
    memcpy(x->secret, r->owh_secret, sizeof x->secret);
    x->next = ocd_nl_owh_waits;
    ocd_nl_owh_waits = x;
    ocd_webhooks_out_check(o, x->tag, x->url, x->secret);
}

void ocd_nl_result_outwh_secret(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Saved: its secret to the connection that made it, once. */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    char text[2 * OCD_OUTWH_SECRET_LEN + 1];
    ocd_owh_secret_text(r->owh_secret, text);
    ocw_outgoing_webhook_secret m = { r->message_id, { (const uint8_t *)text, strlen(text) } };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_outgoing_webhook_secret(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    for (volatile char *z = text; z < text + sizeof text; z++) *z = 0;
}

void ocd_nl_result_outwh_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    size_t n = r->n_owh_rows > OCW_OUTWH_LIST_MAX ? OCW_OUTWH_LIST_MAX : r->n_owh_rows;
    ocw_outgoing_webhook_entry *ents = n ? calloc(n, sizeof *ents) : NULL;
    if (n && !ents) return;
    for (size_t i = 0; i < n; i++) {
        const ocd_outwh_row *o = &r->owh_rows[i];
        ents[i].webhook_id = o->id;
        ents[i].url = ocw_slice_str(o->url ? o->url : "");
        ents[i].events = ocw_slice_str(o->events ? o->events : "");
        ents[i].enabled = o->enabled;
        ents[i].disabled_reason = ocw_slice_str(o->disabled_reason ? o->disabled_reason : "");
        ents[i].created_by = o->created_by;
        ents[i].created_at_ms = o->created_at_ms;
        ents[i].n_channels = o->n_channels;
        memcpy(ents[i].channels, o->channels, o->n_channels * sizeof o->channels[0]);
    }
    ocw_outgoing_webhook_list l = { (uint16_t)n, ents };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_outgoing_webhook_list(&w, OCW_PROTOCOL_VERSION, &l) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    free(ents);
}

void ocd_nl_result_outwh_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("outgoing webhook refused") };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_outwh_due(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)ep; (void)conns;
    /* Due deliveries, to the worker; the next take once it has room. */
    ocd_webhooks_out *o = __atomic_load_n(&ocd_nl_owh, __ATOMIC_ACQUIRE);
    ocd_nl_owh_taking = 0;
    for (size_t i = 0; i < r->n_owh_due; i++) {
        if (r->owh_due[i].inws) ocd_nl_apprt_event(dbw, &r->owh_due[i]);   /* an in-workspace app's: to its runtime */
        else if (o) ocd_webhooks_out_deliver(o, &r->owh_due[i]);
    }
}

void ocd_nl_result_webhook_created(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Hand the minted token back to the client that asked (shown once). */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    char whhex[2 * OCW_SESSION_TOKEN_LEN + 1];
    ocd_nl_hex_encode(r->session_token, OCW_SESSION_TOKEN_LEN, whhex);
    ocw_webhook_info wi = { r->message_id, r->channel_id,
                           { (const uint8_t *)whhex, strlen(whhex) } };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_webhook_info(&w, OCW_PROTOCOL_VERSION, &wi);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_webhook_posted(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Fan the posted message out to connected members (like SEND_OK)... */
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice body = { r->body, r->body_len };
    ocw_broadcast b = { r->message_id, r->channel_id, r->author_id, r->server_time, 0, body, 0, {{0}}, {0}, r->broadcast_stored, 0, 0, {0}, {0} };
    b.author_name = ocw_slice_str(r->author_name ? r->author_name : "");   /* webhook label (REQ-170) */
    ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &b);
    size_t blen = w.len;
    ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, blen);
    ocd_nl_fanout_actions(ep, conns, r);   /* a webhook can post an action too (REQ-058) */
    /* ...then 200 the webhook sender and close its HTTP connection -- or, for
     * one central forwarded (hookfwd.h), answer it back down the connection. */
    if (r->conn_id & OCD_HOOKFWD_CONN_BIT) {
        char jb[64];
        int jn = snprintf(jb, sizeof jb, "{\"ok\":true,\"message_id\":%llu}\n", (unsigned long long)r->message_id);
        ocd_hookfwd_answer(__atomic_load_n(&ocd_nl_hfw, __ATOMIC_ACQUIRE), r->conn_id, 200, "application/json", jb,
                           jn > 0 ? (size_t)jn : 0);
        return;
    }
    conn *hc = ocd_nl_find_by_id(conns, r->conn_id);
    if (hc) {
        char jb[64];
        int jn = snprintf(jb, sizeof jb, "{\"ok\":true,\"message_id\":%llu}\n",
                          (unsigned long long)r->message_id);
        ocd_nl_http_reply(hc, 200, "application/json", jb, jn > 0 ? (size_t)jn : 0);
        ocd_nl_flush_out(hc);
        ocd_nl_conn_close(ep, conns, hc->fd);
    }
}

void ocd_nl_result_webhook_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = (r->conn_id & OCD_HOOKFWD_CONN_BIT) ? NULL : ocd_nl_find_by_id(conns, r->conn_id);
    if (!c && !(r->conn_id & OCD_HOOKFWD_CONN_BIT)) return;
    if (!c || c->http) {
        int status = 404; const char *msg = "unknown webhook\n";
        if (r->err_code == OCW_ERR_INTERNAL) { status = 500; msg = "error\n"; }
        /* 403, not 404: the token is real and the sender is entitled to use
         * it — the CHANNEL is read-only (REQ-035). Answering "not found"
         * would tell an integration its token had been revoked, which is a
         * different problem with a different fix. */
        else if (r->err_code == OCW_ERR_CHANNEL_ARCHIVED) {
            status = 403; msg = "channel is archived\n";
        }
        if (!c) {     /* forwarded by central: the answer goes back down its connection */
            ocd_hookfwd_answer(__atomic_load_n(&ocd_nl_hfw, __ATOMIC_ACQUIRE), r->conn_id, status, "text/plain", msg, strlen(msg));
            return;
        }
        ocd_nl_http_reply(c, status, "text/plain", msg, strlen(msg));
        ocd_nl_flush_out(c);
        ocd_nl_conn_close(ep, conns, c->fd);
    } else {
        /* CREATE_WEBHOOK failure on a binary client -> ERROR frame. */
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("webhook error") };
        ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    }
}

void ocd_nl_result_webhook_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_webhook_list_entry ents[WEBHOOK_LIST_MAX];
    uint16_t n = 0;
    for (size_t i = 0; i < r->n_whlist && n < WEBHOOK_LIST_MAX; i++) {
        ents[n].webhook_id = r->whlist[i].id;
        ents[n].channel_id = r->whlist[i].channel_id;
        ents[n].label = ocw_slice_str(r->whlist[i].label ? r->whlist[i].label : "");
        ents[n].disabled = r->whlist[i].disabled;
        n++;
    }
    ocw_webhook_list wl = { n, ents };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_webhook_list(&w, OCW_PROTOCOL_VERSION, &wl);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_webhook_deleted(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_webhook_deleted wd = { r->message_id };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_webhook_deleted(&w, OCW_PROTOCOL_VERSION, &wd);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_owh_wait_free(owh_wait *x) {
    if (!x) return;
    free(x->url); free(x->events);
    for (volatile uint8_t *z = x->secret; z < x->secret + sizeof x->secret; z++) *z = 0;
    free(x);
}
