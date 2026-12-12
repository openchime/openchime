/* The event loop (netloop.h): notification preferences, keywords, mutes,
 * snoozes, the schedule, priorities, following threads and device tokens. */

#include "ocd/netloop.priv.h"
#include "ocd/email.smtp.h"
#include "ocd/webpages.h"

/* Something that can change a DND answer happened. The maintenance tick is
 * otherwise gated to one pass a minute (see ocd_nl_expire_snoozes), which is right for
 * the clock but far too slow for a person: setting quiet hours on one device
 * should reach everybody else's roster now, not on the next minute boundary. */
__thread int ocd_nl_dnd_dirty;

/* Do-not-disturb changing with no frame to hang it on.
 *
 * Both halves end by the CLOCK rather than by anyone doing something. A pause
 * runs out (REQ-278); quiet hours begin at 18:00 and end at 09:00 (REQ-136).
 * Nothing needs to clear a passed pause stamp — every reader treats one as
 * absent — but other people were told the fact, and only a frame can untell
 * them. Without this the badge would be right only for whoever happened to
 * reconnect after the boundary.
 *
 * So: clear lapsed stamps, then re-announce any user whose DND answer differs
 * from what they were last announced as. Comparing rather than announcing every
 * tick is what keeps a quiet box quiet — this runs on every epoll turn. */
void ocd_nl_expire_snoozes(int ep, conn **conns) {
    uint64_t now = ocs_clock_wall_ms();
    for (size_t i = 0; i < ocd_nl_nlive; i++) {
        conn *c = ocd_nl_live[i];
        if (!c || !c->authed || !c->dnd_until_ms || c->dnd_until_ms > now) continue;
        for (conn *u = ocd_nl_user_head(c->user_id); u; u = u->u_next)   /* every connection they hold */
            u->dnd_until_ms = 0;
        ocd_nl_dnd_dirty = 1;
    }

    /* The re-announce sweep walks every live connection, folding each one's
     * person through ocd_nl_dnd_of — and this function runs on EVERY epoll turn,
     * which under a busy transfer is many times a second. Paying that per turn
     * put real work on the hot path for an answer that had not changed.
     *
     * Two things can change it, and neither needs the hot path:
     *
     *   the CLOCK, at minute granularity, because that is the resolution quiet
     *   hours are expressed in — so once a minute is not an approximation, it
     *   is exactly often enough;
     *
     *   a PERSON, which sets the dirty flag, because waiting up to a minute to
     *   tell everyone you just turned quiet hours on would be a visible lag.
     */
    static __thread uint64_t last_min;
    uint64_t this_min = now / 60000ull;
    if (!ocd_nl_dnd_dirty && this_min == last_min) return;
    last_min = this_min;
    ocd_nl_dnd_dirty = 0;

    for (size_t i = 0; i < ocd_nl_nlive; i++) {
        conn *c = ocd_nl_live[i];
        if (!c || !c->authed) continue;
        if ((uint8_t)ocd_nl_dnd_of(conns, c->user_id) == c->dnd_announced) continue;
        /* ocd_nl_broadcast_presence stamps every connection this user holds, so they
         * are announced once however many devices they are on. */
        ocd_nl_broadcast_presence(ep, conns, c->user_id, ocd_nl_presence_of(conns, c->user_id));
    }
}

