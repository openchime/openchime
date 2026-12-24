/* The event loop (netloop.h): drafts, scheduled messages and reminders
 * (REQ-223, REQ-224). */

#include "ocd/netloop.priv.h"

static uint64_t sched_tick(void) { return ocd_nl_sched_tick_ms; }

/* Scheduled messages (REQ-224, ARCH-102), on their OWN interval. Storage
 * maintenance's five minutes is not a send time: a message scheduled for 09:00
 * arriving at 09:04 is a different product. Fifteen seconds is close enough that
 * nobody notices, and far enough apart that an idle workspace is not paying for
 * a query it never needs.
 *
 * Raised again immediately whenever one fires, so a backlog drains at queue
 * speed rather than one per tick — the flag is set by the result path below. */
void ocd_nl_maybe_fire_scheduled(ocd_dbwriter *dbw) {
    uint64_t now = ocd_nl_now_ms();
    if (!ocd_nl_sched_more && ocd_nl_last_sched_ms && now - ocd_nl_last_sched_ms < sched_tick()) return;
    ocd_nl_last_sched_ms = now;
    ocd_nl_sched_more = 0;
    ocd_job *j = ocd_job_new(OCD_JOB_FIRE_SCHEDULED, 0);   /* no connection owns this */
    if (j) ocd_dbwriter_submit(dbw, j);
    /* Reminders on the same tick (REQ-283): within it of their time. */
    ocd_job *rj = ocd_job_new(OCD_JOB_FIRE_REMINDERS, 0);
    if (rj) ocd_dbwriter_submit(dbw, rj);
    /* And timed mutes that have run out (REQ-137), on the same tick. */
    ocd_job *mj = ocd_job_new(OCD_JOB_EXPIRE_MUTES, 0);
    if (mj) ocd_dbwriter_submit(dbw, mj);
    /* And daily recaps that have come due (REQ-310), on the same tick. */
    ocd_job *rcj = ocd_job_new(OCD_JOB_RECAP_DUE, 0);
    if (rcj) ocd_dbwriter_submit(dbw, rcj);
    /* And the email that has come due (REQ-365, REQ-366), on the same tick; the
     * outbox's worker looks then too, at what a sign-in or an invitation owed. */
    if (ocd_config_get()->email.provider != OCD_EMAIL_NONE) {
        ocd_job *ej = ocd_job_new(OCD_JOB_EMAIL_DUE, 0);
        if (ej) ocd_dbwriter_submit(dbw, ej);
    }
    ocd_nl_email_wake();
}

int ocd_nl_frame_schedule_message(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_schedule_message sm;
    if (ocw_decode_schedule_message(&p, &sm) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SCHEDULE, c->conn_id);
    if (!j) return -1;
    size_t bl = sm.body.len < OCW_MAX_BODY_SIZE ? sm.body.len : OCW_MAX_BODY_SIZE;
    j->user_id = c->user_id; j->channel_id = sm.channel_id;
    j->parent_id = sm.thread_root; j->sched_at_ms = sm.send_at_ms;
    if (bl) { j->body = malloc(bl); if (!j->body) return -1;
              memcpy(j->body, sm.body.ptr, bl); }
    j->body_len = bl;
    ocd_nl_submit_content(ep, conns, dbw, j, "schedule", c->conn_id);
    return FRAME_NEXT;
}

