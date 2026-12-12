/* The event loop (netloop.h): the workspace's members -- invites, the
 * directory, roles, enabling and removing people, and user groups. */

#include "ocd/netloop.priv.h"

/* The invitation mail report (invite_mail.h), NULL = off; published like push. */
ocd_invite_mail *ocd_nl_invite_mail;
ocd_hookfwd *ocd_nl_hfw;
__thread int ocd_nl_hfw_fd = -1;

/* The invitations central queues (central_invites.h), NULL = off; published like push. */
ocd_central_invites *ocd_nl_central_invites;

/* A channel's groups (REQ-309), as the frame that goes beside its CHANNEL_INFO,
 * into `buf`. 0 if it could not be encoded. */
size_t ocd_nl_encode_channel_groups(uint8_t *buf, size_t cap, uint64_t channel_id,
                                    const uint64_t *groups, uint16_t n) {
    ocw_wbuf w; ocw_wbuf_init(&w, buf, cap);
    ocw_channel_groups cg = { channel_id, n, groups };
    return ocw_encode_channel_groups(&w, OCW_PROTOCOL_VERSION, &cg) == OCW_OK ? w.len : 0;
}

/* Who gained or lost a channel by a change (REQ-309), told: a channel whose
 * groups changed tells every member which it now has; each person who gained
 * one gets it as an invitee does, with its groups; each who lost one is told it
 * is no longer theirs, which their sidebar folds as a leave. */
void ocd_nl_deliver_membership(int ep, conn **conns, const ocd_dbres *r) {
    uint8_t gbuf[OCW_HEADER_SIZE + 8 + 2 + 8 * OCW_MAX_CHANNEL_GROUPS];   /* header, channel, count, ids */
    for (size_t i = 0; i < r->n_mchan; i++) {
        const ocd_chan_brief *b = &r->mchan[i];
        if (!b->groups_changed || b->kind != OCW_CHANNEL_KIND) continue;
        size_t gl = ocd_nl_encode_channel_groups(gbuf, sizeof gbuf, b->channel_id, b->groups, b->n_groups);
        if (gl) ocd_nl_fanout_members(ep, conns, b->members, b->n_members, 0, gbuf, gl);
    }
    for (size_t k = 0; k < r->n_mchg; k++) {
        const ocd_memb_change *mc = &r->mchg[k];
        const ocd_chan_brief *b = NULL;
        for (size_t i = 0; i < r->n_mchan; i++) if (r->mchan[i].channel_id == mc->channel_id) b = &r->mchan[i];
        if (!b) continue;
        ocw_channel_info ci; memset(&ci, 0, sizeof ci);
        ci.channel_id = b->channel_id; ci.kind = b->kind;
        ci.name = ocw_slice_str(b->name ? b->name : "");
        ci.is_public = b->is_public; ci.joined = mc->joined; ci.created_at = b->created_at;
        ci.topic = ocw_slice_str(b->topic ? b->topic : ""); ci.archived = b->archived; ci.post_policy = b->post_policy;
        ci.call_policy = b->call_policy;
        ci.hidden_tabs = b->hidden_tabs;
        ocw_wbuf w; ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_channel_info(&w, OCW_PROTOCOL_VERSION, &ci) != OCW_OK) continue;
        ocd_nl_send_to_user(ep, conns, mc->user_id, 0, ocd_nl_enc, w.len);
        if (mc->joined) {
            size_t gl = ocd_nl_encode_channel_groups(gbuf, sizeof gbuf, b->channel_id, b->groups, b->n_groups);
            if (gl) ocd_nl_send_to_user(ep, conns, mc->user_id, 0, gbuf, gl);
        }
    }
}

/* One group, whole, into ocd_nl_enc; its length, or 0. */
static size_t encode_group(const ocd_group_row *g) {
    ocw_group_info gi = { g->id, ocw_slice_str(g->handle ? g->handle : ""), ocw_slice_str(g->name ? g->name : ""),
                         ocw_slice_str(g->description ? g->description : ""), g->created_by,
                         g->n_members, g->members };
    ocw_wbuf w; ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    return ocw_encode_group_info(&w, OCW_PROTOCOL_VERSION, &gi) == OCW_OK ? w.len : 0;
}