int ocd_nl_frame_register_device_token(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_register_device_token rd;
    if (ocw_decode_register_device_token(&p, &rd) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_REGISTER_DEVICE_TOKEN, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->device_platform = rd.platform;
    /* Not a token any device has: the writer refuses the empty one. */
    j->device_token = ocw_device_token_ok(rd.token.ptr, rd.token.len)
                    ? strndup((const char *)rd.token.ptr, rd.token.len) : strdup("");
    if (!j->device_token) return -1;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_unregister_device_token(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_slice tok;
    if (ocw_decode_unregister_device_token(&p, &tok) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_UNREGISTER_DEVICE_TOKEN, c->conn_id);
    if (!j) return -1;
    size_t tl = tok.len < OCW_DEVICE_TOKEN_MAX - 1 ? tok.len : OCW_DEVICE_TOKEN_MAX - 1;
    j->user_id = c->user_id;
    j->device_token = strndup((const char *)tok.ptr, tl);
    if (!j->device_token) return -1;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_device_token_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_device_token_ack ack = { (uint8_t)(r->type == OCD_RES_DEVICE_TOKEN_OK ? 1 : 0), r->err_code };
    ocw_encode_device_token_ack(&w, OCW_PROTOCOL_VERSION, &ack);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

int ocd_nl_frame_set_channel_thread_follow(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    /* Every thread in a conversation (REQ-282); answered, as a level is,
     * with the snapshot to each of the user's connections. */
    ocw_set_channel_thread_follow sf;
    if (ocw_decode_set_channel_thread_follow(&p, &sf) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_CHANNEL_THREAD_FOLLOW, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->channel_id = sf.channel_id; j->follow_on = sf.on;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_thread_follow(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_thread_follow tf;
    if (ocw_decode_set_thread_follow(&p, &tf) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_THREAD_FOLLOW, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->parent_id = tf.root_id;
    j->channel_id = tf.channel_id; j->follow_on = tf.on;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_notify_default(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_notify_default nd;
    if (ocw_decode_set_notify_default(&p, &nd) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_NOTIFY_DEFAULT, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->notify_level = nd.level;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_mute(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_mute sm;
    if (ocw_decode_set_mute(&p, &sm) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_MUTE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->channel_id = sm.channel_id;
    j->hook_disabled = sm.muted;      /* the flag field, reused */
    j->snooze_minutes = sm.minutes;   /* how long, from now (REQ-137) */
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_notify_pref(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_notify_pref sp;
    if (ocw_decode_set_notify_pref(&p, &sp) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_NOTIFY_PREF, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->channel_id = sp.channel_id; j->notify_level = sp.level;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_schedule(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_schedule sc; ocw_schedule_day days[OCW_SCHEDULE_DAYS];
    if (ocw_decode_schedule(&p, &sc, days) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_SCHEDULE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->sched_mode = sc.mode;
    j->sched_tz_offset_min = sc.tz_offset_min;
    j->sched_start_min = sc.start_min;
    j->sched_end_min = sc.end_min;
    if (sc.count) {
        j->sched_days = calloc(sc.count, sizeof *j->sched_days);
        if (j->sched_days) {
            memcpy(j->sched_days, days, sc.count * sizeof *j->sched_days);
            j->n_sched_days = sc.count;
        }
    }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_keywords(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_slice terms[OCW_MAX_KEYWORDS]; uint8_t n = 0;
    if (ocw_decode_set_keywords(&p, terms, OCW_MAX_KEYWORDS, &n) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_KEYWORDS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    if (n) {
        j->kw_terms = calloc(n, sizeof *j->kw_terms);
        for (uint8_t i = 0; j->kw_terms && i < n; i++) {
            size_t len = terms[i].len < OCW_KEYWORD_MAX - 1 ? terms[i].len : OCW_KEYWORD_MAX - 1;
            char *t = malloc(len + 1);
            if (!t) break;
            if (len) memcpy(t, terms[i].ptr, len);
            t[len] = '\0';
            j->kw_terms[j->n_kw_terms++] = t;
        }
    }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_user_mute(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_user_mute sm;
    if (ocw_decode_set_user_mute(&p, &sm) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_USER_MUTE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->target_user_id = sm.muted_id;
    j->mute_on = sm.on ? 1 : 0;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_search_exclude(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_search_exclude se;
    if (ocw_decode_set_search_exclude(&p, &se) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_SEARCH_EXCLUDE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = se.channel_id;
    j->mute_on = se.on ? 1 : 0;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_priority(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    uint64_t people[OCW_MAX_PRIORITY]; uint8_t n = 0;
    if (ocw_decode_set_priority(&p, people, OCW_MAX_PRIORITY, &n) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_PRIORITY, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    if (n) {
        j->pri_people = calloc(n, sizeof *j->pri_people);
        if (j->pri_people) {
            memcpy(j->pri_people, people, n * sizeof *j->pri_people);
            j->n_pri_people = n;
        }
    }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_snooze(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_snooze ss;
    if (ocw_decode_set_snooze(&p, &ss) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_SNOOZE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->snooze_minutes = ss.minutes;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

ocd_email     *ocd_nl_email;
const uint8_t *ocd_nl_mail_key;

void ocd_nl_email_wake(void) { ocd_email_wake(__atomic_load_n(&ocd_nl_email, __ATOMIC_ACQUIRE)); }

int ocd_nl_frame_set_email_prefs(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_email_prefs ep_;
    if (ocw_decode_email_prefs(&p, &ep_) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_EMAIL_PREFS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->email_prefs = ep_;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

/* To every one of the person's connections, as the rest of their settings. */
void ocd_nl_result_email_prefs(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_email_prefs(&w, OCW_PROTOCOL_VERSION, &r->email_prefs) == OCW_OK) ocd_nl_send_to_user(ep, conns, r->user_id, 0, buf, w.len);
}

/* `/mail/confirm` and `/mail/stop` (EMAIL.md §8): a link in a mail sent with the
 * smtp provider, its address and signature in the query. A GET asks; a POST does
 * it -- the page's button, or the reader's own unsubscribe (RFC 8058), which
 * comes from no page of ours, so the signature alone says it is allowed. */
int ocd_nl_on_mail_link(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw) {
    const uint8_t *key = __atomic_load_n(&ocd_nl_mail_key, __ATOMIC_ACQUIRE);
    const char *qm = memchr(req->path, '?', req->path_len);
    size_t plen = qm ? (size_t)(qm - req->path) : req->path_len, ql = qm ? req->path_len - plen - 1 : 0;
    int what = plen == 13 && memcmp(req->path, "/mail/confirm", 13) == 0 ? OCD_EMAIL_LINK_CONFIRM
             : plen == 10 && memcmp(req->path, "/mail/stop", 10) == 0 ? OCD_EMAIL_LINK_STOP : 0;
    char q[1400], to[256] = "", sig[64] = "";
    int post = req->method_len == 4 && memcmp(req->method, "POST", 4) == 0;
    if (!key || !what || ql >= sizeof q) { ocd_nl_http_reply(c, 404, "text/plain", "not found\n", 10); return -1; }
    memcpy(q, qm ? qm + 1 : "", ql);
    q[ql] = '\0';
    int ok = ocd_nl_query_get(q, "a", to, sizeof to) == 0 && ocd_nl_query_get(q, "s", sig, sizeof sig) == 0 && ocd_email_address_ok(to) &&
             ocd_email_link_ok(key, what, to, sig);
    if (ok && post) {
        ocd_job *j = ocd_job_new(OCD_JOB_EMAIL_LINK, 0);
        if (!j) return -1;
        j->mail_what = what;
        snprintf(j->mail_address, sizeof j->mail_address, "%s", to);
        ocd_dbwriter_submit(dbw, j);
    }
    size_t len = 0;
    char *page = ocd_page_mail(what == OCD_EMAIL_LINK_CONFIRM, !ok ? -1 : post, to, &len);
    if (page) ocd_nl_http_reply(c, ok ? 200 : 400, "text/html; charset=utf-8", page, len);
    else ocd_nl_http_reply(c, 500, "text/plain", "error\n", 6);
    free(page);
    return -1;
}

int ocd_nl_frame_list_notify_prefs(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    if (ocw_decode_list_notify_prefs(&p) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_NOTIFY_PREFS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_notify_prefs(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    if (!r->user_id) return;          /* the mute sweep found nothing (REQ-137) */
    /* Sync the settings snapshot to *all* of the user's connections, so a
     * change on one device updates the others (REQ-130/131). */
    static __thread ocw_notify_pref_entry ents[OCW_MAX_NOTIFY_PREFS];
    uint16_t n = 0;
    for (size_t i = 0; i < r->n_nprefs && n < OCW_MAX_NOTIFY_PREFS; i++) {
        ents[n].channel_id = r->nprefs[i].channel_id;
        ents[n].level = r->nprefs[i].level;
        ents[n].muted = r->nprefs[i].muted;      /* */
        ents[n].follow_threads = r->nprefs[i].follow_threads;   /* REQ-282 */
        ents[n].muted_until_ms = r->nprefs[i].muted_until_ms;   /* REQ-137 */
        n++;
    }
    /* Designated, not positional: adding `notify_default` before `count` silently
     * assigned the count to the new field. A positional initializer turns "one new
     * struct field" into a data corruption with no compiler error worth the name. */
    ocw_notify_prefs np;
    np.notify_default = r->np_default;        /* REQ-134 */
    np.count          = n;
    np.entries        = ents;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_notify_prefs(&w, OCW_PROTOCOL_VERSION, &np);
    size_t len = w.len;
    ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, len);
    /* The rest of the user's notification state travels with it, each in its
     * own frame — NOTIFY_PREFS ends in a repeated list, so a field added to
     * its fixed part would shift every entry after the first. One request
     * answers with all of it, in a fixed order: pause, schedule, alerts. */
    {
        uint8_t sbuf[32]; ocw_wbuf sw; ocw_wbuf_init(&sw, sbuf, sizeof sbuf);
        ocw_snooze sn = { r->snooze_until_ms };
        ocw_encode_snooze(&sw, OCW_PROTOCOL_VERSION, &sn);
        for (conn *c = ocd_nl_user_head(r->user_id); c; c = c->u_next)
            c->dnd_until_ms = r->snooze_until_ms;
        ocd_nl_send_to_user(ep, conns, r->user_id, 0, sbuf, sw.len);
    }
    {
        /* The schedule rides the same answer, and into the net thread's own
         * copy: other people's DND badge is computed from it. */
        ocd_nl_cache_schedule(conns, r->user_id, r);
        ocw_schedule sc = { r->sc_mode, r->sc_tz_offset_min, r->sc_start_min,
                           r->sc_end_min, r->sc_n_days, r->sc_days };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_encode_schedule(&w, OCW_PROTOCOL_VERSION, &sc);
        size_t sl = w.len;
        ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, sl);
    }
    {
        ocw_slice terms[OCW_MAX_KEYWORDS];
        for (uint8_t i = 0; i < r->al_n_terms; i++) terms[i] = ocw_slice_str(r->al_terms[i]);
        ocw_alert_prefs ap = { r->al_n_terms, terms, r->al_n_people, r->al_people };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_encode_alert_prefs(&w, OCW_PROTOCOL_VERSION, &ap);
        size_t al = w.len;
        ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, al);
    }
    if (r->mu_have) {
        /* And whom they have muted, the other list about WHO. */
        ocw_muted_users mu = { r->mu_n, r->mu_ids };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_muted_users(&w, OCW_PROTOCOL_VERSION, &mu) == OCW_OK)
            ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, w.len);
    }
    if (r->bl_have) {
        /* And whom they block, with who may start a DM with them. */
        ocw_blocks bl = { r->bl_privacy, r->bl_n, r->bl_ids };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_blocks(&w, OCW_PROTOCOL_VERSION, &bl) == OCW_OK)
            ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, w.len);
    }
    if (r->se_have) {
        /* And what they leave out of their search (REQ-081). */
        ocw_search_excluded se = { r->se_n, r->se_ids };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_search_excluded(&w, OCW_PROTOCOL_VERSION, &se) == OCW_OK)
            ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, w.len);
    }
    ocd_nl_result_email_prefs(ep, conns, dbw, r);                 /* and their email (REQ-367) */
}

void ocd_nl_result_schedule(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Self-only, and to EVERY connection the user holds: a schedule set on
     * one device that left another showing the old one would be two answers
     * to "when am I quiet", which is the thing REQ-136 exists to prevent. */
    ocw_schedule sc = { r->sc_mode, r->sc_tz_offset_min, r->sc_start_min, r->sc_end_min,
                       r->sc_n_days, r->sc_days };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_schedule(&w, OCW_PROTOCOL_VERSION, &sc);
    ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, w.len);
    /* And into the net thread's own copy, which is what other people's DND
     * badge is computed from. The tick below announces the change. */
    ocd_nl_cache_schedule(conns, r->user_id, r);
}

void ocd_nl_result_muted_users(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* To every connection of theirs: a mute set on one device holds on all.
     * The muted person is sent nothing. */
    ocw_muted_users mu = { r->mu_n, r->mu_ids };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_muted_users(&w, OCW_PROTOCOL_VERSION, &mu) == OCW_OK)
        ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, w.len);
}

void ocd_nl_result_search_excluded(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* To every connection of theirs: left out on one device, left out on all. */
    ocw_search_excluded se = { r->se_n, r->se_ids };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_search_excluded(&w, OCW_PROTOCOL_VERSION, &se) == OCW_OK)
        ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, w.len);
}

void ocd_nl_result_snooze(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    /* To the user's own connections: when it ends, which only they may know.
     * Then re-announce their presence to everyone else, because the FACT is
     * public — a sender should learn it before writing, not after being
     * ignored (REQ-122). */
    uint8_t sbuf[32]; ocw_wbuf sw; ocw_wbuf_init(&sw, sbuf, sizeof sbuf);
    ocw_snooze sn = { r->snooze_until_ms };
    ocw_encode_snooze(&sw, OCW_PROTOCOL_VERSION, &sn);
    for (conn *c = ocd_nl_user_head(r->user_id); c; c = c->u_next)
        c->dnd_until_ms = r->snooze_until_ms;
    ocd_nl_send_to_user(ep, conns, r->user_id, 0, sbuf, sw.len);
    ocd_nl_broadcast_presence(ep, conns, r->user_id, ocd_nl_presence_of(conns, r->user_id));
}

void ocd_nl_result_notify_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("notify pref error") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

/* Cache one user's schedule on every connection they hold. A schedule is a fact
 * about a person, not about a device: leaving one connection on the old one
 * would be two answers to "when am I quiet", which is what REQ-136 exists to
 * prevent. */
void ocd_nl_cache_schedule(conn **conns, uint64_t uid, const ocd_dbres *r) {
    (void)conns;
    ocd_nl_dnd_dirty = 1;
    for (conn *c = ocd_nl_user_head(uid); c; c = c->u_next) {
        c->sc_mode          = r->sc_mode;
        c->sc_tz_offset_min = r->sc_tz_offset_min;
        c->sc_start_min     = r->sc_start_min;
        c->sc_end_min       = r->sc_end_min;
        c->sc_n_days        = r->sc_n_days > OCW_SCHEDULE_DAYS ? OCW_SCHEDULE_DAYS : r->sc_n_days;
        for (uint8_t i = 0; i < c->sc_n_days; i++) c->sc_days[i] = r->sc_days[i];
    }
}

/* SET_CLOSED: a DM out of the sender's sidebar, or back in it. */
int ocd_nl_frame_set_closed(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_closed sc;
    if (ocw_decode_set_closed(&p, &sc) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_CLOSED, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->channel_id = sc.channel_id; j->conv_close = sc.closed;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

/* CONVERSATION_CLOSED to every connection of the person: their sidebar is one. */
void ocd_nl_send_conv_closed(int ep, conn **conns, uint64_t uid, uint64_t channel_id, uint8_t closed, uint64_t except_conn) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_closed m = { channel_id, closed };
    if (ocw_encode_conversation_closed(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK)
        ocd_nl_send_to_user(ep, conns, uid, except_conn, buf, w.len);
}

void ocd_nl_result_conv_closed(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocd_nl_send_conv_closed(ep, conns, r->user_id, r->channel_id, r->conv_close, 0);
}
