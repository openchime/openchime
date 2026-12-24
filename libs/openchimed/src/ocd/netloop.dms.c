/* The event loop (netloop.h): direct messages -- opening one or a group DM,
 * blocks and DM privacy. */

#include "ocd/netloop.priv.h"

/* A live encrypted DM's two devices, while a result about it is delivered
 * (ocd_nl_deliver_result): its fan-out reaches them only (PRIVATE-DM.md). */
struct pdm_s;

__thread pdm_t *ocd_nl_pdms;

/* A write to a live encrypted DM from a device that is not one of its two
 * (PRIVATE-DM.md): it could only be read as plain text, so it is not taken. */
int ocd_nl_pdm_forbid(conn *c, const uint8_t *ctx, size_t ctx_len) {
    uint8_t tmp[160]; ocw_wbuf w; ocw_wbuf_init(&w, tmp, sizeof tmp);
    ocw_error e = { OCW_ERR_FORBIDDEN, 0, { ctx, ctx_len },
                   ocw_slice_str("this encrypted conversation is on another device") };
    if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) != OCW_OK) return -1;
    return ocd_nl_out_append(c, tmp, w.len);
}

pdm_t *ocd_nl_pdm_find(uint64_t id) {
    if (!id) return NULL;
    for (int i = 0; ocd_nl_pdms && i < PDM_MAX; i++) if (ocd_nl_pdms[i].used && ocd_nl_pdms[i].id == id) return &ocd_nl_pdms[i];
    return NULL;
}

static int pdm_count_of(uint64_t uid) {
    int n = 0;
    for (int i = 0; i < PDM_MAX; i++)
        if (ocd_nl_pdms[i].used && (ocd_nl_pdms[i].user[0] == uid || ocd_nl_pdms[i].user[1] == uid)) n++;
    return n;
}

/* Which side a connection is: 0 the opener, 1 the peer, -1 neither. */
static int pdm_side_of(const pdm_t *d, uint64_t conn_id) {
    if (conn_id && d->conn[0] == conn_id) return 0;
    if (conn_id && d->conn[1] == conn_id) return 1;
    return -1;
}

void ocd_nl_pdm_free(pdm_t *d) {
    for (int s = 0; s < 2; s++)
        for (pdm_frame *f = d->q[s], *n; f; f = n) { n = f->next; ocx_e2e_wipe(f->bytes, f->len); free(f); }
    free(d->peer_info);
    /* Its channel is closed: nothing more can be posted, and the maintenance
     * pass removes it a day later. */
    if (d->id && ocd_nl_call_dbw) {
        ocd_job *j = ocd_job_new(OCD_JOB_E2E_CLOSE, 0);
        if (j) { j->channel_id = d->id; ocd_dbwriter_submit(ocd_nl_call_dbw, j); }
    }
    ocx_e2e_wipe(d, sizeof *d);
}

/* Deliver a frame to one side: at once when its connection is there, else into
 * its queue. 0 if delivered or kept; -1 when the queue is full (the DM ends). */
static int pdm_deliver(int ep, conn **conns, pdm_t *d, int side, const uint8_t *buf, size_t len) {
    conn *t = d->conn[side] ? ocd_nl_find_by_id(conns, d->conn[side]) : NULL;
    if (t) { ocd_nl_call_send(ep, t, buf, len); return 0; }
    if (d->qn[side] >= PDM_QUEUE_MAX) return -1;
    pdm_frame *f = malloc(sizeof *f + len);
    if (!f) return -1;
    f->next = NULL; f->len = len; memcpy(f->bytes, buf, len);
    if (d->q_tail[side]) d->q_tail[side]->next = f; else d->q[side] = f;
    d->q_tail[side] = f;
    d->qn[side]++;
    return 0;
}

