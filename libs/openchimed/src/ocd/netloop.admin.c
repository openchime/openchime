/* The event loop (netloop.h): an owner's and an admin's requests -- alerts,
 * the audit log, usage and storage. */

#include "ocd/netloop.priv.h"
#include "ocd/heavy_budget.h"

int ocd_nl_frame_audit_query(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_audit_query aq;
    if (ocw_decode_audit_query(&p, &aq) != OCW_OK) return -1;
    /* Owner/admin only; checked in the writer against the current role. */
    ocd_job *j = ocd_job_new(OCD_JOB_AUDIT_QUERY, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->audit_limit = aq.limit ? aq.limit : 50;
    j->audit_before_ms = aq.before_ms;
    j->audit_family = aq.family;
    j->audit_actor = aq.actor_id;
    if (aq.action.len && ocd_job_set_body(j, aq.action.ptr, aq.action.len) != 0) { ocd_job_free(j); return -1; }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_alerts_list(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    /* Critical failures (REQ-263), owner/admin only, checked by the
     * writer on the current role as the storage report is. */
    ocw_alert_ack ack = { 0 };
    if (hdr.msg_type == OCW_MSG_ALERT_ACK && ocw_decode_alert_ack(&p, &ack) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(hdr.msg_type == OCW_MSG_ALERTS_LIST ? OCD_JOB_ALERTS_LIST : OCD_JOB_ALERT_ACK,
                           c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->alert_id = ack.alert_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_usage_req(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    /* Owner/admin only (REQ-043), checked in the writer on the current
     * role, as the storage report is. */
    ocw_usage_req ur;
    if (ocw_decode_usage_req(&p, &ur) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_USAGE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->usage_days = ur.days;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_storage_status_req(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr; (void)p;
    /* Owner/admin only (REQ-214). The check lives in the writer, which
     * reads the user's CURRENT role, rather than here — the same shape
     * as SET_ROLE and the other admin operations. A role revoked
     * mid-session therefore takes effect immediately. */
    ocd_job *j = ocd_job_new(OCD_JOB_STORAGE_STATUS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_storage_status(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    /* The writer knows the database half; free space comes from the net
     * thread's cached statvfs sample, so the two halves meet here. */
    ocw_storage_status ss;
    memset(&ss, 0, sizeof ss);
    ss.total_bytes  = ocd_nl_sstat.total_bytes;
    ss.avail_bytes  = ocd_nl_sstat.avail_bytes;
    ss.attach_bytes = r->st_attach_bytes;
    ss.attach_count = r->st_attach_count;
    ss.reclaimed_orphan  = r->st_rec_orphan;
    ss.reclaimed_expired = r->st_rec_expired;
    ss.reclaimed_evicted = r->st_rec_evicted;
    ss.last_reclaim_ms   = r->st_last_reclaim_ms;
    ss.max_age_days   = ocd_nl_spol.max_age_ms / (24ull * 3600 * 1000);
    ss.reserve_bytes  = ocd_nl_spol.reserve_bytes;
    ss.evict_enabled  = (uint8_t)ocd_nl_spol.evict_enabled;
    ss.under_pressure = (uint8_t)ocd_storage_under_pressure(&ocd_nl_sstat, &ocd_nl_spol);
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_storage_status(&w, OCW_PROTOCOL_VERSION, &ss);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_audit_page(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_audit_entry ents[OCW_AUDIT_PAGE_MAX];
    uint16_t n = 0;
    for (size_t i = 0; i < r->n_audit && n < OCW_AUDIT_PAGE_MAX; i++, n++) {
        const ocd_audit_row *a = &r->audit[i];
        ents[n].at_ms     = a->at_ms;
        ents[n].actor_id  = a->actor_id;
        ents[n].target_id = a->target_id;
        ents[n].family    = a->family;
        ents[n].outcome   = a->outcome;
        ents[n].actor_name = ocw_slice_str(a->actor_name ? a->actor_name : "");
        ents[n].action     = ocw_slice_str(a->action ? a->action : "");
        ents[n].target     = ocw_slice_str(a->target ? a->target : "");
        ents[n].detail     = ocw_slice_str(a->detail ? a->detail : "");
        ents[n].channel_id = a->channel_id;
    }
    ocw_audit_page pg = { n, ents };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_audit_page(&w, OCW_PROTOCOL_VERSION, &pg);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_audit_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("audit query denied") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_alerts_summary(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* To every owner and admin connected (REQ-263): at a change, and at
     * their sign-in (AUTH_OK). */
    ocw_alerts_summary sm = { r->alerts_unacked, r->alerts_current };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_alerts_summary(&w, OCW_PROTOCOL_VERSION, &sm);
    for (size_t i = 0; i < r->n_members; i++) ocd_nl_send_to_user(ep, conns, r->members[i], 0, ocd_nl_enc, w.len);
}

void ocd_nl_result_alerts(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    static ocw_alert rows[OCW_MAX_ALERTS];
    size_t n = r->n_alert_rows < OCW_MAX_ALERTS ? r->n_alert_rows : OCW_MAX_ALERTS;
    for (size_t i = 0; i < n; i++) {
        const struct ocd_alert_row *a = &r->alert_rows[i];
        rows[i] = (ocw_alert){ a->id, a->first_ms, a->last_ms, a->count, a->current, a->acked,
                              ocw_slice_str(a->key), ocw_slice_str(a->message) };
    }
    ocw_alerts al = { (uint16_t)n, rows };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_alerts(&w, OCW_PROTOCOL_VERSION, &al) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_alerts_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("alerts are for owners and admins") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_usage(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c || !r->usage) return;
    const ocd_usage_report *u = r->usage;
    ocw_usage_channel ch[OCW_USAGE_TOP_CHANNELS];
    for (uint16_t i = 0; i < u->n_channels; i++)
        ch[i] = (ocw_usage_channel){ u->ch_id[i], u->ch_messages[i], u->ch_private[i], ocw_slice_str(u->ch_name[i]) };
    /* And the heavy work's memory, as it is now (heavy_budget.h). */
    ocd_heavy_status hs;
    ocd_heavy_status_get(ocd_heavy_global(), &hs);
    ocw_usage us = { u->days, u->n_days, u->day, u->n_weeks, u->week, u->n_channels, ch,
                     (uint32_t)(hs.budget >> 20), (uint32_t)((hs.held + (1u << 20) - 1) >> 20), { 0 } };
    for (int i = 0; i < OCW_HEAVY_STREAMS && i < OCD_HEAVY_STREAMS; i++) us.heavy_waiting[i] = hs.waiting[i];
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_usage(&w, OCW_PROTOCOL_VERSION, &us) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_usage_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("usage is for owners and admins") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_storage_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("storage status denied") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_storage_maint(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)ep; (void)conns; (void)dbw;
    /* The rows are already tombstoned; delete the bytes off-thread. These
     * are fire-and-forget (conn_id 0) — no connection is waiting, and a
     * failed delete simply leaves a blob the next orphan sweep will retry. */
    for (size_t i = 0; i < r->n_reclaim; i++) {
        ocd_xfer_job *dj = ocd_xfer_job_new(OCD_XFER_DELETE, 0);
        if (!dj) break;
        dj->key = strdup(r->reclaim[i].storage_key ? r->reclaim[i].storage_key : "");
        dj->attachment_id = r->reclaim[i].attachment_id;
        if (!dj->key) { ocd_xfer_job_free(dj); break; }
        ocd_xferpool_submit(ocd_nl_xfers, dj);
    }
    if (r->n_reclaim)
        fprintf(stderr, "openchimed: storage maintenance reclaimed %zu blob(s) "
                        "(%llu read-aloud, %llu previews, %llu orphaned, %llu expired, %llu evicted); %llu MB free\n",
                r->n_reclaim,
                (unsigned long long)r->maint_renders,
                (unsigned long long)r->maint_previews,
                (unsigned long long)r->maint_orphans,
                (unsigned long long)r->maint_expired,
                (unsigned long long)r->maint_evicted,
                (unsigned long long)(ocd_nl_sstat.avail_bytes / (1024 * 1024)));
}

void ocd_nl_result_alert_prefs(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    ocw_slice terms[OCW_MAX_KEYWORDS];
    for (uint8_t i = 0; i < r->al_n_terms; i++) terms[i] = ocw_slice_str(r->al_terms[i]);
    ocw_alert_prefs ap = { r->al_n_terms, terms, r->al_n_people, r->al_people };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_alert_prefs(&w, OCW_PROTOCOL_VERSION, &ap);
    ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, w.len);
}
