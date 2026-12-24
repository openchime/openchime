/* Workspace linkifiers (MARKDOWN.md §4): changed by an owner or admin, the
 * list told after sign-in and to everyone on a change. */
#include "ocd/netloop.priv.h"

#include <stdlib.h>
#include <string.h>

int ocd_nl_frame_set_linkifier(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                               size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_linkifier sl;
    if (ocw_decode_set_linkifier(&p, &sl) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_LINKIFIER, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->message_id = sl.linkifier_id;
    j->lk_op = sl.op;
    j->lk_position = sl.position;
    j->lk_pattern = malloc(sl.pattern.len + 1);
    j->lk_address = malloc(sl.address.len + 1);
    if (j->lk_pattern) { if (sl.pattern.len) memcpy(j->lk_pattern, sl.pattern.ptr, sl.pattern.len); j->lk_pattern[sl.pattern.len] = '\0'; }
    if (j->lk_address) { if (sl.address.len) memcpy(j->lk_address, sl.address.ptr, sl.address.len); j->lk_address[sl.address.len] = '\0'; }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

/* The list as a frame, into ocd_nl_enc: its length, or 0. */
size_t ocd_nl_linkifiers_frame(const ocd_dbres *r) {
    ocw_linkifier_entry e[OCW_MAX_LINKIFIERS];
    size_t n = r->n_lk_rows > OCW_MAX_LINKIFIERS ? OCW_MAX_LINKIFIERS : r->n_lk_rows;
    for (size_t i = 0; i < n; i++)
        e[i] = (ocw_linkifier_entry){ r->lk_rows[i].id, r->lk_rows[i].position,
                                      ocw_slice_str(r->lk_rows[i].pattern ? r->lk_rows[i].pattern : ""),
                                      ocw_slice_str(r->lk_rows[i].address ? r->lk_rows[i].address : "") };
    ocw_linkifiers l = { (uint16_t)n, e };
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    return ocw_encode_linkifiers(&w, OCW_PROTOCOL_VERSION, &l) == OCW_OK ? w.len : 0;
}

void ocd_nl_result_linkifiers(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    if (r->type == OCD_RES_LINKIFIER_ERR) {
        conn *c = ocd_nl_find_by_id(conns, r->conn_id);
        if (!c) return;
        ocw_wbuf w;
        ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("linkifier refused") };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
        return;
    }
    size_t len = ocd_nl_linkifiers_frame(r);
    if (len) ocd_nl_send_to_all_authed(ep, conns, ocd_nl_enc, len);
}
