/* The event loop (netloop.h): the workspace's custom emoji. */

#include "ocd/netloop.priv.h"

int ocd_nl_frame_list_emoji(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    if (ocw_decode_list_emoji(&p) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_EMOJI, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_add_emoji(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_add_emoji ae;
    if (ocw_decode_add_emoji(&p, &ae) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_ADD_EMOJI, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->message_id = ae.attachment_id;
    j->ch_name = ae.name.len ? strndup((const char *)ae.name.ptr, ae.name.len) : strdup("");
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_rename_emoji(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_rename_emoji re;
    if (ocw_decode_rename_emoji(&p, &re) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_RENAME_EMOJI, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->ch_name = ocd_nl_slice_dup(re.name);
    j->pf_name = ocd_nl_slice_dup(re.new_name);
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_delete_emoji(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_delete_emoji de;
    if (ocw_decode_delete_emoji(&p, &de) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_DELETE_EMOJI, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->ch_name = de.name.len ? strndup((const char *)de.name.ptr, de.name.len) : strdup("");
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_emoji_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* To the asker, and — when the catalogue CHANGED (ch_fanout) — to everyone
     * else too: an emoji nobody else's picker knows about is one they cannot use,
     * and a deleted one they would render as a broken image. */
    ocw_emoji_entry ents[OCW_MAX_CUSTOM_EMOJI];
    uint16_t n = 0;
    for (size_t i = 0; i < r->n_elist && n < OCW_MAX_CUSTOM_EMOJI; i++) {
        ents[n].name = ocw_slice_str(r->elist[i].name ? r->elist[i].name : "");
        ents[n].attachment_id = r->elist[i].attachment_id;
        ents[n].created_by = r->elist[i].created_by;
        ents[n].created_at = r->elist[i].created_at;
        ents[n].n_aliases = 0;
        for (uint8_t k = 0; k < r->elist[i].n_aliases && k < OCW_MAX_EMOJI_ALIASES; k++)
            ents[n].aliases[ents[n].n_aliases++] = ocw_slice_str(r->elist[i].aliases[k] ? r->elist[i].aliases[k] : "");
        n++;
    }
    ocw_emoji_list el = { n, ents };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_emoji_list(&w, OCW_PROTOCOL_VERSION, &el);
    size_t len = w.len;
    if (r->ch_fanout) {
        ocd_nl_send_to_all_authed(ep, conns, ocd_nl_enc, len);
    } else {
        conn *c = ocd_nl_find_by_id(conns, r->conn_id);
        if (c) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, len);
    }
}