int ocd_nl_frame_list_scheduled(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr; (void)p;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_SCHEDULED, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_cancel_scheduled(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_cancel_scheduled cs;
    if (ocw_decode_cancel_scheduled(&p, &cs) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_CANCEL_SCHEDULED, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->message_id = cs.id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_update_scheduled(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_update_scheduled us;
    if (ocw_decode_update_scheduled(&p, &us) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_UPDATE_SCHEDULED, c->conn_id);
    if (!j) return -1;
    size_t bl = us.body.len < OCW_MAX_BODY_SIZE ? us.body.len : OCW_MAX_BODY_SIZE;
    j->user_id = c->user_id; j->message_id = us.id; j->sched_at_ms = us.send_at_ms;
    if (bl) { j->body = malloc(bl); if (!j->body) return -1;
              memcpy(j->body, us.body.ptr, bl); }
    j->body_len = bl;
    ocd_nl_submit_content(ep, conns, dbw, j, "schedule", c->conn_id);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_draft(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_draft sd;
    if (ocw_decode_set_draft(&p, &sd) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_DRAFT, c->conn_id);
    if (!j) return -1;
    size_t bl = sd.body.len < OCW_DRAFT_BODY_MAX ? sd.body.len : OCW_DRAFT_BODY_MAX;
    j->user_id    = c->user_id;
    j->channel_id = sd.channel_id;
    j->parent_id  = sd.thread_root;
    if (bl) {
        j->body = malloc(bl);
        if (!j->body) return -1;
        memcpy(j->body, sd.body.ptr, bl);
    }
    j->body_len = bl;          /* 0 is the DELETE form, not a decode failure */
    {   /* Who it is for, when it is not for a channel yet (REQ-229). */
        size_t rl = sd.recipients.len < 160 ? sd.recipients.len : 160;
        j->recipients = strndup((const char *)sd.recipients.ptr, rl);
    }
    /* A named draft (REQ-223): its id, and its name, cut to the cap. */
    j->draft_id = sd.draft_id;
    if (sd.name.len) {
        size_t nl = sd.name.len < OCW_DRAFT_NAME_MAX ? sd.name.len : OCW_DRAFT_NAME_MAX;
        j->draft_name = strndup((const char *)sd.name.ptr, nl);
    }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_list_drafts(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr; (void)p;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_DRAFTS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_reminder_due(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* A reminder come due (REQ-283): the owner's connections hear it as an
     * activity entry of its own kind, and their devices are woken through
     * push as for a mention, so a pause or quiet hours hold it back. */
    if (!r->user_id) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_activity_entry ae = { OCW_ACT_REMINDER, r->message_id, r->channel_id, 0, r->server_time,
                             { NULL, 0 }, 0 };
    if (r->todo_reminder) {   /* a to-do item's: its id and its text */
        ae.kind = OCW_ACT_TODO; ae.channel_id = 0;
        ae.text = ocw_slice_str(r->todo_text ? r->todo_text : "");
    }
    if (ocw_encode_activity_entry(&w, OCW_PROTOCOL_VERSION, &ae) != OCW_OK) return;
    size_t len = w.len;
    for (conn *t = ocd_nl_user_head(r->user_id), *next; t; t = next) {
        next = t->u_next;
        ocd_nl_send_bytes(ep, conns, t->fd, ocd_nl_enc, len);
    }
    if (ocd_nl_demo_ok(OCD_DL_PUSH, 0)) ocd_push_notify_reminder(ocd_nl_cur_push(), r->channel_id, r->user_id);
}

void ocd_nl_result_scheduled(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* To every connection of the author, INCLUDING the one that asked: this
     * is an acknowledgement as much as a sync, and unlike a draft it cannot
     * overwrite anything being typed. */
    ocw_scheduled sc = { r->sched.id, r->sched.channel_id, r->sched.thread_root,
                        r->sched.send_at_ms, r->sched.created_ms, r->sched.state,
                        ocw_slice_str(r->sched.fail_reason ? r->sched.fail_reason : ""),
                        ocw_slice_str(r->sched.body ? r->sched.body : "") };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_scheduled(&w, OCW_PROTOCOL_VERSION, &sc);
    size_t len = w.len;
    ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, len);
}

void ocd_nl_result_scheduled_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    for (size_t i = 0; i < r->n_scheds && conns[c->fd]; i++) {
        ocw_scheduled sc = { r->scheds[i].id, r->scheds[i].channel_id,
                            r->scheds[i].thread_root, r->scheds[i].send_at_ms,
                            r->scheds[i].created_ms, r->scheds[i].state,
                            ocw_slice_str(r->scheds[i].fail_reason ? r->scheds[i].fail_reason : ""),
                            ocw_slice_str(r->scheds[i].body ? r->scheds[i].body : "") };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_scheduled(&w, OCW_PROTOCOL_VERSION, &sc) == OCW_OK)
            ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    }
    if (conns[c->fd]) {
        ocw_scheduled_list term = { (uint16_t)r->n_scheds };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_encode_scheduled_list(&w, OCW_PROTOCOL_VERSION, &term);
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    }
}

void ocd_nl_result_draft(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* To the user's OTHER connections only (ARCH-101). The device that wrote
     * it already has the text, and echoing it back is how a client ends up
     * overwriting the composer somebody is still typing in. */
    ocw_draft d = { r->draft.id, r->draft.channel_id, r->draft.thread_root,
                   r->draft.updated_ms,
                   ocw_slice_str(r->draft.recipients ? r->draft.recipients : ""),
                   ocw_slice_str(r->draft.body ? r->draft.body : ""),
                   ocw_slice_str(r->draft.name ? r->draft.name : "") };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_draft(&w, OCW_PROTOCOL_VERSION, &d);
    size_t len = w.len;
    /* A named draft goes to the device that wrote it too: the server gave it
     * its id, which that device needs to load, replace or delete it. */
    int named = r->draft.name && r->draft.name[0];
    ocd_nl_send_to_user(ep, conns, r->user_id, named ? 0 : r->conn_id, ocd_nl_enc, len);
}

void ocd_nl_result_drafts(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* The list, to the connection that asked: N drafts then the terminator,
     * the same shape the saved-items listing uses. */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    for (size_t i = 0; i < r->n_drafts && conns[c->fd]; i++) {
        ocw_draft d = { r->drafts[i].id, r->drafts[i].channel_id,
                       r->drafts[i].thread_root, r->drafts[i].updated_ms,
                       ocw_slice_str(r->drafts[i].recipients ? r->drafts[i].recipients : ""),
                       ocw_slice_str(r->drafts[i].body ? r->drafts[i].body : ""),
                       ocw_slice_str(r->drafts[i].name ? r->drafts[i].name : "") };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_draft(&w, OCW_PROTOCOL_VERSION, &d) == OCW_OK)
            ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    }
    if (conns[c->fd]) {
        ocw_drafts term = { (uint16_t)r->n_drafts };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_encode_drafts(&w, OCW_PROTOCOL_VERSION, &term);
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    }
}
