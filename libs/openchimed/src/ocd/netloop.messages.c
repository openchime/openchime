/* The event loop (netloop.h): writing messages -- sending, replying, editing,
 * deleting and restoring, reactions, pins, moving, polls, to-dos, typing and
 * unfurls. */

#include "ocd/netloop.priv.h"

__thread const struct pdm_s *ocd_nl_fan_only;

/* Fixed-window send rate limit (REQ-190). Returns 1 if this send is within
 * budget for the current window, 0 if the cap is exceeded. */
int ocd_nl_send_rate_ok(conn *c) {
    if (c->send_rate_max == 0) return 1;   /* development mode, OPENCHIME_DEV_SEND_RATE=0 */
    uint64_t now = ocd_nl_now_ms();
    if (now - c->send_win_start >= SEND_RATE_WINDOW_MS) {
        c->send_win_start = now;
        c->send_count = 0;
    }
    c->send_count++;
    return c->send_count <= c->send_rate_max;
}

/* One more event in a fixed window: 1 within `max` per `window_ms`, else 0. */
int ocd_nl_win_ok(struct rate_win *w, uint32_t max, uint32_t window_ms) {
    uint64_t now = ocd_nl_now_ms();
    if (now - w->start >= window_ms) { w->start = now; w->count = 0; }
    return ++w->count <= max;
}

/* Write `buf` to every connection of every listed member except `except_uid`
 * (0: nobody excepted), each connection once however often its user is listed.
 * A write that fails closes that connection; the walk takes its successor first,
 * and a close frees only the connection it closes. */
void ocd_nl_fanout_members(int ep, conn **conns, const uint64_t *m, size_t n,
                           uint64_t except_uid, const uint8_t *buf, size_t len) {
    uint64_t gen = ++ocd_nl_fan_gen;
    for (size_t i = 0; i < n; i++) {
        if (except_uid && m[i] == except_uid) continue;
        for (conn *c = ocd_nl_user_head(m[i]), *next; c; c = next) {
            next = c->u_next;
            if (c->fan_gen == gen) continue;
            if (ocd_nl_fan_only && !ocd_nl_pdm_conn_bound(ocd_nl_fan_only, c->conn_id)) continue;
            c->fan_gen = gen;
            ocd_nl_send_bytes(ep, conns, c->fd, buf, len);
        }
    }
}

void ocd_nl_fanout_members_but(int ep, conn **conns, const uint64_t *m, size_t n,
                               const conn *except, const uint8_t *buf, size_t len) {
    uint64_t gen = ++ocd_nl_fan_gen;
    for (size_t i = 0; i < n; i++) {
        for (conn *c = ocd_nl_user_head(m[i]), *next; c; c = next) {
            next = c->u_next;
            if (c == except || c->fan_gen == gen) continue;
            if (ocd_nl_fan_only && !ocd_nl_pdm_conn_bound(ocd_nl_fan_only, c->conn_id)) continue;
            c->fan_gen = gen;
            ocd_nl_send_bytes(ep, conns, c->fd, buf, len);
        }
    }
}

/* A parent's THREAD_META to every member, after a reply to it was posted or
 * deleted (REQ-060): the count, the last reply's time and the repliers, so an
 * open transcript keeps them without a reload. */
void ocd_nl_fanout_thread_meta(int ep, conn **conns, const ocd_dbres *r) {
    if (!r->parent_id) return;
    ocw_thread_meta tm = { .message_id = r->parent_id, .reply_count = r->reply_count,
                          .last_reply_at = r->thread_last_reply_at, .n_repliers = r->n_repliers };
    memcpy(tm.repliers, r->repliers, sizeof tm.repliers);
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_thread_meta(&w, OCW_PROTOCOL_VERSION, &tm) == OCW_OK)
        ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, w.len);
}

/* Encode one action entry (REQ-058, ARCH-115) into `w`. */
int ocd_nl_encode_action_entry(ocw_wbuf *w, const struct ocd_replay_action *a) {
    ocw_action ac = { a->message_id, a->channel_id, a->actor_id,
                     ocw_slice_str(a->actor_name ? a->actor_name : ""), a->text_start, a->text_len };
    return ocw_encode_action(w, OCW_PROTOCOL_VERSION, &ac) == OCW_OK;
}

/* A result's actions, to its members, right behind the frame they describe:
 * BROADCAST, THREAD_REPLY, MSG_EDITED or MSG_RESTORED (REQ-058). The array is
 * the one the replays read, so live and reloaded state come from the same rows. */
void ocd_nl_fanout_actions(int ep, conn **conns, const ocd_dbres *r) {
    for (size_t i = 0; i < r->n_ract; i++) {
        ocw_wbuf w;
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (!ocd_nl_encode_action_entry(&w, &r->ract[i])) break;
        ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, w.len);
    }
}

/* Encode one poll entry (REQ-225) into `w`. Without `mine`, the selection is
 * left out (OCW_POLL_HAS_MINE cleared): the frame is going to the whole
 * conversation, and nobody's choice belongs on it. */