static size_t pdm_end_frame(uint64_t id, uint8_t reason, uint8_t *buf, size_t cap) {
    ocw_wbuf w; ocw_wbuf_init(&w, buf, cap);
    ocw_pdm_end e = { id, reason };
    return ocw_encode_pdm_end(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK ? w.len : 0;
}

/* Tell a live connection that a DM ended. */
static void pdm_send_end(int ep, conn *t, uint64_t id, uint8_t reason) {
    uint8_t buf[64];
    size_t n = pdm_end_frame(id, reason, buf, sizeof buf);
    if (t && n) ocd_nl_call_send(ep, t, buf, n);
}

/* The peer's devices that were shown the invitation and did not take it. */
static void pdm_withdraw_invite(int ep, pdm_t *d, uint64_t except_conn, uint8_t reason) {
    for (conn *t = ocd_nl_user_head(d->user[1]); t; t = t->u_next)
        if (t->conn_id != except_conn) pdm_send_end(ep, t, d->id, reason);
}

/* End a DM: tell the side that is still there (live only: a queued end would
 * outlive the DM it names), and forget it. */
static void pdm_end(int ep, conn **conns, pdm_t *d, int ended_by, uint8_t reason) {
    if (!d->accepted) {
        /* Every device still showing the invitation stops showing it, the one
         * that declined included; the opener hears why. */
        pdm_withdraw_invite(ep, d, 0, reason == OCW_PDM_END_CLOSED ? OCW_PDM_END_GONE : reason);
        if (ended_by != 0 && d->conn[0]) pdm_send_end(ep, ocd_nl_find_by_id(conns, d->conn[0]), d->id, reason);
    } else {
        for (int s = 0; s < 2; s++)
            if (s != ended_by && d->conn[s]) pdm_send_end(ep, ocd_nl_find_by_id(conns, d->conn[s]), d->id, reason);
    }
    ocd_nl_pdm_free(d);
}

/* A closed connection's private DMs wait for its session to come back
 * (PRIVATE-DM.md). */
void ocd_nl_pdm_conn_closed(int ep, conn **conns, uint64_t conn_id, uint64_t user_id) {
    (void)user_id; (void)ep; (void)conns;
    if (!ocd_nl_pdms) return;
    for (int i = 0; i < PDM_MAX; i++) {
        pdm_t *d = &ocd_nl_pdms[i];
        int side = d->used ? pdm_side_of(d, conn_id) : -1;
        if (side < 0) continue;
        d->conn[side] = 0;
        d->away_since[side] = ocd_nl_now_ms();
    }
}

/* A connection signed in: give it back the DMs its session holds, with what
 * waited for it, and show it the invitations to it still open. */
void ocd_nl_pdm_attach(int ep, conn **conns, conn *c) {
    if (!ocd_nl_pdms) return;
    for (int i = 0; i < PDM_MAX; i++) {
        pdm_t *d = &ocd_nl_pdms[i];
        if (!d->used || !d->id) continue;
        for (int s = 0; s < 2; s++) {
            if (d->user[s] != c->user_id || d->session[s] != c->session_id || !d->session[s] || d->conn[s]) continue;
            d->conn[s] = c->conn_id;
            d->away_since[s] = 0;
            for (pdm_frame *f = d->q[s], *n; f; f = n) {
                n = f->next;
                ocd_nl_call_send(ep, c, f->bytes, f->len);
                ocx_e2e_wipe(f->bytes, f->len);
                free(f);
            }
            d->q[s] = d->q_tail[s] = NULL;
            d->qn[s] = 0;
        }
        if (!d->accepted && d->user[1] == c->user_id) {
            ocw_wbuf w; ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            ocw_pdm_invite inv = { d->id, d->user[0], { d->hs1, d->hs1_len } };
            if (ocw_encode_pdm_invite(&w, OCW_PROTOCOL_VERSION, &inv) == OCW_OK) ocd_nl_call_send(ep, c, ocd_nl_enc, w.len);
        }
    }
    (void)conns;
}

/* A side away longer than PDM_HOLD_MS is not coming back. */
void ocd_nl_pdm_expire(int ep, conn **conns) {
    if (!ocd_nl_pdms) return;
    uint64_t t = ocd_nl_now_ms();
    for (int i = 0; i < PDM_MAX; i++) {
        pdm_t *d = &ocd_nl_pdms[i];
        if (!d->used) continue;
        if (!d->accepted && t - d->created >= PDM_HOLD_MS) { pdm_end(ep, conns, d, -1, OCW_PDM_END_GONE); continue; }
        for (int s = 0; s < 2 && d->used; s++)
            if (d->away_since[s] && t - d->away_since[s] >= PDM_HOLD_MS) pdm_end(ep, conns, d, s, OCW_PDM_END_GONE);
    }
}

/* An encrypted DM's channel was made (or not): the opener is given the
 * conversation and told its id, and the peer's devices are invited. The peer's
 * view of the channel is kept for whichever device accepts. */
void ocd_nl_pdm_opened(int ep, conn **conns, const ocd_dbres *r) {
    pdm_t *d = NULL;
    for (int i = 0; ocd_nl_pdms && i < PDM_MAX && !d; i++)
        if (ocd_nl_pdms[i].used && !ocd_nl_pdms[i].id && ocd_nl_pdms[i].conn[0] == r->conn_id && ocd_nl_pdms[i].user[1] == r->ch_peer)
            d = &ocd_nl_pdms[i];
    conn *c = d ? ocd_nl_find_by_id(conns, d->conn[0]) : NULL;
    if (!d || !c || !r->channel_id) {
        if (c) pdm_send_end(ep, c, 0, OCW_PDM_END_REFUSED);
        if (d) ocd_nl_pdm_free(d);
        if (!d && r->channel_id && ocd_nl_call_dbw) {   /* nobody is waiting for it */
            ocd_job *j = ocd_job_new(OCD_JOB_E2E_CLOSE, 0);
            if (j) { j->channel_id = r->channel_id; ocd_dbwriter_submit(ocd_nl_call_dbw, j); }
        }
        return;
    }
    d->id = r->channel_id;
    ocw_channel_info ci;
    memset(&ci, 0, sizeof ci);
    ci.channel_id = r->channel_id;
    ci.kind = OCW_CHANNEL_KIND_DM;
    ci.name = ocw_slice_str("");
    ci.topic = ocw_slice_str("");
    ci.joined = 1;
    ci.created_at = r->ch_created_at;
    ci.e2e = 1;
    ocw_wbuf w;
    ci.peer_id = d->user[0];                       /* as the peer sees it */
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_channel_info(&w, OCW_PROTOCOL_VERSION, &ci) == OCW_OK && (d->peer_info = malloc(w.len)) != NULL) {
        memcpy(d->peer_info, ocd_nl_enc, w.len);
        d->peer_info_len = w.len;
    }
    /* Named first, then described: a client keeps an encrypted DM's channel
     * only once it knows it has the session for it. */
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_pdm_opened op = { d->id, d->user[1] };
    if (ocw_encode_pdm_opened(&w, OCW_PROTOCOL_VERSION, &op) == OCW_OK) ocd_nl_call_send(ep, c, ocd_nl_enc, w.len);
    ci.peer_id = d->user[1];                       /* as the opener does */
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_channel_info(&w, OCW_PROTOCOL_VERSION, &ci) == OCW_OK) ocd_nl_call_send(ep, c, ocd_nl_enc, w.len);
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_pdm_invite inv = { d->id, d->user[0], { d->hs1, d->hs1_len } };
    if (ocw_encode_pdm_invite(&w, OCW_PROTOCOL_VERSION, &inv) == OCW_OK)
        for (conn *t = ocd_nl_user_head(d->user[1]); t; t = t->u_next) ocd_nl_call_send(ep, t, ocd_nl_enc, w.len);
}

