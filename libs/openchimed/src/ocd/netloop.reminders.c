/* Reminders (REQ-283): asked for, changed, and the creator's list sent to
 * every connection of theirs. */
#include "ocd/netloop.priv.h"

#include <stdlib.h>
#include <string.h>

int ocd_nl_frame_set_reminder(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                              size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_reminder sr;
    if (ocw_decode_set_reminder(&p, &sr) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_REMINDER, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->message_id = sr.reminder_id;
    j->rem_op = sr.op;
    j->rem_user = sr.target_user_id;
    j->rem_channel = sr.target_channel_id;
    j->rem_message = sr.message_id;
    j->rem_at = sr.at_ms;
    j->rem_repeat = sr.repeat;
    j->rem_text = malloc(sr.text.len + 1);
    if (j->rem_text) { if (sr.text.len) memcpy(j->rem_text, sr.text.ptr, sr.text.len); j->rem_text[sr.text.len] = '\0'; }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_reminders(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    if (r->type == OCD_RES_REMINDER_ERR) {
        conn *c = ocd_nl_find_by_id(conns, r->conn_id);
        if (!c) return;
        ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("reminder refused") };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
        return;
    }
    if (!r->user_id) return;
    size_t n = r->n_rem_rows > OCW_MAX_REMINDERS ? OCW_MAX_REMINDERS : r->n_rem_rows;
    ocw_reminder_entry *e = n ? calloc(n, sizeof *e) : NULL;
    if (n && !e) return;
    for (size_t i = 0; i < n; i++) {
        e[i].reminder_id = r->rem_rows[i].id;
        e[i].target_user_id = r->rem_rows[i].target_user;
        e[i].target_channel_id = r->rem_rows[i].target_channel;
        e[i].message_id = r->rem_rows[i].message_id;
        e[i].next_at_ms = r->rem_rows[i].next_at;
        e[i].repeat = r->rem_rows[i].repeat;
        e[i].text = ocw_slice_str(r->rem_rows[i].text ? r->rem_rows[i].text : "");
    }
    ocw_reminders l = { (uint16_t)n, e };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_reminders(&w, OCW_PROTOCOL_VERSION, &l) == OCW_OK)
        ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, w.len);
    free(e);
}