int ocd_nl_encode_poll_entry(ocw_wbuf *w, const struct ocd_replay_poll *e, int mine) {
    ocw_poll_msg m;
    memset(&m, 0, sizeof m);
    m.message_id = e->message_id;
    m.channel_id = e->channel_id;
    m.flags = mine ? e->flags : (uint8_t)(e->flags & ~OCW_POLL_HAS_MINE);
    m.close_at_ms = e->close_at_ms;
    m.voters = e->voters;
    m.mine = mine ? e->mine : 0;
    m.n_options = e->n_options;
    for (uint8_t i = 0; i < e->n_options; i++) {
        m.options[i].label = ocw_slice_str(e->labels[i] ? e->labels[i] : "");
        m.options[i].count = e->counts[i];
    }
    return ocw_encode_poll(w, OCW_PROTOCOL_VERSION, &m) == OCW_OK;
}

/* A result's polls, to its members, after the ACTION of the message they
 * belong to, so the action pairing a client relies on is undisturbed. */
void ocd_nl_fanout_polls(int ep, conn **conns, const ocd_dbres *r) {
    for (size_t i = 0; i < r->n_rpoll; i++) {
        ocw_wbuf w;
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (!ocd_nl_encode_poll_entry(&w, &r->rpoll[i], 0)) break;
        ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, w.len);
    }
}

/* Encode one to-do entry: a TODO frame for its range of the list's tasks. */
int ocd_nl_encode_todo_entry(ocw_wbuf *w, const struct ocd_replay_todo *e) {
    static ocw_todo_msg m;
    memset(&m, 0, sizeof m);
    m.message_id = e->message_id;
    m.channel_id = e->channel_id;
    m.author_id = e->author_id;
    m.title = ocw_slice_str(e->title ? e->title : "");
    m.total = e->total;
    m.first = e->first;
    m.n = e->n;
    for (uint8_t i = 0; i < e->n; i++) {
        m.tasks[i].name = ocw_slice_str(e->tasks[i].name ? e->tasks[i].name : "");
        m.tasks[i].description = ocw_slice_str(e->tasks[i].desc ? e->tasks[i].desc : "");
        m.tasks[i].done = e->tasks[i].done;
        m.tasks[i].done_by = e->tasks[i].done_by;
        m.tasks[i].done_at_ms = e->tasks[i].done_at_ms;
    }
    return ocw_encode_todo(w, OCW_PROTOCOL_VERSION, &m) == OCW_OK;
}

/* A result's to-do lists, to its members, after its polls. */
void ocd_nl_fanout_todos(int ep, conn **conns, const ocd_dbres *r) {
    for (size_t i = 0; i < r->n_rtodo; i++) {
        ocw_wbuf w;
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (!ocd_nl_encode_todo_entry(&w, &r->rtodo[i])) break;
        ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, w.len);
    }
}

/* Queue a non-fatal SEND_RATE_LIMITED error echoing the offending idempotency
 * token (so the client can correlate the dropped send). Returns ocd_nl_out_append's
 * result: 0 keep the connection, -1 (buffer full) -> caller closes. */
