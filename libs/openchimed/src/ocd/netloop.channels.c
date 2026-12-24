/* The event loop (netloop.h): channels -- creating and changing them, joining,
 * their managers and groups, and inviting people into one. */

#include "ocd/netloop.priv.h"

int ocd_nl_frame_create_channel(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_create_channel cc;
    if (ocw_decode_create_channel(&p, &cc) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_CREATE_CHANNEL, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->ch_is_public = cc.is_public;
    j->ch_name = malloc(cc.name.len + 1);
    if (!j->ch_name) return -1;
    if (cc.name.len) memcpy(j->ch_name, cc.name.ptr, cc.name.len);
    j->ch_name[cc.name.len] = '\0';
    j->ch_topic = ocd_nl_slice_dup(cc.topic);          /* as of 63 */
    j->ch_descr = ocd_nl_slice_dup(cc.description);
    if (!j->ch_topic || !j->ch_descr) { ocd_job_free(j); return -1; }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_list_channels(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    if (ocw_decode_list_channels(&p) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_CHANNELS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_join_channel(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    ocw_channel_ref cr;
    if (ocw_decode_join_channel(&p, &cr) != OCW_OK) return -1;
    int jt = (hdr.msg_type == OCW_MSG_JOIN_CHANNEL) ? OCD_JOB_JOIN_CHANNEL : OCD_JOB_LEAVE_CHANNEL;
    ocd_job *j = ocd_job_new(jt, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = cr.channel_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

/* CHANNEL_VISITED: stamped by the writer; nothing is answered. */
int ocd_nl_frame_channel_visited(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_channel_ref cr;
    if (ocw_decode_channel_visited(&p, &cr) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_CHANNEL_VISITED, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = cr.channel_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_channel_add_manager(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    ocw_channel_member_op mo;
    if (ocw_decode_channel_manager_op(&p, &mo) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(hdr.msg_type == OCW_MSG_CHANNEL_ADD_MANAGER ? OCD_JOB_CHANNEL_ADD_MANAGER
                                                                      : OCD_JOB_CHANNEL_REMOVE_MANAGER,
                           c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = mo.channel_id;
    j->target_user_id = mo.user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_update_channel(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_update_channel uc;
    if (ocw_decode_update_channel(&p, &uc) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_UPDATE_CHANNEL, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = uc.channel_id;
    j->chup_op = uc.op;
    j->ch_name = malloc(uc.value.len + 1);
    if (!j->ch_name) return -1;
    if (uc.value.len) memcpy(j->ch_name, uc.value.ptr, uc.value.len);
    j->ch_name[uc.value.len] = '\0';
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_channel_add_group(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    ocw_channel_group_op cg;
    if (ocw_decode_channel_group_op(&p, &cg) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(hdr.msg_type == OCW_MSG_CHANNEL_ADD_GROUP ? OCD_JOB_CHANNEL_ADD_GROUP
                                                                     : OCD_JOB_CHANNEL_REMOVE_GROUP,
                           c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = cg.channel_id;
    j->group_id = cg.group_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_get_channel_description(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_get_channel_description gd;
    if (ocw_decode_get_channel_description(&p, &gd) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_GET_CHANNEL_DESCRIPTION, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = gd.channel_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_get_channel_info(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_get_channel_info gi;
    if (ocw_decode_get_channel_info(&p, &gi) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_GET_CHANNEL_INFO, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = gi.channel_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_channel_info(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    if (r->pdm_open) { ocd_nl_pdm_opened(ep, conns, r); return; }
    /* One filler for all three sends below. Designated, not positional: adding
     * `n_peers`/`peers` for group DMs (REQ-056) to the middle of a positional
     * initializer is how the notify-prefs frame silently sent its entry count as
     * the new field earlier today. */
    #define CHINFO(dst, peer, joined_flag) do {                                  \
        memset(&(dst), 0, sizeof (dst));                                         \
        (dst).channel_id = r->channel_id;                                        \
        (dst).kind       = r->ch_kind;                                           \
        (dst).name       = ocw_slice_str(r->ch_name ? r->ch_name : "");           \
        (dst).is_public  = r->ch_is_public;                                      \
        (dst).joined     = (joined_flag);                                        \
        (dst).created_at = r->ch_created_at;                                     \
        (dst).peer_id    = (peer);                                               \
        (dst).topic      = ocw_slice_str(r->ch_topic ? r->ch_topic : "");         \
        (dst).archived   = r->ch_archived;                                       \
        (dst).post_policy = r->ch_post_policy;                                   \
        (dst).n_peers    = r->n_ch_peers;                                        \
        (dst).e2e        = r->ch_e2e;                                            \
        (dst).call_policy = r->ch_call_policy;                                   \
        (dst).hidden_tabs = r->ch_hidden_tabs;                                   \
        for (uint16_t pi = 0; pi < r->n_ch_peers; pi++)                          \
            (dst).peers[pi] = r->ch_peers[pi];                                   \
        (dst).creator_id = r->ch_creator;                                        \
        for (uint16_t mi = 0; mi < r->n_ch_managers &&                           \
                              mi < OCW_MAX_CHANNEL_MANAGERS; mi++)                \
            (dst).managers[(dst).n_managers++] = r->ch_managers[mi];             \
    } while (0)
    /* Ack the actor with the channel's state. For a DM, peer_id is the other
     * participant (from the actor's view). */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    uint64_t actor = c ? c->user_id : 0;
    if (c) {
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_channel_info ci; CHINFO(ci, r->ch_peer, r->ch_joined);
        ocw_encode_channel_info(&w, OCW_PROTOCOL_VERSION, &ci);
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
        /* What the person did is theirs on every device: a channel created
         * or joined, a DM opened, one left. Their other devices are given it
         * too (an UPDATE's fan-out below already reaches them). */
        if ((!r->ch_fanout || !r->ch_joined) && !r->ch_reply_only)   /* a read is the asker's alone; one who left is not in the fan-out */
            ocd_nl_send_to_user(ep, conns, actor, c->conn_id, ocd_nl_enc, w.len);
    }
    /* An UPDATE_CHANNEL (ARCH-93) changes what EVERY member's sidebar should
     * say, so its CHANNEL_INFO fans out rather than only acking the actor. */
    if (r->ch_fanout && r->ch_kind == OCW_CHANNEL_KIND_DM && r->n_members == 2) {
        /* A group message down to two people: each is titled by the other. */
        for (int i = 0; i < 2; i++) {
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            ocw_channel_info ci; CHINFO(ci, r->members[1 - i], 1);
            ocw_encode_channel_info(&w, OCW_PROTOCOL_VERSION, &ci);
            size_t len = w.len;
            ocd_nl_send_to_user(ep, conns, r->members[i], 0, ocd_nl_enc, len);
        }
    } else if (r->ch_fanout) {
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_channel_info ci; CHINFO(ci, 0, 1);
        ocw_encode_channel_info(&w, OCW_PROTOCOL_VERSION, &ci);
        size_t len = w.len;
        /* Every member's connections but the one that asked: the person's
         * other devices too, which were left as they were. */
        ocd_nl_fanout_members_but(ep, conns, r->members, r->n_members, c, ocd_nl_enc, len);
    }
    /* Push the (now-member) channel to the target: an INVITE (regular channel)
     * or the peer of a new DM. For a DM the peer, from the target's view, is
     * the actor. */
    if (r->push_user_id) {
        /* With nobody's connection behind it, the DM's opener as the writer
         * named it: an app's bot by the web API, or the daemon's own (a daily
         * recap into notes-to-self, the person themselves). */
        uint64_t push_peer = (r->ch_kind == OCW_CHANNEL_KIND_DM) ? (actor ? actor : r->user_id ? r->user_id : r->ch_peer) : 0;
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_channel_info ci; CHINFO(ci, push_peer, 1);
        ocw_encode_channel_info(&w, OCW_PROTOCOL_VERSION, &ci);
        size_t len = w.len;
        ocd_nl_send_to_user(ep, conns, r->push_user_id, 0, ocd_nl_enc, len);
    }
    /* A channel's groups go beside its CHANNEL_INFO, to the same people
     * (REQ-309), none included, so a client never holds one without the
     * other. */
    if (r->ch_kind == OCW_CHANNEL_KIND) {
        uint8_t gbuf[OCW_HEADER_SIZE + 8 + 2 + 8 * OCW_MAX_CHANNEL_GROUPS];   /* header, channel, count, ids */
        size_t gl = ocd_nl_encode_channel_groups(gbuf, sizeof gbuf, r->channel_id, r->ch_groups, r->n_ch_groups);
        if (gl) {
            if (c && ocd_nl_find_by_id(conns, r->conn_id)) ocd_nl_send_bytes(ep, conns, c->fd, gbuf, gl);
            if (r->ch_fanout) ocd_nl_fanout_members_but(ep, conns, r->members, r->n_members, c, gbuf, gl);
            if (r->push_user_id) ocd_nl_send_to_user(ep, conns, r->push_user_id, 0, gbuf, gl);
        }
    }
    ocd_nl_deliver_membership(ep, conns, r);
}

void ocd_nl_result_channel_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    uint8_t ctx[8];
    for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->channel_id >> (56 - 8 * i));
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice cs = { ctx, sizeof ctx };
    /* Name the actual problem. "channel op rejected" told a user nothing
     * they could act on, and REQ-263 is about failures being legible. */
    const char *why =
        r->err_code == OCW_ERR_CHANNEL_EXISTS   ? "a channel with that name already exists"
      : r->err_code == OCW_ERR_INVALID_CHANNEL  ? "that channel name is not valid"
      : r->err_code == OCW_ERR_UNKNOWN_CHANNEL  ? "no such channel"
      : r->err_code == OCW_ERR_NOT_A_MEMBER     ? "you are not a member of that channel"
      : r->err_code == OCW_ERR_DM_EXISTS        ? "those people already have a conversation together"
      : r->err_code == OCW_ERR_FORBIDDEN        ? "you do not have permission to do that"
      : r->err_code == OCW_ERR_MEMBER_VIA_GROUP ? "in this channel through a group: that group keeps them in"
      : r->err_code == OCW_ERR_UNKNOWN_GROUP    ? "no such group"
      : r->err_code == OCW_ERR_INVALID_GROUP    ? "this channel already has as many groups as it can"
      :                                          "channel op rejected";
    ocw_error e = { r->err_code, 0, cs, ocw_slice_str(why) };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

/* DM_CONVERSION for `d` into ocd_nl_enc; its length, 0 when it would not encode. */
static size_t dmconv_encode(const struct ocd_dmconv *d) {
    static ocw_dm_conversion m;
    memset(&m, 0, sizeof m);
    m.channel_id = d->channel_id;
    m.proposed_by = d->proposer;
    m.name = ocw_slice_str(d->name ? d->name : "");
    for (uint16_t i = 0; i < d->n && i < OCW_MAX_GROUP_DM + 1; i++) m.agreed[m.count++] = d->agreed[i];
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    return ocw_encode_dm_conversion(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK ? w.len : 0;
}

/* The three frames of a DM's conversion: one job each. */
int ocd_nl_frame_dm_conversion(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    ocd_job *j = NULL;
    if (hdr.msg_type == OCW_MSG_PROPOSE_DM_CONVERSION) {
        ocw_propose_dm_conversion m;
        if (ocw_decode_propose_dm_conversion(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_DMCONV_PROPOSE, c->conn_id))) return -1;
        j->channel_id = m.channel_id;
        j->ch_name = ocd_nl_slice_dup(m.name);
        if (!j->ch_name) { ocd_job_free(j); return -1; }
    } else if (hdr.msg_type == OCW_MSG_ANSWER_DM_CONVERSION) {
        ocw_answer_dm_conversion m;
        if (ocw_decode_answer_dm_conversion(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_DMCONV_ANSWER, c->conn_id))) return -1;
        j->channel_id = m.channel_id; j->dmc_agree = m.agree;
    } else {
        uint64_t cid = 0;
        if (ocw_decode_withdraw_dm_conversion(&p, &cid) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_DMCONV_WITHDRAW, c->conn_id))) return -1;
        j->channel_id = cid;
    }
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

/* The proposal as it is now, to every member; when it was converted, the
 * channel's state too, as any channel change is told. */
void ocd_nl_result_dmconv(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    size_t len = dmconv_encode(&r->dmc);
    if (len) ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, len);
    if (r->dmc_converted) ocd_nl_result_channel_info(ep, conns, dbw, r);
}

void ocd_nl_result_channel_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* PAGED: as many CHANNEL_LIST frames as the list takes. It used to be one
     * frame capped at 512 entries by a comment promising that kept it inside
     * the wire limit -- which it did not: 512 entries at their field caps run
     * to several times OCW_MAX_FRAME_SIZE. The encode failed, its result was
     * ignored, and the half-written frame went out with no length, so a
     * large workspace desynchronised every client on connect. And a client
     * keeps OCW_CHANNEL_LIST_PAGE entries of a frame, so even a list that fit
     * lost everything past that without a word.
     *
     * Each page takes at most OCW_CHANNEL_LIST_PAGE entries, and fewer when
     * that many would not fit the frame: it halves until the encode is
     * accepted. Halving from a page that failed converges in a few tries,
     * and a single entry always fits -- its fields are all capped, and far
     * below the frame. An empty list is still one frame, because a client
     * learns "you are in nothing" from it. */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    size_t total = r->n_chlist, at = 0;
    ocw_channel_list_entry *ents = total ? malloc(
        (total < OCW_CHANNEL_LIST_PAGE ? total : OCW_CHANNEL_LIST_PAGE) * sizeof *ents) : NULL;
    if (total && !ents) total = 0;
    do {
        size_t want = total - at;
        if (want > OCW_CHANNEL_LIST_PAGE) want = OCW_CHANNEL_LIST_PAGE;
        for (size_t k = 0; k < want; k++) {
            const ocd_channel_row *cr = &r->chlist[at + k];
            ocw_channel_list_entry *e = &ents[k];
            e->channel_id = cr->channel_id;
            e->name = ocw_slice_str(cr->name ? cr->name : "");
            e->is_public = cr->is_public;
            e->joined = cr->joined;
            e->kind = cr->kind;
            e->last_message_at = cr->last_message_at;
            e->unread = cr->unread;
            e->peer_id = cr->peer_id;
            e->topic = ocw_slice_str(cr->topic ? cr->topic : "");
            e->archived = cr->archived;
            e->post_policy = cr->post_policy;
            e->closed = cr->closed;
            e->created_at = cr->created_at;
            e->preview = ocw_slice_str(cr->preview ? cr->preview : "");
            e->preview_author = cr->preview_author;
            e->preview_action = cr->preview_action;
            e->e2e = cr->e2e;
            e->last_visit = cr->last_visit;
            e->may_leave = cr->may_leave;
            e->call_policy = cr->call_policy;
            e->hidden_tabs = cr->hidden_tabs;
            e->member_count = cr->member_count;
            e->n_peers = cr->n_peers;                     /* REQ-056 */
            for (uint16_t q = 0; q < cr->n_peers; q++) e->peers[q] = cr->peers[q];
        }
        size_t fit = want;
        ocw_result er;
        for (;;) {
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            ocw_channel_list cl = { (uint16_t)fit, ents };
            er = ocw_encode_channel_list(&w, OCW_PROTOCOL_VERSION, &cl);
            if (er == OCW_OK || fit <= 1) break;
            fit /= 2;
        }
        if (er != OCW_OK) {
            /* One entry that does not fit is not reachable with the field
             * caps as they are; skip it rather than stall the list on it. */
            at += 1;
            continue;
        }
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
        at += fit;
    } while (at < total);
    free(ents);
    /* And each channel's groups (REQ-309), none included, as beside every
     * CHANNEL_INFO. */
    for (size_t k = 0; k < r->n_chlist && ocd_nl_find_by_id(conns, r->conn_id); k++) {
        if (r->chlist[k].kind != OCW_CHANNEL_KIND) continue;
        uint8_t gbuf[OCW_HEADER_SIZE + 8 + 2 + 8 * OCW_MAX_CHANNEL_GROUPS];   /* header, channel, count, ids */
        size_t gl = ocd_nl_encode_channel_groups(gbuf, sizeof gbuf, r->chlist[k].channel_id,
                                          r->chlist[k].groups, r->chlist[k].n_groups);
        if (gl) ocd_nl_send_bytes(ep, conns, c->fd, gbuf, gl);
    }
    /* And each proposal waiting in their DMs, so Agree and Decline can show. */
    for (size_t k = 0; k < r->n_dmc_pending && ocd_nl_find_by_id(conns, r->conn_id); k++) {
        size_t len = dmconv_encode(&r->dmc_pending[k]);
        if (len) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, len);
    }

    /* And, after the first list a connection asks for -- the one every
     * sign-in and reconnect asks for -- the person's own read position in each
     * conversation that has one (REQ-201, ARCH-45). A client keeps no history
     * between runs (ARCH-88), so without it everything replayed counts as
     * unread and the first visit has no "New" line. Not after a later list: by
     * then the client may hold a position its ack has not yet carried here,
     * and this would move it back. */
    c = ocd_nl_find_by_id(conns, r->conn_id);
    if (c && !c->cursors_sent) {
        c->cursors_sent = 1;
        for (size_t k = 0; k < r->n_chlist; k++) {
            if (!r->chlist[k].read_upto) continue;
            ocw_read_cursor rc = { r->chlist[k].channel_id, c->user_id, r->chlist[k].read_upto };
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            if (ocw_encode_read_cursor(&w, OCW_PROTOCOL_VERSION, &rc) != OCW_OK) continue;
            if (!ocd_nl_find_by_id(conns, r->conn_id)) break;
            ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
        }
    }
    /* And each search channel's query (SEARCH-CHANNELS.md). */
    ocd_nl_search_list_infos(ep, conns, ocd_nl_find_by_id(conns, r->conn_id), r);
}

void ocd_nl_result_channel_description(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* The asker always; with ch_fanout, every other connected member too --
     * the same split CHANNEL_INFO makes for UPDATE_CHANNEL (ARCH-93). */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    ocw_channel_description cd = {
        r->channel_id, { r->body, r->body ? r->body_len : 0 } };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_channel_description(&w, OCW_PROTOCOL_VERSION, &cd) != OCW_OK) return;
    size_t len = w.len;
    if (c) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, len);
    if (r->ch_fanout)
        ocd_nl_fanout_members_but(ep, conns, r->members, r->n_members, c, ocd_nl_enc, len);
}

/* GET_SIDEBAR_SUGGESTIONS: read, and answered to the asker alone. */
int ocd_nl_frame_sidebar_suggestions(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr; (void)p;
    ocd_job *j = ocd_job_new(OCD_JOB_SIDEBAR_SUGGESTIONS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_sidebar_suggestions(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_sidebar_suggestions(&w, OCW_PROTOCOL_VERSION, &r->suggest) == OCW_OK)
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

/* ---- A channel's bookmarks: four frames, one job each ---- */

int ocd_nl_frame_bookmarks(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    ocd_job *j = NULL;
    if (hdr.msg_type == OCW_MSG_LIST_BOOKMARKS) {
        ocw_list_bookmarks m;
        if (ocw_decode_list_bookmarks(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_LIST_BOOKMARKS, c->conn_id))) return -1;
        j->channel_id = m.channel_id;
    } else if (hdr.msg_type == OCW_MSG_SET_BOOKMARK) {
        ocw_set_bookmark m;
        if (ocw_decode_set_bookmark(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_SET_BOOKMARK, c->conn_id))) return -1;
        j->channel_id = m.channel_id; j->bm_id = m.bookmark_id; j->bm_as_tab = m.as_tab;
        /* Past its bound the writer refuses it; a copy no longer than that is enough to. */
        ocw_slice t = m.title, a = m.address;
        if (t.len > OCW_MAX_BOOKMARK_TITLE + 1) t.len = OCW_MAX_BOOKMARK_TITLE + 1;
        if (a.len > OCW_MAX_BOOKMARK_ADDRESS + 1) a.len = OCW_MAX_BOOKMARK_ADDRESS + 1;
        j->bm_title = ocd_nl_slice_dup(t);
        j->bm_address = ocd_nl_slice_dup(a);
        if (!j->bm_title || !j->bm_address) { ocd_job_free(j); return -1; }
    } else if (hdr.msg_type == OCW_MSG_REMOVE_BOOKMARK) {
        ocw_remove_bookmark m;
        if (ocw_decode_remove_bookmark(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_REMOVE_BOOKMARK, c->conn_id))) return -1;
        j->channel_id = m.channel_id; j->bm_id = m.bookmark_id;
    } else {
        ocw_move_bookmark m;
        if (ocw_decode_move_bookmark(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_MOVE_BOOKMARK, c->conn_id))) return -1;
        j->channel_id = m.channel_id; j->bm_id = m.bookmark_id; j->bm_position = m.position;
    }
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

/* The whole list: to whoever asked, or after a change to every connected member. */
void ocd_nl_result_bookmarks(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    static ocw_bookmarks b;
    memset(&b, 0, sizeof b);
    b.channel_id = r->channel_id;
    for (size_t i = 0; i < r->n_bm && i < OCW_MAX_BOOKMARKS; i++) {
        b.items[b.n].id = r->bm_rows[i].id;
        b.items[b.n].title = ocw_slice_str(r->bm_rows[i].title);
        b.items[b.n].address = ocw_slice_str(r->bm_rows[i].address);
        b.items[b.n].as_tab = r->bm_rows[i].as_tab;
        b.n++;
    }
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_bookmarks(&w, OCW_PROTOCOL_VERSION, &b) != OCW_OK) return;
    if (r->ch_fanout) { ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, w.len); return; }
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (c) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_bookmark_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    uint8_t ctx[8];
    for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->channel_id >> (56 - 8 * i));
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice cs = { ctx, sizeof ctx };
    ocw_error e = { r->err_code, 0, cs, ocw_slice_str("bookmark refused") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}
