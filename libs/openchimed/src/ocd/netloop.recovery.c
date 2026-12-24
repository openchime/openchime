/* Recently deleted files (REQ-052): listed for whoever may restore them, and
 * one restored, whose answer is the ordinary send's. */
#include "ocd/netloop.priv.h"

#include <stdlib.h>

int ocd_nl_frame_deleted_files(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                               size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    ocd_job *j = NULL;
    if (hdr.msg_type == OCW_MSG_RESTORE_FILE) {
        ocw_restore_file rf;
        if (ocw_decode_restore_file(&p, &rf) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_RESTORE_FILE, c->conn_id))) return -1;
        j->attachment_id = rf.attachment_id;
    } else {
        if (ocw_decode_list_deleted_files(&p) != OCW_OK) return -1;   /* it carries nothing */
        if (!(j = ocd_job_new(OCD_JOB_LIST_DELETED_FILES, c->conn_id))) return -1;
    }
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_deleted_files(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (r->type == OCD_RES_RESTORE_FILE_ERR) {
        ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("that file cannot be restored") };
        if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
        return;
    }
    size_t n = r->n_df_rows > OCW_MAX_DELETED_FILES ? OCW_MAX_DELETED_FILES : r->n_df_rows;
    ocw_deleted_file *f = n ? calloc(n, sizeof *f) : NULL;
    if (n && !f) return;
    for (size_t i = 0; i < n; i++) {
        const struct ocd_deleted_file *d = &r->df_rows[i];
        f[i] = (ocw_deleted_file){ d->id, d->channel_id, ocw_slice_str(d->name ? d->name : ""), d->size,
                                   d->deleted_at, d->deleted_by, d->uploader };
    }
    /* As many as fit, newest first. */
    for (;;) {
        ocw_deleted_files l = { (uint16_t)n, f };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_deleted_files(&w, OCW_PROTOCOL_VERSION, &l) == OCW_OK || !n) break;
        n /= 2;
    }
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    free(f);
}