int ocd_nl_reject_send_rate(conn *c, const uint8_t idem[OCD_IDEM_LEN]) {
    uint8_t tmp[96]; ocw_wbuf w; ocw_wbuf_init(&w, tmp, sizeof tmp);
    ocw_slice ctx = { idem, idem ? OCD_IDEM_LEN : 0 };   /* none for a frame that carries no key */
    ocw_error e = { OCW_ERR_SEND_RATE_LIMITED, 0, ctx, ocw_slice_str("send rate exceeded") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    return ocd_nl_out_append(c, tmp, w.len);
}

/* A body past OCW_MAX_BODY_SIZE that still fits in a frame decodes, but the
 * BROADCAST encoder refuses it: taken, it would be stored and acknowledged and
 * then reach nobody. So it is refused here, before any job, and the connection
 * goes on (PROTOCOL.md §5.1). */
static int reject_body_too_large(conn *c, const uint8_t idem[OCD_IDEM_LEN]) {
    uint8_t tmp[128]; ocw_wbuf w; ocw_wbuf_init(&w, tmp, sizeof tmp);
    ocw_slice ctx = { idem, OCD_IDEM_LEN };
    ocw_error e = { OCW_ERR_BODY_TOO_LARGE, 0, ctx, ocw_slice_str(ocw_error_text(OCW_ERR_BODY_TOO_LARGE)) };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    return ocd_nl_out_append(c, tmp, w.len);
}

/* Queue the URLs of a just-committed body for fetching — the first
 * OCD_UNFURL_MAX_URLS of them, extracted by the shared scanner so the daemon
 * fetches exactly the addresses a client links. An address in a spoiler is left
 * alone: its card would show, under the message, what the spoiler hides
 * (MARKDOWN.md §1d). Fire-and-forget. */
void ocd_nl_unfurl_enqueue(const uint8_t *body, size_t len,
                           uint64_t channel_id, uint64_t message_id) {
    if (!ocd_nl_unfurler || !body || !len) return;
    oct_url_span sp[OCD_UNFURL_MAX_URLS];
    size_t n = oct_rt_visible_urls((const char *)body, len, sp, OCD_UNFURL_MAX_URLS);
    for (size_t i = 0; i < n; i++)
        ocd_unfurler_fetch(ocd_nl_unfurler, channel_id, message_id,
                          (const char *)body + sp[i].start, sp[i].len);
}

void ocd_nl_broadcast_set_attach(ocw_broadcast *b, const ocd_attach_meta *att, size_t n) {
    b->n_attach = ocd_nl_fill_attach_entries(b->attach, att, n);
}

int ocd_nl_frame_send(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_send s = {0};
    if (ocw_decode_send(&p, &s) != OCW_OK) return -1;
    if (s.body.len > OCW_MAX_BODY_SIZE) { if (reject_body_too_large(c, s.idem) != 0) return -1; return FRAME_NEXT; }
    if (ocd_nl_pdm_refuses(c, s.channel_id)) { if (ocd_nl_pdm_forbid(c, s.idem, OCD_IDEM_LEN) != 0) return -1; return FRAME_NEXT; }
    if (!ocd_nl_send_rate_ok(c)) { if (ocd_nl_reject_send_rate(c, s.idem) != 0) return -1; return FRAME_NEXT; }
    if (!ocd_nl_demo_ok(OCD_DL_MESSAGE, c->user_id)) {
        if (ocd_nl_demo_refuse(c, s.idem, OCD_IDEM_LEN, OCD_DL_MESSAGE) != 0) return -1;
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = s.channel_id;
    memcpy(j->idem, s.idem, OCD_IDEM_LEN);
    if (ocd_job_set_body(j, s.body.ptr, s.body.len) != 0) return -1;
    /* Attachments to link to this message (REQ-140). */
    uint16_t na = s.n_attach > OCW_MAX_ATTACH ? OCW_MAX_ATTACH : s.n_attach;
    for (uint16_t i = 0; i < na; i++) j->attach_ids[i] = s.attach_ids[i];
    j->n_attach = na;
    /* The forward source (REQ-057). Passed through unchecked on
     * purpose: the writer holds the row and does both the read-access
     * gate and the resolution, so nothing here can be talked into
     * quoting a channel the sender cannot read. */
    j->src_channel = s.src_channel;
    j->src_message = s.src_message;
    ocd_nl_submit_content(ep, conns, dbw, j, "send", c->conn_id);
    return FRAME_NEXT;
}

int ocd_nl_frame_edit(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_edit e;
    if (ocw_decode_edit(&p, &e) != OCW_OK) return -1;
    if (ocd_nl_pdm_refuses(c, e.channel_id)) { if (ocd_nl_pdm_forbid(c, NULL, 0) != 0) return -1; return FRAME_NEXT; }
    ocd_job *j = ocd_job_new(OCD_JOB_EDIT, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = e.channel_id;
    j->message_id = e.message_id;
    if (ocd_job_set_body(j, e.body.ptr, e.body.len) != 0) return -1;
    ocd_nl_submit_content(ep, conns, dbw, j, "edit", c->conn_id);
    return FRAME_NEXT;
}

int ocd_nl_frame_restore(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    /* A delete taken back (REQ-052); the writer checks who and when. */
    ocw_restore rs;
    if (ocw_decode_restore(&p, &rs) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_RESTORE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = rs.channel_id;
    j->message_id = rs.message_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_delete(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_delete d;
    if (ocw_decode_delete(&p, &d) != OCW_OK) return -1;
    if (ocd_nl_pdm_refuses(c, d.channel_id)) { if (ocd_nl_pdm_forbid(c, NULL, 0) != 0) return -1; return FRAME_NEXT; }
    ocd_job *j = ocd_job_new(OCD_JOB_DELETE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = d.channel_id;
    j->message_id = d.message_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_react(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_react rc;
    if (ocw_decode_react(&p, &rc) != OCW_OK) return -1;
    if (ocd_nl_pdm_refuses(c, rc.channel_id)) { if (ocd_nl_pdm_forbid(c, NULL, 0) != 0) return -1; return FRAME_NEXT; }
    if (!ocd_nl_win_ok(&c->react_rl, REACT_RATE_MAX, REACT_RATE_MS)) {
        if (ocd_nl_reject_rate(c, rc.message_id, "reaction rate exceeded") != 0) return -1;
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_REACT, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = rc.channel_id;
    j->message_id = rc.message_id;
    j->react_op = rc.op;
    j->emoji = malloc(rc.emoji.len + 1);
    if (!j->emoji) return -1;
    if (rc.emoji.len) memcpy(j->emoji, rc.emoji.ptr, rc.emoji.len);
    j->emoji[rc.emoji.len] = '\0';
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_post_poll(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    /* A poll (REQ-225): a message whose body is the question, posted
     * as SEND or, with a parent, SEND_REPLY is -- the same gates, the
     * same answer. The writer checks the options, where it stores
     * them. */
    ocw_post_poll pp;
    if (ocw_decode_post_poll(&p, &pp) != OCW_OK) return -1;
    if (ocd_nl_pdm_refuses(c, pp.channel_id)) { if (ocd_nl_pdm_forbid(c, pp.idem, OCD_IDEM_LEN) != 0) return -1; return FRAME_NEXT; }
    if (!ocd_nl_send_rate_ok(c)) { if (ocd_nl_reject_send_rate(c, pp.idem) != 0) return -1; return FRAME_NEXT; }
    if (!ocd_nl_demo_ok(OCD_DL_MESSAGE, c->user_id)) {
        if (ocd_nl_demo_refuse(c, pp.idem, OCD_IDEM_LEN, OCD_DL_MESSAGE) != 0) return -1;
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(pp.parent_id ? OCD_JOB_SEND_REPLY : OCD_JOB_SEND, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = pp.channel_id;
    j->parent_id = pp.parent_id;
    memcpy(j->idem, pp.idem, OCD_IDEM_LEN);
    if (ocd_job_set_body(j, pp.question.ptr, pp.question.len) != 0) { ocd_job_free(j); return -1; }
    j->poll_flags = pp.flags & (OCW_POLL_MULTI | OCW_POLL_ANONYMOUS);
    j->poll_close_at_ms = pp.close_at_ms;
    j->poll_opts = calloc(pp.n_options ? pp.n_options : 1, sizeof *j->poll_opts);
    if (!j->poll_opts) { ocd_job_free(j); return -1; }
    for (uint8_t i = 0; i < pp.n_options; i++) {
        char *t = malloc(pp.options[i].len + 1);
        if (!t) { ocd_job_free(j); return -1; }
        if (pp.options[i].len) memcpy(t, pp.options[i].ptr, pp.options[i].len);
        t[pp.options[i].len] = '\0';
        j->poll_opts[j->n_poll_opts++] = t;
    }
    if (!j->n_poll_opts) {
        /* No options at all: one empty one, so the job still reaches
         * the writer as a poll and is refused there, not posted as an
         * ordinary message. */
        if (!(j->poll_opts[0] = calloc(1, 1))) { ocd_job_free(j); return -1; }
        j->n_poll_opts = 1;
    }
    ocd_nl_submit_content(ep, conns, dbw, j, "send", c->conn_id);
    return FRAME_NEXT;
}

int ocd_nl_frame_vote(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    /* Votes share the reaction window: both are one tap on a message. */
    ocw_vote v;
    if (ocw_decode_vote(&p, &v) != OCW_OK) return -1;
    if (ocd_nl_pdm_refuses(c, v.channel_id)) { if (ocd_nl_pdm_forbid(c, NULL, 0) != 0) return -1; return FRAME_NEXT; }
    if (!ocd_nl_win_ok(&c->react_rl, REACT_RATE_MAX, REACT_RATE_MS)) {
        if (ocd_nl_reject_rate(c, v.message_id, "vote rate exceeded") != 0) return -1;
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_VOTE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = v.channel_id;
    j->message_id = v.message_id;
    memcpy(j->poll_picks, v.picks, v.count);
    j->n_poll_picks = v.count;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_todo_add(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    /* Working a to-do list: every rule is the writer's (process_todo). */
    ocd_job *j = NULL;
    if (hdr.msg_type == OCW_MSG_TODO_ADD) {
        ocw_todo_add ta;
        if (ocw_decode_todo_add(&p, &ta) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_TODO_ADD, c->conn_id))) return -1;
        j->channel_id = ta.channel_id; j->message_id = ta.message_id;
        j->todo_name = ocd_nl_slice_dup(ta.name); j->todo_desc = ocd_nl_slice_dup(ta.description);
        if (!j->todo_name || !j->todo_desc) { ocd_job_free(j); return -1; }
    } else if (hdr.msg_type == OCW_MSG_TODO_MARK) {
        ocw_todo_mark tm;
        if (ocw_decode_todo_mark(&p, &tm) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_TODO_MARK, c->conn_id))) return -1;
        j->channel_id = tm.channel_id; j->message_id = tm.message_id;
        j->todo_task = tm.task; j->todo_done = tm.done;
    } else {
        ocw_todo_rename tr;
        if (ocw_decode_todo_rename(&p, &tr) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_TODO_RENAME, c->conn_id))) return -1;
        j->channel_id = tr.channel_id; j->message_id = tr.message_id;
        j->todo_name = ocd_nl_slice_dup(tr.title);
        if (!j->todo_name) { ocd_job_free(j); return -1; }
    }
    j->user_id = c->user_id;
    /* A task's words are content; marking one done is not. */
    if (j->type == OCD_JOB_TODO_MARK) ocd_dbwriter_submit(dbw, j);
    else ocd_nl_submit_content(ep, conns, dbw, j, "edit", c->conn_id);
    return FRAME_NEXT;
}

int ocd_nl_frame_edit_poll(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_edit_poll e;
    if (ocw_decode_edit_poll(&p, &e) != OCW_OK) return -1;
    if (ocd_nl_pdm_refuses(c, e.channel_id)) { if (ocd_nl_pdm_forbid(c, NULL, 0) != 0) return -1; return FRAME_NEXT; }
    ocd_job *j = ocd_job_new(OCD_JOB_EDIT_POLL, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = e.channel_id;
    j->message_id = e.message_id;
    j->poll_flags = e.flags & (OCW_POLL_MULTI | OCW_POLL_ANONYMOUS);
    j->poll_close_at_ms = e.close_at_ms;
    if (e.n_options && !(j->poll_opts = calloc(e.n_options, sizeof *j->poll_opts))) { ocd_job_free(j); return -1; }
    for (uint8_t i = 0; i < e.n_options; i++) {
        char *t = malloc(e.options[i].len + 1);
        if (!t) { ocd_job_free(j); return -1; }
        if (e.options[i].len) memcpy(t, e.options[i].ptr, e.options[i].len);
        t[e.options[i].len] = '\0';
        j->poll_opts[j->n_poll_opts++] = t;
    }
    ocd_nl_submit_content(ep, conns, dbw, j, "edit", c->conn_id);
    return FRAME_NEXT;
}

int ocd_nl_frame_pin(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_pin pn;
    if (ocw_decode_pin(&p, &pn) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_PIN, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = pn.channel_id;
    j->message_id = pn.message_id;
    j->pin_op = pn.op;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_move_message(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_move_message mm;
    if (ocw_decode_move_message(&p, &mm) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_MOVE_MESSAGE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->message_id = mm.message_id;
    j->channel_id = mm.dest_channel_id; j->parent_id = mm.dest_parent_id;
    j->move_marker = mm.leave_marker ? 1 : 0;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_send_reply(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_send_reply sr = {0};
    if (ocw_decode_send_reply(&p, &sr) != OCW_OK) return -1;
    if (sr.body.len > OCW_MAX_BODY_SIZE) { if (reject_body_too_large(c, sr.idem) != 0) return -1; return FRAME_NEXT; }
    if (ocd_nl_pdm_refuses(c, sr.channel_id)) { if (ocd_nl_pdm_forbid(c, sr.idem, OCD_IDEM_LEN) != 0) return -1; return FRAME_NEXT; }
    if (!ocd_nl_send_rate_ok(c)) { if (ocd_nl_reject_send_rate(c, sr.idem) != 0) return -1; return FRAME_NEXT; }
    if (!ocd_nl_demo_ok(OCD_DL_MESSAGE, c->user_id)) {
        if (ocd_nl_demo_refuse(c, sr.idem, OCD_IDEM_LEN, OCD_DL_MESSAGE) != 0) return -1;
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_SEND_REPLY, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = sr.channel_id;
    j->parent_id = sr.parent_id;
    j->also_channel = sr.also_channel;     /* also to the channel (REQ-062) */
    memcpy(j->idem, sr.idem, OCD_IDEM_LEN);
    if (ocd_job_set_body(j, sr.body.ptr, sr.body.len) != 0) return -1;
    uint16_t na = sr.n_attach > OCW_MAX_ATTACH ? OCW_MAX_ATTACH : sr.n_attach;
    for (uint16_t i = 0; i < na; i++) j->attach_ids[i] = sr.attach_ids[i];
    j->n_attach = na;
    ocd_nl_submit_content(ep, conns, dbw, j, "send", c->conn_id);
    return FRAME_NEXT;
}

int ocd_nl_frame_client_ack(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_client_ack ca;
    if (ocw_decode_client_ack(&p, &ca) != OCW_OK) return -1;
    /* Record the delivery cursor (REQ-090); no reply. */
    ocd_job *j = ocd_job_new(OCD_JOB_CLIENT_ACK, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = ca.channel_id;
    j->message_id = ca.message_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_send_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* A send nobody asked for is one the scheduled sweep fired (ARCH-102):
     * ask for the next straight away, so a backlog drains at queue speed
     * instead of one per fifteen seconds. */
    if (r->conn_id == 0) ocd_nl_sched_more = 1;
    conn *sender = ocd_nl_find_by_id(conns, r->conn_id);
    if (sender) {
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_send_ack ack;
        memcpy(ack.idem, r->idem, OCD_IDEM_LEN);
        ack.channel_id = r->channel_id;
        ack.message_id = r->message_id;
        ack.server_time = r->server_time;
        ocw_encode_send_ack(&w, OCW_PROTOCOL_VERSION, &ack);
        ocd_nl_send_bytes(ep, conns, sender->fd, ocd_nl_enc, w.len);
        /* And, to the SENDER ONLY, anyone they named who is not in this
         * channel (REQ-287). After the ack, because the message was accepted
         * — this is a consequence, not a failure — and to nobody else,
         * because it is about their action rather than the conversation. */
        if (r->unres.count && !r->duplicate) {
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            if (ocw_encode_mention_unresolved(&w, OCW_PROTOCOL_VERSION, &r->unres) == OCW_OK)
                ocd_nl_send_bytes(ep, conns, sender->fd, ocd_nl_enc, w.len);
            /* More than the notice names (a group, REQ-308): how many in all. */
            if (r->unres_total > r->unres.count && ocd_nl_find_by_id(conns, r->conn_id)) {
                ocw_mention_unresolved_more um = { r->unres.channel_id, r->unres.message_id, r->unres_total };
                ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
                if (ocw_encode_mention_unresolved_more(&w, OCW_PROTOCOL_VERSION, &um) == OCW_OK)
                    ocd_nl_send_bytes(ep, conns, sender->fd, ocd_nl_enc, w.len);
            }
        }
    }
    if (!r->duplicate) {
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_slice body = { r->body, r->body_len };
        ocw_broadcast b = { r->message_id, r->channel_id, r->author_id, r->server_time, 0, body, 0, {{0}}, {0}, r->broadcast_stored, 0, 0, {0}, {0} };
        ocd_nl_broadcast_set_attach(&b, r->attach, r->n_attach);
        b.author_name = ocw_slice_str(r->author_name ? r->author_name : "");
        b.author_icon = ocw_slice_str(r->author_icon ? r->author_icon : "");   /* an app's own icon */
        b.via = ocw_slice_str(r->via ? r->via : "");   /* an AI client's post (AUTH.md §8.13) */
        ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &b);
        size_t blen = w.len;
        ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, blen);
        /* Its blocks, right behind it (APPS.md §7). */
        size_t bklen = r->blocks ? ocd_nl_encode_blocks(r->channel_id, r->message_id, r->blocks) : 0;
        if (bklen) ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, bklen);
        /* Offline mobile delivery (ARCH-85): hand the notify decision to the
         * push emitter — members minus author, level/DND-gated, off this
         * thread. Fire-and-forget; a no-op when push is unconfigured. */
        /* The forward reference, to the same members and right behind the
         * BROADCAST it describes (REQ-057). One entry at most here; the
         * array is shared with the replay so both read the same rows. */
        for (size_t i = 0; i < r->n_rfwd; i++) {
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            ocw_forward fw = { r->rfwd[i].message_id, r->rfwd[i].channel_id,
                              r->rfwd[i].src_channel, r->rfwd[i].src_message,
                              r->rfwd[i].src_author,
                              ocw_slice_str(r->rfwd[i].excerpt ? r->rfwd[i].excerpt : ""),
                              r->rfwd[i].n_attach,
                              ocw_slice_str(r->rfwd[i].attach_name ? r->rfwd[i].attach_name : ""),
                              r->rfwd[i].src_action };
            if (ocw_encode_forward(&w, OCW_PROTOCOL_VERSION, &fw) != OCW_OK) break;
            size_t flen = w.len;
            ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, flen);
        }
        ocd_nl_fanout_actions(ep, conns, r);   /* REQ-058 */
        ocd_nl_fanout_polls(ep, conns, r);     /* REQ-225 */
        ocd_nl_fanout_todos(ep, conns, r);     /* a "/todo" message's list */
        if (ocd_nl_demo_ok(OCD_DL_PUSH, 0)) ocd_push_notify(ocd_nl_cur_push(), r->channel_id, r->author_id, r->message_id, 0);
        /* Link previews (REQ-222): queue this body's URLs for fetching.
         * Off the hot path — the fetch completes as an UNFURL_STORED
         * result later, or never. */
        if (!r->ch_e2e) ocd_nl_unfurl_enqueue(r->body, r->body_len, r->channel_id, r->message_id);
    }
    ocd_nl_stt_posted(ep, conns, r);
}

void ocd_nl_result_send_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    if (ocd_nl_stt_post_failed(ep, conns, c, r)) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice ctx = { r->idem, OCD_IDEM_LEN };
    ocw_error e = { r->err_code, 0, ctx, ocw_slice_str("send rejected") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_edit_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Fan the edit out to every connected member (including the editor, whose
     * frame doubles as the confirmation) — same shape as a BROADCAST. */
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice body = { r->body, r->body_len };
    ocw_msg_edited m = { r->message_id, r->channel_id, r->author_id, r->server_time, body };
    ocw_encode_msg_edited(&w, OCW_PROTOCOL_VERSION, &m);
    size_t blen = w.len;
    ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, blen);
    if (r->blocks_set) {                                 /* its blocks replaced, or taken away */
        size_t bklen = ocd_nl_encode_blocks(r->channel_id, r->message_id, r->blocks);
        if (bklen) ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, bklen);
    }
    /* Whether the new body is an action, always -- an edit can unmake one
     * (REQ-058). */
    ocd_nl_fanout_actions(ep, conns, r);
    /* The writer dropped the old body's unfurls; re-fetch for the new one
     * (REQ-222). The store step re-validates presence, so a URL the edit
     * removed cannot come back. */
    if (!r->ch_e2e) ocd_nl_unfurl_enqueue(r->body, r->body_len, r->channel_id, r->message_id);
}

void ocd_nl_result_delete_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_msg_deleted m = { r->message_id, r->channel_id, r->author_id, r->user_id, r->server_time };
    ocw_encode_msg_deleted(&w, OCW_PROTOCOL_VERSION, &m);
    size_t blen = w.len;
    ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, blen);
    ocd_nl_fanout_thread_meta(ep, conns, r);   /* a reply's: its thread's repliers (REQ-060) */
}

void ocd_nl_result_restore_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Back for every member: the message whole, replacing its tombstone. */
    ocw_slice body = { r->body, r->body_len };
    ocw_broadcast b = { r->message_id, r->channel_id, r->author_id, r->server_time, 0, body, 0, {{0}}, {0}, r->broadcast_stored, 0, 0, {0}, {0} };
    ocd_nl_broadcast_set_attach(&b, r->attach, r->n_attach);
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_msg_restored(&w, OCW_PROTOCOL_VERSION, &b) == OCW_OK) {
        ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, w.len);
        ocd_nl_fanout_actions(ep, conns, r);   /* the action came back with its body (REQ-058) */
        ocd_nl_fanout_todos(ep, conns, r);     /* and a list with its message */
    }
}

void ocd_nl_result_message_moved(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* To the readers of both channels, each once: the source's drop it, the
     * destination's read it back as they read any message (REQ-053). */
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_message_moved m = { r->message_id, r->channel_id, r->move_to, r->parent_id, r->reply_count };
    if (ocw_encode_message_moved(&w, OCW_PROTOCOL_VERSION, &m) != OCW_OK) return;
    size_t blen = w.len;
    ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, blen);
    size_t k = 0;
    for (size_t i = 0; i < r->n_dest_members; i++) {
        int seen = 0;
        for (size_t s = 0; s < r->n_members && !seen; s++) seen = r->members[s] == r->dest_members[i];
        if (!seen) r->dest_members[k++] = r->dest_members[i];
    }
    ocd_nl_fanout_members(ep, conns, r->dest_members, k, 0, ocd_nl_enc, blen);
}

void ocd_nl_result_move_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    uint8_t ctx[8];
    for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->message_id >> (56 - 8 * i));
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice cs = { ctx, sizeof ctx };
    ocw_error e = { r->err_code, 0, cs, ocw_slice_str("move rejected") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_edit_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Non-fatal: report to the requester with the offending message_id in
     * `context` (8 bytes, big-endian) so the client can correlate. */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    uint8_t ctx[8];
    for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->message_id >> (56 - 8 * i));
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice cs = { ctx, sizeof ctx };
    /* Which one was refused, as the other refusals say theirs. */
    ocw_error e = { r->err_code, 0, cs, ocw_slice_str(r->type == OCD_RES_DELETE_ERR ? "delete rejected" : "edit rejected") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_reaction_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Fan the reaction change out to every connected member (REQ-070/071). */
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_reaction_updated m = { r->message_id, r->channel_id, r->user_id,
                              ocw_slice_str(r->emoji ? r->emoji : ""),
                              r->react_op, r->react_count };
    ocw_encode_reaction_updated(&w, OCW_PROTOCOL_VERSION, &m);
    size_t len = w.len;
    if (!r->n_react_adj) {
        ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, len);
        return;
    }
    /* Someone here has muted a reactor (SET_USER_MUTE): they are sent the count
     * without that person's reactions, everyone else the count as it is. */
    uint64_t *rest = malloc((r->n_members ? r->n_members : 1) * sizeof *rest);
    size_t nrest = 0;
    for (size_t i = 0; rest && i < r->n_members; i++) {
        int adj = 0;
        for (size_t k = 0; k < r->n_react_adj; k++)
            if (r->react_adj_user[k] == r->members[i]) { adj = 1; break; }
        if (!adj) rest[nrest++] = r->members[i];
    }
    ocd_nl_fanout_members(ep, conns, rest ? rest : r->members, rest ? nrest : r->n_members, 0, ocd_nl_enc, len);
    free(rest);
    for (size_t k = 0; k < r->n_react_adj; k++) {
        int member = 0;
        for (size_t i = 0; i < r->n_members; i++) if (r->members[i] == r->react_adj_user[k]) { member = 1; break; }
        if (!member) continue;
        ocw_reaction_updated mk = m;
        mk.count = r->react_count > r->react_adj_minus[k] ? r->react_count - r->react_adj_minus[k] : 0;
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_encode_reaction_updated(&w, OCW_PROTOCOL_VERSION, &mk);
        for (conn *c = ocd_nl_user_head(r->react_adj_user[k]), *next; c; c = next) {
            next = c->u_next;
            if (ocd_nl_fan_only && !ocd_nl_pdm_conn_bound(ocd_nl_fan_only, c->conn_id)) continue;
            ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
        }
    }
}