/* The two devices of a live encrypted DM: what is said in it goes to them
 * only (ocd_nl_fanout_members asks), and only they may say anything. NULL when the
 * channel is not one. */
int ocd_nl_pdm_conn_bound(const pdm_t *d, uint64_t conn_id) {
    return d && conn_id && (d->conn[0] == conn_id || (d->accepted && d->conn[1] == conn_id));
}

/* 1 when `c` may not write to channel `cid`: it is a live encrypted DM and this
 * is not one of its two devices. */
int ocd_nl_pdm_refuses(const conn *c, uint64_t cid) {
    const pdm_t *d = ocd_nl_pdm_find(cid);
    return d && !ocd_nl_pdm_conn_bound(d, c->conn_id);
}

int ocd_nl_frame_pdm_open(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)frame; (void)flen;
    uint8_t eb[64];
    if (hdr.msg_type == OCW_MSG_PDM_OPEN) {
        ocw_pdm_open po;
        if (ocw_decode_pdm_open(&p, &po) != OCW_OK) return -1;
        if (!ocd_nl_win_ok(&c->pdm_rl, PDM_RATE_MAX, PDM_RATE_MS)) {
            if (ocd_nl_reject_rate(c, 0, "private DM rate exceeded") != 0) return -1;
            return FRAME_NEXT;
        }
        /* To someone else, signed in now (the invitation goes to their
         * devices), within the limits; otherwise refused with id 0. */
        pdm_t *d = NULL;
        if (po.peer && po.peer != c->user_id && ocd_nl_user_head(po.peer) &&
            pdm_count_of(c->user_id) < PDM_PER_USER && pdm_count_of(po.peer) < PDM_PER_USER)
            for (int i = 0; i < PDM_MAX && !d; i++) if (!ocd_nl_pdms[i].used) d = &ocd_nl_pdms[i];
        ocd_job *j = d ? ocd_job_new(OCD_JOB_OPEN_DM, c->conn_id) : NULL;
        if (!j) {
            size_t n = pdm_end_frame(0, OCW_PDM_END_REFUSED, eb, sizeof eb);
            if (n && ocd_nl_out_append(c, eb, n) != 0) return -1;
            return FRAME_NEXT;
        }
        /* Its channel first; the invitation goes when it is made
         * (ocd_nl_pdm_opened). */
        memset(d, 0, sizeof *d);
        d->used = 1;
        d->user[0] = c->user_id; d->user[1] = po.peer;
        d->created = ocd_nl_now_ms();
        d->session[0] = c->session_id;
        d->conn[0] = c->conn_id;
        memcpy(d->hs1, po.hs.ptr, po.hs.len); d->hs1_len = po.hs.len;
        j->user_id = c->user_id;
        j->target_user_id = po.peer;
        j->e2e = 1;
        ocd_dbwriter_submit(dbw, j);
        return FRAME_NEXT;
    }
    if (hdr.msg_type == OCW_MSG_PDM_HS) {
        ocw_pdm_hs ph;
        if (ocw_decode_pdm_hs(&p, &ph) != OCW_OK) return -1;
        if (!ocd_nl_win_ok(&c->pdm_rl, PDM_RATE_MAX, PDM_RATE_MS)) {
            if (ocd_nl_reject_rate(c, 0, "private DM rate exceeded") != 0) return -1;
            return FRAME_NEXT;
        }
        pdm_t *d = ocd_nl_pdm_find(ph.pdm_id);
        int side = d ? pdm_side_of(d, c->conn_id) : -1;
        if (d && side < 0 && !d->accepted && d->user[1] == c->user_id) {
            /* The first of the peer's devices to answer takes it; the
             * others are told it was taken. */
            side = 1;
            d->accepted = 1;
            d->session[1] = c->session_id;
            d->conn[1] = c->conn_id;
            pdm_withdraw_invite(ep, d, c->conn_id, OCW_PDM_END_TAKEN);
            /* The conversation, on the device that took it. */
            if (d->peer_info && ocd_nl_out_append(c, d->peer_info, d->peer_info_len) != 0) return -1;
        }
        if (side < 0) {
            size_t n = pdm_end_frame(ph.pdm_id, OCW_PDM_END_REFUSED, eb, sizeof eb);
            if (n && ocd_nl_out_append(c, eb, n) != 0) return -1;
            return FRAME_NEXT;
        }
        ocw_wbuf w; ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_pdm_hs(&w, OCW_PROTOCOL_VERSION, OCW_MSG_PDM_HS_FOR, &ph) == OCW_OK &&
            pdm_deliver(ep, conns, d, 1 - side, ocd_nl_enc, w.len) != 0)
            pdm_end(ep, conns, d, -1, OCW_PDM_END_GONE);
        return FRAME_NEXT;
    }
    if (hdr.msg_type == OCW_MSG_PDM_SEND) {
        ocw_pdm_msg pm;
        if (ocw_decode_pdm_msg(&p, &pm) != OCW_OK) return -1;
        if (!ocd_nl_send_rate_ok(c)) { if (ocd_nl_reject_send_rate(c, NULL) != 0) return -1; return FRAME_NEXT; }
        if (!ocd_nl_demo_ok(OCD_DL_MESSAGE, c->user_id)) {
            if (ocd_nl_demo_refuse(c, NULL, 0, OCD_DL_MESSAGE) != 0) return -1;
            return FRAME_NEXT;
        }
        pdm_t *d = ocd_nl_pdm_find(pm.pdm_id);
        int side = d && d->accepted ? pdm_side_of(d, c->conn_id) : -1;
        if (side < 0) {
            size_t n = pdm_end_frame(pm.pdm_id, OCW_PDM_END_REFUSED, eb, sizeof eb);
            if (n && ocd_nl_out_append(c, eb, n) != 0) return -1;
            return FRAME_NEXT;
        }
        ocw_wbuf w; ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_pdm_msg(&w, OCW_PROTOCOL_VERSION, OCW_MSG_PDM_MSG, &pm) == OCW_OK &&
            pdm_deliver(ep, conns, d, 1 - side, ocd_nl_enc, w.len) != 0)
            pdm_end(ep, conns, d, -1, OCW_PDM_END_GONE);
        return FRAME_NEXT;
    }
    /* PDM_END: a side closing, a peer device declining, or a device that
     * no longer holds the session saying so. */
    ocw_pdm_end pe;
    if (ocw_decode_pdm_end(&p, &pe) != OCW_OK) return -1;
    pdm_t *d = ocd_nl_pdm_find(pe.pdm_id);
    if (!d) return FRAME_NEXT;
    int side = pdm_side_of(d, c->conn_id);
    if (side < 0 && !d->accepted && d->user[1] == c->user_id) {
        pdm_end(ep, conns, d, 1, OCW_PDM_END_DECLINED);
        return FRAME_NEXT;
    }
    if (side < 0) return FRAME_NEXT;
    pdm_end(ep, conns, d, side, pe.reason == OCW_PDM_END_LOST ? OCW_PDM_END_LOST : OCW_PDM_END_CLOSED);
    return FRAME_NEXT;
}

