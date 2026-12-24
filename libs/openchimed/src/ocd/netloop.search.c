/* The event loop (netloop.h): search channels (SEARCH-CHANNELS.md) -- made, a
 * query changed, told to their members, named at sign-in, and each message a
 * query matches sent into it as it is posted. */

#include "ocd/netloop.priv.h"

static int take_str(ocw_slice s, char **out) {
    *out = malloc(s.len + 1);
    if (!*out) return -1;
    if (s.len) memcpy(*out, s.ptr, s.len);
    (*out)[s.len] = '\0';
    return 0;
}

int ocd_nl_frame_create_search_channel(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                                       size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_create_search_channel m;
    if (ocw_decode_create_search_channel(&p, &m) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_CREATE_SEARCH_CHANNEL, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->sc_scope = m.scope;
    if (take_str(m.name, &j->ch_name) != 0 || ocd_job_set_body(j, m.query.ptr, m.query.len) != 0) { ocd_job_free(j); return -1; }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_search_query(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                                  size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_search_query m;
    if (ocw_decode_set_search_query(&p, &m) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_SEARCH_QUERY, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = m.channel_id;
    if (ocd_job_set_body(j, m.query.ptr, m.query.len) != 0) { ocd_job_free(j); return -1; }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

/* SEARCH_CHANNEL_INFO, into `buf`; its length, or 0. */
static size_t info_frame(uint8_t *buf, size_t cap, uint64_t ch, const char *query, uint8_t scope, uint64_t creator) {
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, cap);
    ocw_search_channel_info si = { ch, ocw_slice_str(query ? query : ""), scope, creator };
    return ocw_encode_search_channel_info(&w, OCW_PROTOCOL_VERSION, &si) == OCW_OK ? w.len : 0;
}

void ocd_nl_result_search_channel(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    /* Every member, on every device: the channel as it is, and its query. */
    static uint8_t ib[OCW_SEARCH_QUERY_MAX + 128];
    size_t il = info_frame(ib, sizeof ib, r->channel_id, r->sc_query, r->sc_scope, r->sc_creator);
    ocw_channel_info ci;
    memset(&ci, 0, sizeof ci);
    ci.channel_id = r->channel_id;
    ci.kind = OCW_CHANNEL_KIND_SEARCH;
    ci.name = ocw_slice_str(r->ch_name ? r->ch_name : "");
    ci.joined = 1;
    ci.created_at = r->ch_created_at;
    ci.topic = ocw_slice_str("");
    ci.creator_id = r->ch_creator;
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_channel_info(&w, OCW_PROTOCOL_VERSION, &ci) != OCW_OK) return;
    ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, w.len);
    if (il) ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ib, il);
}

void ocd_nl_search_list_infos(int ep, conn **conns, conn *c, const ocd_dbres *r) {
    static uint8_t ib[OCW_SEARCH_QUERY_MAX + 128];
    for (size_t i = 0; c && i < r->n_sc_hits; i++) {
        size_t il = info_frame(ib, sizeof ib, r->sc_hits[i].channel_id, r->sc_hits[i].query, r->sc_hits[i].scope,
                               r->sc_hits[i].creator);
        if (il) ocd_nl_send_bytes(ep, conns, c->fd, ib, il);
    }
}

void ocd_nl_search_hits_fanout(int ep, conn **conns, const ocd_dbres *r) {
    if (!r->n_sc_hits || r->duplicate) return;
    /* The message as each search channel's own, at its top level. */
    for (size_t i = 0; i < r->n_sc_hits; i++) {
        ocw_broadcast b = { r->message_id, r->sc_hits[i].channel_id, r->author_id, r->server_time, OCW_MSG_KIND_MESSAGE,
                           { r->body, r->body_len }, 0, {{0}}, ocw_slice_str(r->author_name ? r->author_name : ""), 0, 0, 0, {0}, {0} };
        ocd_nl_broadcast_set_attach(&b, r->attach, r->n_attach);
        ocw_wbuf w;
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &b) != OCW_OK) continue;
        ocd_nl_fanout_members(ep, conns, r->sc_hits[i].members, r->sc_hits[i].n_members, 0, ocd_nl_enc, w.len);
    }
}