void ocd_nl_result_reaction_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    uint8_t ctx[8];
    for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->message_id >> (56 - 8 * i));
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice cs = { ctx, sizeof ctx };
    ocw_error e = { r->err_code, 0, cs, ocw_slice_str("reaction rejected") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_poll(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* A vote (REQ-225): the tally to everyone in the conversation, and to
     * the voter's own connections their selection too, so each of their
     * devices shows what they picked. Nothing else: a vote notifies no
     * one, as a reaction does not. */
    if (!r->n_rpoll) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (!ocd_nl_encode_poll_entry(&w, &r->rpoll[0], 0)) return;
    ocd_nl_fanout_members(ep, conns, r->members, r->n_members, r->user_id, ocd_nl_enc, w.len);
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (!ocd_nl_encode_poll_entry(&w, &r->rpoll[0], 1)) return;
    ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, w.len);
}

void ocd_nl_result_todo_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    uint8_t ctx[8];
    for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->message_id >> (56 - 8 * i));
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice cs = { ctx, sizeof ctx };
    ocw_error e = { r->err_code, 0, cs, ocw_slice_str("to-do change refused") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_poll_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    uint8_t ctx[8];
    for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->message_id >> (56 - 8 * i));
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice cs = { ctx, sizeof ctx };
    ocw_error e = { r->err_code, 0, cs, ocw_slice_str(ocw_error_text(r->err_code)) };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_pin_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* A pin is channel state, so every connected member learns of it —
     * the same fan-out shape as a reaction (REQ-230). */
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_pin_updated m = { r->message_id, r->channel_id, r->user_id,
                         r->pin_op, r->pinned_at };
    ocw_encode_pin_updated(&w, OCW_PROTOCOL_VERSION, &m);
    size_t len = w.len;
    ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, len);
}

