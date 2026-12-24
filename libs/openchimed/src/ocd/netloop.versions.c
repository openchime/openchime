/* An edited message's earlier versions (REQ-051): asked for, and answered from
 * the reader thread. */
#include "ocd/netloop.priv.h"

#include <stdlib.h>

int ocd_nl_frame_message_versions(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                                  size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_get_message_versions g;
    if (ocw_decode_get_message_versions(&p, &g) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_MESSAGE_VERSIONS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = g.channel_id;
    j->message_id = g.message_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_message_versions(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    if (r->type == OCD_RES_MESSAGE_VERSIONS_ERR) {
        ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("message versions refused") };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
        return;
    }
    ocw_message_version v[OCW_MAX_MESSAGE_VERSIONS];
    size_t n = r->n_mv_rows > OCW_MAX_MESSAGE_VERSIONS ? OCW_MAX_MESSAGE_VERSIONS : r->n_mv_rows;
    for (size_t i = 0; i < n; i++) {
        v[i].replaced_at = r->mv_rows[i].replaced_at;
        v[i].body.ptr = r->mv_rows[i].body;
        v[i].body.len = r->mv_rows[i].len;
    }
    /* The newest that fit in one frame: long bodies may not all. */
    for (;;) {
        ocw_message_versions m = { r->channel_id, r->message_id, (uint16_t)n, v };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_message_versions(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK) break;
        if (!n) return;
        n--;
    }
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}