/* A USER_LIST of `r`'s rows into ocd_nl_enc; its length. */
size_t ocd_nl_encode_user_list(const ocd_dbres *r) {
    size_t n = r->n_ulist > USER_LIST_MAX ? USER_LIST_MAX : r->n_ulist;
    ocw_user_list_entry *ents = n ? malloc(n * sizeof *ents) : NULL;
    if (n && !ents) n = 0;
    for (size_t i = 0; i < n; i++) {
        ents[i].user_id = r->ulist[i].user_id;
        ents[i].role = r->ulist[i].role;
        ents[i].disabled = r->ulist[i].disabled;
        ents[i].email = ocw_slice_str(r->ulist[i].email ? r->ulist[i].email : "");
        ents[i].display_name = ocw_slice_str(r->ulist[i].display_name ? r->ulist[i].display_name : "");
        ents[i].avatar_id = r->ulist[i].avatar_id;
        ents[i].title = ocw_slice_str(r->ulist[i].title ? r->ulist[i].title : "");
        ents[i].timezone = ocw_slice_str(r->ulist[i].timezone ? r->ulist[i].timezone : "");
        ents[i].status_emoji = ocw_slice_str(r->ulist[i].status_emoji ? r->ulist[i].status_emoji : "");
        ents[i].status_text = ocw_slice_str(r->ulist[i].status_text ? r->ulist[i].status_text : "");
        ents[i].full_name = ocw_slice_str(r->ulist[i].full_name ? r->ulist[i].full_name : "");
        ents[i].pronouns = ocw_slice_str(r->ulist[i].pronouns ? r->ulist[i].pronouns : "");
        ents[i].voice_id = ocw_slice_str(r->ulist[i].voice_id ? r->ulist[i].voice_id : "");
        ents[i].pronunciation = ocw_slice_str(r->ulist[i].pronunciation ? r->ulist[i].pronunciation : "");
        ents[i].flags = r->ulist[i].flags;
        ents[i].ooo_start = r->ulist[i].ooo_start;
        ents[i].ooo_end = r->ulist[i].ooo_end;
        ents[i].ooo_message = ocw_slice_str(r->ulist[i].ooo_message ? r->ulist[i].ooo_message : "");
        ents[i].last_seen = r->ulist[i].last_seen;   /* 0 but in an admin's own LIST_USERS */
    }
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_user_list ul = { (uint16_t)n, ents };
    ocw_encode_user_list(&w, OCW_PROTOCOL_VERSION, &ul);
    free(ents);
    return w.len;
}

