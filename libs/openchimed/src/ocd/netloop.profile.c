/* The event loop (netloop.h): a person's own profile and settings. */

#include "ocd/netloop.priv.h"

int ocd_nl_frame_deactivate_self(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr; (void)p;
    /* A removal of oneself (REQ-033): the result drops this person's
     * connections, this one among them, as a removal does. */
    ocd_job *j = ocd_job_new(OCD_JOB_DEACTIVATE_SELF, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_collapsed(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_collapsed sc;
    if (ocw_decode_set_collapsed(&p, &sc) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_COLLAPSED, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->message_id = sc.message_id; j->save_op = sc.on ? 1 : 0;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_collapsed(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* The person's own set, so every device of theirs shows it; nobody
     * else hears of it. */
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_set_collapsed sc = { r->message_id, r->save_op };
    ocw_encode_collapsed_updated(&w, OCW_PROTOCOL_VERSION, &sc);
    size_t len = w.len;
    for (conn *t = ocd_nl_user_head(r->user_id), *next; t; t = next) {
        next = t->u_next;
        ocd_nl_send_bytes(ep, conns, t->fd, ocd_nl_enc, len);
    }
}

int ocd_nl_frame_get_profile(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    /* A member's whole profile, 0 for mine; the answer goes to this
     * connection alone. */
    ocw_get_profile gp;
    if (ocw_decode_get_profile(&p, &gp) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_GET_PROFILE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->message_id = gp.user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_avatar(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_avatar sa;
    if (ocw_decode_set_avatar(&p, &sa) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_AVATAR, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->message_id = sa.attachment_id;      /* 0 clears */
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_status(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_status ss;
    if (ocw_decode_set_status(&p, &ss) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_STATUS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    /* body = emoji, ch_name = text, message_id = expiry: the job struct's
     * generic slots, named at the point of use rather than grown per feature. */
    ocd_job_set_body(j, ss.emoji.ptr, ss.emoji.len);
    j->ch_name = ss.text.len ? strndup((const char *)ss.text.ptr, ss.text.len)
                             : strdup("");
    j->message_id = ss.expires_at;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_profile(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_profile sp;
    if (ocw_decode_set_profile(&p, &sp) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_PROFILE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->pf_full_name = ocd_nl_slice_dup(sp.full_name);
    j->pf_title     = ocd_nl_slice_dup(sp.title);
    j->pf_pronouns  = ocd_nl_slice_dup(sp.pronouns);
    j->pf_voice_id  = ocd_nl_slice_dup(sp.voice_id);
    j->pf_pronunciation = ocd_nl_slice_dup(sp.pronunciation);
    j->pf_phone     = ocd_nl_slice_dup(sp.phone);
    j->pf_timezone  = ocd_nl_slice_dup(sp.timezone);
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_profile_field(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_profile_field sf;
    if (ocw_decode_set_profile_field(&p, &sf) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_PROFILE_FIELD, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->message_id = sf.field_id;
    j->pfd_op = sf.op; j->pfd_kind = sf.kind; j->pfd_position = sf.position;
    j->pf_name = ocd_nl_slice_dup(sf.label);
    if (sf.section.len) j->pf_section = ocd_nl_slice_dup(sf.section);
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_profile_field_value(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_profile_field_value fv;
    if (ocw_decode_set_profile_field_value(&p, &fv) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_PROFILE_FIELD_VALUE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->message_id = fv.field_id;
    j->pf_name = ocd_nl_slice_dup(fv.value);
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_out_of_office(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_out_of_office so;
    if (ocw_decode_set_out_of_office(&p, &so) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_OUT_OF_OFFICE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->ooo_start = so.start_ms; j->ooo_end = so.end_ms;
    j->pf_name = ocd_nl_slice_dup(so.message);
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_tz_offset(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_tz_offset tz;
    if (ocw_decode_set_tz_offset(&p, &tz) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_TZ_OFFSET, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->tz_offset_min = tz.tz_offset_min;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_client_setting(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_client_setting cs;
    if (ocw_decode_set_client_setting(&p, &cs) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_CLIENT_SETTING, c->conn_id);
    if (!j) return -1;
    size_t ctl = cs.client_type.len < OCW_CLIENT_TYPE_MAX ? cs.client_type.len : OCW_CLIENT_TYPE_MAX;
    size_t kl  = cs.key.len   < OCW_SETTING_KEY_MAX   ? cs.key.len   : OCW_SETTING_KEY_MAX;
    size_t vl  = cs.value.len < OCW_SETTING_VALUE_MAX ? cs.value.len : OCW_SETTING_VALUE_MAX;
    j->user_id = c->user_id;
    j->cs_client_type = strndup((const char *)cs.client_type.ptr, ctl);
    j->cs_key   = strndup((const char *)cs.key.ptr, kl);
    j->cs_value = strndup((const char *)cs.value.ptr, vl);
    if (!j->cs_client_type || !j->cs_key || !j->cs_value) return -1;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_list_client_settings(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_list_client_settings ls;
    if (ocw_decode_list_client_settings(&p, &ls) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_CLIENT_SETTINGS, c->conn_id);
    if (!j) return -1;
    size_t ctl = ls.client_type.len < OCW_CLIENT_TYPE_MAX ? ls.client_type.len : OCW_CLIENT_TYPE_MAX;
    j->user_id = c->user_id;
    j->cs_client_type = strndup((const char *)ls.client_type.ptr, ctl);
    if (!j->cs_client_type) return -1;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_email(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_email se;
    if (ocw_decode_set_email(&p, &se) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_EMAIL, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    /* One byte past the limit is still too long: the writer refuses it. */
    size_t nl = se.email.len <= OCW_MAX_EMAIL ? se.email.len : OCW_MAX_EMAIL + 1;
    j->pf_name = strndup((const char *)se.email.ptr, nl);
    if (!j->pf_name) return -1;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_display_name(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_display_name sn;
    if (ocw_decode_set_display_name(&p, &sn) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_DISPLAY_NAME, c->conn_id);
    if (!j) return -1;
    /* Whole: the writer refuses a name over the cap (FORBIDDEN), and a
     * cut here would store a shorter one, maybe inside a character. */
    j->user_id = c->user_id;
    j->pf_name = strndup((const char *)sn.name.ptr, sn.name.len);
    if (!j->pf_name) return -1;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_profile_fields(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* The definitions changed: to everyone, whose editors and cards follow
     * them (ch_fanout); otherwise to the asker. */
    ocw_profile_field pf[OCW_MAX_PROFILE_FIELDS];
    uint8_t n = 0;
    for (size_t i = 0; i < r->n_pfd && n < OCW_MAX_PROFILE_FIELDS; i++, n++) {
        pf[n].field_id = r->pfd[i].id;
        pf[n].kind     = r->pfd[i].kind;
        pf[n].position = r->pfd[i].position;
        pf[n].label    = ocw_slice_str(r->pfd[i].label);
        pf[n].section  = ocw_slice_str(r->pfd[i].section);
    }
    ocw_profile_fields fl = { n, pf };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_profile_fields(&w, OCW_PROTOCOL_VERSION, &fl) != OCW_OK) return;
    if (r->ch_fanout) {
        ocd_nl_send_to_all_authed(ep, conns, ocd_nl_enc, w.len);
    } else {
        conn *c = ocd_nl_find_by_id(conns, r->conn_id);
        if (c) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    }
}

void ocd_nl_result_profile_info(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c && !r->pf_fanout) return;
    ocw_profile_info pi;
    memset(&pi, 0, sizeof pi);
    pi.user_id        = r->user_id;
    pi.display_name   = ocw_slice_str(r->author_name ? r->author_name : "");
    pi.email          = ocw_slice_str(r->body ? (const char *)r->body : "");
    pi.status_emoji   = ocw_slice_str(r->st_emoji ? r->st_emoji : "");
    pi.status_text    = ocw_slice_str(r->st_text ? r->st_text : "");
    pi.status_expires = r->st_expires;
    pi.title          = ocw_slice_str(r->pf_title ? r->pf_title : "");
    pi.timezone       = ocw_slice_str(r->pf_tz ? r->pf_tz : "");
    pi.avatar_id      = r->pf_avatar;
    pi.role           = r->role;
    pi.full_name      = ocw_slice_str(r->pf_full_name ? r->pf_full_name : "");
    pi.pronouns       = ocw_slice_str(r->pf_pronouns ? r->pf_pronouns : "");
    pi.voice_id       = ocw_slice_str(r->pf_voice_id ? r->pf_voice_id : "");
    pi.pronunciation  = ocw_slice_str(r->pf_pronunciation ? r->pf_pronunciation : "");
    pi.phone          = ocw_slice_str(r->pf_phone ? r->pf_phone : "");
    for (size_t i = 0; i < r->n_pfv && pi.n_fields < OCW_MAX_PROFILE_FIELDS; i++) {
        pi.fields[pi.n_fields].field_id = r->pfv[i].field_id;
        pi.fields[pi.n_fields].value    = ocw_slice_str(r->pfv[i].value);
        pi.n_fields++;
    }
    pi.ooo_start      = r->pf_ooo_start;
    pi.ooo_end        = r->pf_ooo_end;
    pi.ooo_message    = ocw_slice_str(r->pf_ooo_message ? r->pf_ooo_message : "");
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_profile_info(&w, OCW_PROTOCOL_VERSION, &pi);
    if (r->pf_fanout) {
        /* Their own change: every device they are signed in on, the one
         * that saved it among them, shows it now (REQ-240). */
        size_t len = w.len;
        for (conn *t = ocd_nl_user_head(r->user_id), *next; t; t = next) {
            next = t->u_next;
            ocd_nl_send_bytes(ep, conns, t->fd, ocd_nl_enc, len);
        }
    } else {
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    }
}

void ocd_nl_result_client_settings(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Sync the bucket snapshot to *all* of the user's connections, so a change
     * on one device reaches the others; each client folds it only if the
     * client_type matches its own (per-frontend buckets). */
    static __thread ocw_client_setting_entry ents[OCW_MAX_CLIENT_SETTINGS];
    uint16_t n = 0;
    for (size_t i = 0; i < r->n_cslist && n < OCW_MAX_CLIENT_SETTINGS; i++) {
        ents[n].key = ocw_slice_str(r->cslist[i].key ? r->cslist[i].key : "");
        ents[n].value = ocw_slice_str(r->cslist[i].value ? r->cslist[i].value : "");
        n++;
    }
    ocw_client_settings cst = { ocw_slice_str(r->cs_client_type ? r->cs_client_type : ""), n, ents };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_client_settings(&w, OCW_PROTOCOL_VERSION, &cst);
    size_t len = w.len;
    ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, len);
}

void ocd_nl_result_profile_updated(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* A display-name change (REQ-020): fan it to every authed connection so all
     * rosters update; the originator reads it as its own ack (a password change
     * echoes the unchanged name, which is a harmless roster no-op). */
    ocw_profile_updated pu = { r->user_id, ocw_slice_str(r->profile_name ? r->profile_name : "") };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_profile_updated(&w, OCW_PROTOCOL_VERSION, &pu);
    size_t len = w.len;
    ocd_nl_send_to_all_authed(ep, conns, ocd_nl_enc, len);
}

void ocd_nl_result_profile_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("profile update rejected") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}