int ocd_nl_frame_open_dm(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_open_dm od;
    if (ocw_decode_open_dm(&p, &od) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_OPEN_DM, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->target_user_id = od.user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_open_group_dm(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_open_group_dm gd;
    if (ocw_decode_open_group_dm(&p, &gd) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_OPEN_GROUP_DM, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->n_group_uids = gd.count;
    for (uint16_t i = 0; i < gd.count && i < OCW_MAX_GROUP_DM; i++)
        j->group_uids[i] = gd.user_ids[i];
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_add_to_dm(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_add_to_dm ad;
    if (ocw_decode_add_to_dm(&p, &ad) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_ADD_TO_DM, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = ad.channel_id;
    j->dm_history = ad.history;
    j->n_group_uids = ad.count;
    for (uint16_t i = 0; i < ad.count && i < OCW_MAX_GROUP_DM; i++) j->group_uids[i] = ad.user_ids[i];
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_block(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_block sb;
    if (ocw_decode_set_block(&p, &sb) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_BLOCK, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->target_user_id = sb.blocked_id;
    j->block_on = sb.on ? 1 : 0;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_dm_privacy(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    uint8_t v = 0;
    if (ocw_decode_set_dm_privacy(&p, &v) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_DM_PRIVACY, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->dm_privacy = v == OCW_DM_PRIVACY_NOBODY ? OCW_DM_PRIVACY_NOBODY : OCW_DM_PRIVACY_ANYONE;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_list_blocks(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr; (void)p;
    /* Owner/admin only, checked in the reader on the current role. */
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_BLOCKS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_blocks(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* To every connection of the blocker; nothing to the person blocked. */
    ocw_blocks bl = { r->bl_privacy, r->bl_n, r->bl_ids };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_blocks(&w, OCW_PROTOCOL_VERSION, &bl) == OCW_OK)
        ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, w.len);
}

void ocd_nl_result_block_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_block_list bl = { r->n_blk, r->blk_entries };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_block_list(&w, OCW_PROTOCOL_VERSION, &bl) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_block_list_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("blocks are for owners and admins") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}