int ocd_nl_frame_list_users(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    if (ocw_decode_list_users(&p) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_USERS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    /* At sign-in the groups follow the user list, unasked (REQ-307):
     * a read on the reader this connection's reads go to, which takes
     * them in order, so they come after USER_LIST. Once a session. */
    if (!c->groups_sent) {
        ocd_job *g = ocd_job_new(OCD_JOB_LIST_GROUPS, c->conn_id);
        if (!g) return -1;
        g->user_id = c->user_id;
        ocd_dbwriter_submit(dbw, g);
        c->groups_sent = 1;
    }
    return FRAME_NEXT;
}

int ocd_nl_frame_set_role(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_role sr;
    if (ocw_decode_set_role(&p, &sr) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_ROLE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->target_user_id = sr.user_id;
    j->role = sr.role;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_invite_user(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_invite_user iu;
    if (ocw_decode_invite_user(&p, &iu) != OCW_OK) return -1;
    if (!ocd_nl_demo_ok(OCD_DL_INVITE, c->user_id)) {
        if (ocd_nl_demo_refuse(c, NULL, 0, OCD_DL_INVITE) != 0) return -1;
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_INVITE_USER, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->role = iu.role;
    j->uses = iu.uses;
    if (iu.email.len && ocd_job_set_email(j, iu.email.ptr, iu.email.len) != 0) return -1;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_enable_user(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_enable_user eu;
    if (ocw_decode_enable_user(&p, &eu) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_ENABLE_USER, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->target_user_id = eu.user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_remove_user(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_remove_user ru;
    if (ocw_decode_remove_user(&p, &ru) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_REMOVE_USER, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->target_user_id = ru.user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

/* Invite management (REQ-026) + webhook lifecycle. */
int ocd_nl_frame_list_invites(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr; (void)p;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_INVITES, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_revoke_invite(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_revoke_invite ri;
    if (ocw_decode_revoke_invite(&p, &ri) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_REVOKE_INVITE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->message_id = ri.invite_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_user_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, ocd_nl_encode_user_list(r));
}

void ocd_nl_result_invite_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* The invite is committed; its mail is reported whether or not the
     * inviter is still connected, and never holds up the reply. */
    if (r->invite_email && r->invite_id[0] && ocd_nl_demo_ok(OCD_DL_MAIL, 0))
        ocd_invite_mail_report(__atomic_load_n(&ocd_nl_invite_mail, __ATOMIC_ACQUIRE),
                              r->invite_id, r->invite_email, r->session_expiry / 1000u);
    /* One central asked for: made, so central stops offering it. */
    if (r->central_id[0]) {
        ocd_central_invites_outcome(__atomic_load_n(&ocd_nl_central_invites, __ATOMIC_ACQUIRE),
                                   r->central_id, 1, NULL);
        return;
    }
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    char tokhex[2 * OCW_INVITE_TOKEN_LEN + 1];
    ocd_nl_hex_encode(r->session_token, OCW_INVITE_TOKEN_LEN, tokhex);
    ocw_slice tok = { (const uint8_t *)tokhex, strlen(tokhex) };
    ocw_invite_created ic = { tok, r->role, r->session_expiry, r->invite_uses };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_invite_created(&w, OCW_PROTOCOL_VERSION, &ic);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_invite_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* One central asked for and refused: central hears why, and stops offering it. */
    if (r->type == OCD_RES_INVITE_ERR && r->central_id[0]) {
        ocd_central_invites_outcome(__atomic_load_n(&ocd_nl_central_invites, __ATOMIC_ACQUIRE),
                                   r->central_id, 0, r->central_why ? r->central_why : "refused");
        return;
    }
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    const char *why = r->err_code == OCW_ERR_INVITE_UNREDEEMABLE
        ? "this workspace signs nobody in by email address, so an invitation to one "
          "could never be used; invite with a token instead"
        : "admin op rejected";
    ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str(why) };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_setrole_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Ack the actor and push the new role to the affected user's live conns
     * (so their client updates its capabilities immediately). */
    ocw_user_updated m = { r->user_id, r->role, 0 };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_user_updated(&w, OCW_PROTOCOL_VERSION, &m);
    size_t len = w.len;
    conn *actor = ocd_nl_find_by_id(conns, r->conn_id);
    if (actor) ocd_nl_send_bytes(ep, conns, actor->fd, ocd_nl_enc, len);
    ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, len);
}

void ocd_nl_result_user_updated(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* A role change, a removal (disabled=1) or a return: the removed user's
     * live connections hear it and are dropped (they cannot re-authenticate),
     * then every connection is told, the actor's ack among them, so every
     * roster shows the person as they now are -- deactivated, for a removal. */
    ocw_user_updated m = { r->user_id, r->role, r->disabled };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_user_updated(&w, OCW_PROTOCOL_VERSION, &m);
    size_t len = w.len;
    if (r->disabled)
        for (conn *t = ocd_nl_user_head(r->user_id), *next; t; t = next) {
            next = t->u_next;
            int tfd = t->fd;
            ocd_nl_send_bytes(ep, conns, tfd, ocd_nl_enc, len);
            if (conns[tfd]) ocd_nl_conn_close(ep, conns, tfd);
        }
    ocd_nl_send_to_all_authed(ep, conns, ocd_nl_enc, len);
    /* Brought back: the actor gets the link that gives them a password. */
    conn *actor = ocd_nl_find_by_id(conns, r->conn_id);
    if (actor && !r->disabled && r->body && r->body_len) {
        ocw_credential_reset cr = { r->user_id, { r->body, r->body_len } };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_credential_reset(&w, OCW_PROTOCOL_VERSION, &cr) == OCW_OK)
            ocd_nl_send_bytes(ep, conns, actor->fd, ocd_nl_enc, w.len);
    }
}

void ocd_nl_result_invite_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_invite_entry ents[OCW_MAX_INVITES];
    uint16_t n = 0;
    for (size_t i = 0; i < r->n_invites && n < OCW_MAX_INVITES; i++) ents[n++] = r->invites[i];
    ocw_invite_list il = { n, ents };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_invite_list(&w, OCW_PROTOCOL_VERSION, &il);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_invite_revoked(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    /* The ack carries the id so a client can drop that row without re-listing. */
    ocw_revoke_invite rv = { r->message_id };
    ocw_encode_invite_revoked(&w, OCW_PROTOCOL_VERSION, &rv);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

int ocd_nl_frame_invite_to_channel(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    ocw_channel_member_op op;
    if (ocw_decode_invite_to_channel(&p, &op) != OCW_OK) return -1;
    int jt = (hdr.msg_type == OCW_MSG_INVITE_TO_CHANNEL) ? OCD_JOB_INVITE_CHANNEL : OCD_JOB_REMOVE_CHANNEL;
    ocd_job *j = ocd_job_new(jt, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = op.channel_id;
    j->target_user_id = op.user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_list_members(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_list_members lm;
    if (ocw_decode_list_members(&p, &lm) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_MEMBERS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = lm.channel_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

/* User groups (REQ-307-309). Who may is the writer's to decide: owners
 * and admins manage groups, any member of a channel gives it one. */
int ocd_nl_frame_list_groups(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    if (ocw_decode_list_groups(&p) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_GROUPS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_create_group(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    ocw_update_group ug; memset(&ug, 0, sizeof ug);
    if (hdr.msg_type == OCW_MSG_CREATE_GROUP) {
        ocw_create_group cg;
        if (ocw_decode_create_group(&p, &cg) != OCW_OK) return -1;
        ug.handle = cg.handle; ug.name = cg.name; ug.description = cg.description;
    } else if (ocw_decode_update_group(&p, &ug) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(hdr.msg_type == OCW_MSG_CREATE_GROUP ? OCD_JOB_CREATE_GROUP : OCD_JOB_UPDATE_GROUP,
                           c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->group_id = ug.group_id;
    j->grp_handle = strndup((const char *)ug.handle.ptr, ug.handle.len);
    j->grp_name = strndup((const char *)ug.name.ptr, ug.name.len);
    j->grp_desc = strndup((const char *)ug.description.ptr, ug.description.len);
    if (!j->grp_handle || !j->grp_name || !j->grp_desc) { ocd_job_free(j); return -1; }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_delete_group(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_group_ref gr;
    if (ocw_decode_group_ref(&p, &gr) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_DELETE_GROUP, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->group_id = gr.group_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_group_add_members(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    static __thread ocw_group_members_op gm;
    if (ocw_decode_group_members_op(&p, &gm) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(hdr.msg_type == OCW_MSG_GROUP_ADD_MEMBERS ? OCD_JOB_GROUP_ADD_MEMBERS
                                                                     : OCD_JOB_GROUP_REMOVE_MEMBERS,
                           c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->group_id = gm.group_id;
    if (gm.count) {
        j->grp_uids = malloc(gm.count * sizeof *j->grp_uids);
        if (!j->grp_uids) { ocd_job_free(j); return -1; }
        memcpy(j->grp_uids, gm.user_ids, gm.count * sizeof *j->grp_uids);
        j->n_grp_uids = gm.count;
    }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_member_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    for (size_t i = 0; i < r->n_cmlist && conns[c->fd]; i++) {
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_member_entry me = { r->channel_id, r->cmlist[i].user_id,
                               r->cmlist[i].role, r->cmlist[i].joined_at };
        ocw_encode_member_entry(&w, OCW_PROTOCOL_VERSION, &me);
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    }
    if (!conns[c->fd]) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_members term = { r->channel_id, (uint32_t)r->n_cmlist };
    ocw_encode_members(&w, OCW_PROTOCOL_VERSION, &term);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    /* Then who is in only through a group (REQ-309): whom leave and remove
     * refuse, and whom the roster marks. */
    if (!conns[c->fd]) return;
    {
        uint64_t *via = r->n_cmlist ? malloc(r->n_cmlist * sizeof *via) : NULL;
        uint16_t nv = 0;
        for (size_t i = 0; via && i < r->n_cmlist; i++)
            if (r->cmlist[i].only_via_group) via[nv++] = r->cmlist[i].user_id;
        ocw_channel_via_group cv = { r->channel_id, nv, via };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_channel_via_group(&w, OCW_PROTOCOL_VERSION, &cv) == OCW_OK)
            ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
        free(via);
    }
}

void ocd_nl_result_group_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    uint16_t sent = 0;
    for (size_t i = 0; i < r->n_groups && ocd_nl_find_by_id(conns, r->conn_id); i++) {
        size_t len = encode_group(&r->groups[i]);
        if (len) { ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, len); sent++; }
    }
    if (!ocd_nl_find_by_id(conns, r->conn_id)) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_groups_end ge = { sent };
    if (ocw_encode_groups_end(&w, OCW_PROTOCOL_VERSION, &ge) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_group_changed(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Everyone sees every group (REQ-307): a composer offers them and a
     * profile lists them. Then who gained or lost a channel by it. */
    size_t len = 0;
    if (r->type == OCD_RES_GROUP_CHANGED) {
        if (r->n_groups) len = encode_group(&r->groups[0]);
    } else {
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_group_ref gr = { r->group_id };
        if (ocw_encode_group_deleted(&w, OCW_PROTOCOL_VERSION, &gr) == OCW_OK) len = w.len;
    }
    if (len) ocd_nl_send_to_all_authed(ep, conns, ocd_nl_enc, len);
    ocd_nl_deliver_membership(ep, conns, r);
}

void ocd_nl_result_group_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    uint8_t ctx[8];
    for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->group_id >> (56 - 8 * i));
    const char *why =
        r->err_code == OCW_ERR_FORBIDDEN          ? "only owners and admins manage groups"
      : r->err_code == OCW_ERR_UNKNOWN_GROUP      ? "no such group"
      : r->err_code == OCW_ERR_GROUP_HANDLE_TAKEN ? "something already answers to that @name"
      : r->err_code == OCW_ERR_INVALID_GROUP      ? "that group is not valid, or is at its limit"
      :                                            "group op rejected";
    ocw_error e = { r->err_code, 0, { ctx, sizeof ctx }, ocw_slice_str(why) };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}