void ocd_nl_result_pin_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    uint8_t ctx[8];
    for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->message_id >> (56 - 8 * i));
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice cs = { ctx, sizeof ctx };
    ocw_error e = { r->err_code, 0, cs, ocw_slice_str("pin rejected") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_notice(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* The workspace's notice, to the conversation's connected members as
     * any message is. It notifies nobody and counts as unread for nobody:
     * the clients know its sender (USER_LIST `flags`). */
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice body = { r->body, r->body_len };
    ocw_broadcast b = { r->message_id, r->channel_id, r->author_id, r->server_time, OCW_MSG_KIND_MESSAGE,
                       body, 0, {{0}}, {0}, r->broadcast_stored, 0, 0, {0}, {0} };
    b.author_name = ocw_slice_str(r->author_name ? r->author_name : "");   /* a feed's title (REQ-403) */
    ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &b);
    size_t blen = w.len;
    ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, blen);
    ocd_nl_fanout_actions(ep, conns, r);
}

void ocd_nl_result_unfurl_stored(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Fan the stored preview to every connected member (REQ-222). The same
     * shape as an edit fan-out; there is no requester to ack — the job was
     * the unfurl worker's. */
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_unfurl uf = { r->message_id, r->channel_id,
                     ocw_slice_str(r->unf_url ? r->unf_url : ""),
                     ocw_slice_str(r->unf_title ? r->unf_title : ""),
                     ocw_slice_str(r->unf_descr ? r->unf_descr : "") };
    ocw_encode_unfurl(&w, OCW_PROTOCOL_VERSION, &uf);
    size_t blen = w.len;
    ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, blen);
}

int ocd_nl_frame_typing(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_typing t;
    if (ocw_decode_typing(&p, &t) != OCW_OK) return -1;
    if (ocd_nl_pdm_refuses(c, t.channel_id)) return FRAME_NEXT;
    if (!ocd_nl_win_ok(&c->typing_rl, TYPING_RATE_MAX, TYPING_RATE_MS)) return FRAME_NEXT;
    ocd_job *j = ocd_job_new(OCD_JOB_TYPING, c->conn_id);   /* read job -> members */
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = t.channel_id;
    /* The thread being replied in, relayed as it came (REQ-121): it
     * reaches only the channel's members, and a client shows it only in
     * that thread's pane, so a wrong one shows nowhere. */
    j->parent_id = t.thread_root;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_typing(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Relay to every connected member except the typer (REQ-121). Members is
     * empty if the typer couldn't read the channel, so nothing leaks. */
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_typing_update tu = { r->channel_id, r->author_id, r->parent_id };
    ocw_encode_typing_update(&w, OCW_PROTOCOL_VERSION, &tu);
    size_t len = w.len;
    ocd_nl_fanout_members(ep, conns, r->members, r->n_members, r->author_id, ocd_nl_enc, len);
}
