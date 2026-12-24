/* The event loop (netloop.h): reading -- history and backfill, threads,
 * search, jumping to a date, read marks and receipts, saved items, activity,
 * pins and reactions. */

#include "ocd/netloop.priv.h"

int ocd_nl_frame_mark_all_read(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr; (void)p;
    /* No body to decode; the frame's presence is the message. */
    ocd_job *j = ocd_job_new(OCD_JOB_MARK_ALL_READ, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_list_reactions(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_list_reactions lr;
    if (ocw_decode_list_reactions(&p, &lr) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_REACTIONS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = lr.channel_id;
    j->message_id = lr.message_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_list_poll_voters(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_list_poll_voters lv;
    if (ocw_decode_list_poll_voters(&p, &lv) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_POLL_VOTERS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = lv.channel_id;
    j->message_id = lv.message_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_list_pins(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_list_pins lp;
    if (ocw_decode_list_pins(&p, &lp) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_PINS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = lp.channel_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_save_item(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_save_item si;
    if (ocw_decode_save_item(&p, &si) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SAVE_ITEM, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->message_id = si.message_id; j->save_op = si.op;
    j->remind_at_ms = si.op == OCW_SAVE_ADD ? si.remind_at_ms : 0;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

/* SET_TODO (REQ-231): one of the asker's own to-dos. */
int ocd_nl_frame_set_todo(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_todo st;
    if (ocw_decode_set_todo(&p, &st) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_TODO, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->todo_op = st.op; j->todo_id = st.id;
    j->todo_due_ms = st.due_ms; j->remind_at_ms = st.remind_at_ms;
    if (st.text.len) {
        j->body = malloc(st.text.len);
        if (!j->body) { ocd_job_free(j); return -1; }
        memcpy(j->body, st.text.ptr, st.text.len);
        j->body_len = st.text.len;
    }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

static size_t todo_encode(const ocd_todo_row *t) {
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_todo_item ti = { t->id, ocw_slice_str(t->text ? t->text : ""), t->due_ms, t->remind_at_ms, t->done_at_ms,
                         t->created_at_ms, t->deleted };
    return ocw_encode_todo_item(&w, OCW_PROTOCOL_VERSION, &ti) == OCW_OK ? w.len : 0;
}

/* One to-do changed: to every connection of its owner. */
void ocd_nl_result_todo_item(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    size_t len = todo_encode(&r->todo_item);
    if (!len) return;
    for (conn *t = ocd_nl_user_head(r->user_id), *next; t; t = next) {
        next = t->u_next;
        ocd_nl_send_bytes(ep, conns, t->fd, ocd_nl_enc, len);
    }
}

int ocd_nl_frame_list_saved(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr; (void)p;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_SAVED, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_list_activity(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_ACTIVITY, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    { uint8_t f = OCW_ACTF_INVOLVED; ocw_decode_list_activity(&p, &f); j->act_filter = f; }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_list_thread(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_list_thread lt;
    if (ocw_decode_list_thread(&p, &lt) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_THREAD, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = lt.channel_id;
    j->parent_id = lt.parent_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_search(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_search sq;
    if (ocw_decode_search(&p, &sq) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SEARCH, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->search_limit = sq.limit;
    if (ocd_job_set_body(j, sq.query.ptr, sq.query.len) != 0) return -1;
    /* 39: the cursor and the filters. */
    j->message_id = sq.before_id;
    j->sq_from   = sq.from_name.len  ? strndup((const char *)sq.from_name.ptr, sq.from_name.len)   : NULL;
    j->sq_in     = sq.in_channel.len ? strndup((const char *)sq.in_channel.ptr, sq.in_channel.len) : NULL;
    j->sq_channel = sq.channel_id;                  /* 53 */
    j->sq_has    = sq.has_mask;
    j->sq_after  = sq.after_ms;
    j->sq_before = sq.before_ms;
    j->search_sort = sq.sort;                       /* 28 */
    j->search_cursor_rank = sq.cursor_rank;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_history_around(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_history_around ha;
    if (ocw_decode_history_around(&p, &ha) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_HISTORY, c->conn_id);
    if (!j) return -1;
    j->user_id      = c->user_id;
    j->channel_id   = ha.channel_id;
    j->message_id   = ha.message_id;
    j->search_limit = ha.limit;
    j->hist_around  = 1;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_find_at_time(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_find_at_time fa;
    if (ocw_decode_find_at_time(&p, &fa) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_FIND_AT_TIME, c->conn_id);
    if (!j) return -1;
    j->user_id    = c->user_id;
    j->channel_id = fa.channel_id;
    j->parent_id  = fa.parent_id;
    j->find_at_ms = fa.at_ms;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_history_request(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_history_request hr;
    if (ocw_decode_history_request(&p, &hr) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_HISTORY, c->conn_id);
    if (!j) return -1;
    j->user_id      = c->user_id;
    j->channel_id   = hr.channel_id;
    j->message_id   = hr.before_message_id;
    j->search_limit = hr.limit;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_backfill_request(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_cursor cursors[OCW_BACKFILL_CURSORS_MAX];
    uint16_t count = 0;
    if (ocw_decode_backfill_request(&p, cursors, OCW_BACKFILL_CURSORS_MAX, &count) != OCW_OK) return -1;
    if (count > OCW_BACKFILL_CURSORS_MAX) count = OCW_BACKFILL_CURSORS_MAX; /* wire count may exceed our capacity */
    ocd_job *j = ocd_job_new(OCD_JOB_BACKFILL, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    if (count > 0) {
        j->cursors = malloc((size_t)count * sizeof *j->cursors);
        if (j->cursors) {
            for (uint16_t i = 0; i < count; i++) {
                j->cursors[i].channel_id = cursors[i].channel_id;
                j->cursors[i].after_message_id = cursors[i].after_message_id;
            }
            j->n_cursors = count;
        }
    }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_set_read_cursor(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_set_read_cursor sc;
    if (ocw_decode_set_read_cursor(&p, &sc) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_SET_READ_CURSOR, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->channel_id = sc.channel_id;
    j->message_id = sc.message_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_list_threads(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_list_threads lt;
    if (ocw_decode_list_threads(&p, &lt) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_THREADS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->thread_filter = lt.filter;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_mark_thread_read(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_mark_thread_read mr;
    if (ocw_decode_mark_thread_read(&p, &mr) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_MARK_THREAD_READ, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->parent_id = mr.root_id; j->message_id = mr.up_to;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_read_receipts(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_read_receipts rr;
    if (ocw_decode_read_receipts(&p, &rr) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_READ_RECEIPTS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->receipts_op = rr.share;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_reactions(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    size_t n = r->n_rlist > REACTION_LIST_MAX ? REACTION_LIST_MAX : r->n_rlist;
    ocw_reaction_entry *ents = n ? malloc(n * sizeof *ents) : NULL;
    if (n && !ents) n = 0;
    for (size_t i = 0; i < n; i++) {
        ents[i].emoji = ocw_slice_str(r->rlist[i].emoji ? r->rlist[i].emoji : "");
        ents[i].user_id = r->rlist[i].user_id;
    }
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_reactions rr = { r->message_id, (uint16_t)n, ents };
    ocw_encode_reactions(&w, OCW_PROTOCOL_VERSION, &rr);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    free(ents);
}

void ocd_nl_result_poll_voters(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    size_t n = r->n_pvoters > POLL_VOTERS_MAX ? POLL_VOTERS_MAX : r->n_pvoters;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_poll_voters(&w, OCW_PROTOCOL_VERSION, r->message_id, r->pvoters, (uint16_t)n) == OCW_OK)
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_pins(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Stream each pinned message, then the terminator — the LIST_THREAD
     * shape, chosen because each body needs its own frame. */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    for (size_t i = 0; i < r->n_plist && conns[c->fd]; i++) {
        const ocd_pin_row *pr = &r->plist[i];
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_pinned_msg pm = { pr->message_id, r->channel_id, pr->author_id,
                             pr->created_at_ms, pr->pinned_by, pr->pinned_at,
                             ocw_slice_str(pr->body ? pr->body : ""),
                             ocw_slice_str(pr->attach_name ? pr->attach_name : ""), pr->action };
        ocw_encode_pinned_msg(&w, OCW_PROTOCOL_VERSION, &pm);
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    }
    if (!conns[c->fd]) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_pins term = { r->channel_id, (uint32_t)r->n_plist };
    ocw_encode_pins(&w, OCW_PROTOCOL_VERSION, &term);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_saved_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Private: to the actor's own connections and nobody else's, so a
     * reminder set on one device shows on the others (REQ-283). */
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_saved_updated su = { r->message_id, r->save_op, r->saved_at, r->remind_at, r->saved_done_at };
    ocw_encode_saved_updated(&w, OCW_PROTOCOL_VERSION, &su);
    size_t len = w.len;
    if (!r->user_id) {
        conn *c = ocd_nl_find_by_id(conns, r->conn_id);
        if (c) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, len);
        return;
    }
    for (conn *t = ocd_nl_user_head(r->user_id), *next; t; t = next) {
        next = t->u_next;
        ocd_nl_send_bytes(ep, conns, t->fd, ocd_nl_enc, len);
    }
}

void ocd_nl_result_saved_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    for (size_t i = 0; i < r->n_slist && conns[c->fd]; i++) {
        const ocd_saved_row *sr = &r->slist[i];
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_saved_msg sm = { sr->message_id, sr->channel_id, sr->author_id,
                            sr->created_at, sr->saved_at,
                            ocw_slice_str(sr->body ? sr->body : ""),
                            ocw_slice_str(sr->attach_name ? sr->attach_name : ""), sr->action,
                            sr->remind_at, sr->done_at };
        ocw_encode_saved_msg(&w, OCW_PROTOCOL_VERSION, &sm);
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    }
    if (!conns[c->fd]) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_saved term = { (uint32_t)r->n_slist };
    ocw_encode_saved(&w, OCW_PROTOCOL_VERSION, &term);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    /* And the to-dos, which the list shows with them (REQ-231). */
    for (size_t i = 0; i < r->n_todos && conns[c->fd]; i++) {
        size_t len = todo_encode(&r->todos[i]);
        if (len) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, len);
    }
    if (!conns[c->fd]) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_todos(&w, OCW_PROTOCOL_VERSION, (uint32_t)r->n_todos) == OCW_OK)
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_activity(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    for (size_t i = 0; i < r->n_alist && conns[c->fd]; i++) {
        const ocd_activity_row *ar = &r->alist[i];
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_activity_entry ae = { ar->kind, ar->message_id, ar->channel_id,
                                 ar->actor_id, ar->at,
                                 ocw_slice_str(ar->text ? ar->text : ""), ar->action };
        ocw_encode_activity_entry(&w, OCW_PROTOCOL_VERSION, &ae);
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    }
    if (!conns[c->fd]) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_activity term = { (uint32_t)r->n_alist, r->activity_seen };
    ocw_encode_activity(&w, OCW_PROTOCOL_VERSION, &term);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_found_at_time(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_found_at_time f = { r->channel_id, r->parent_id, r->message_id, r->server_time, r->found_exact };
    if (ocw_encode_found_at_time(&w, OCW_PROTOCOL_VERSION, &f) == OCW_OK)
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_thread(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    if (r->err_code) {
        uint8_t ctx[8];
        for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->parent_id >> (56 - 8 * i));
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_slice cs = { ctx, sizeof ctx };
        ocw_error e = { r->err_code, 0, cs, ocw_slice_str("thread unavailable") };
        ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
        return;
    }
    /* Stream each reply as a self-framed THREAD_REPLY (a 64KB body is fine),
     * then close with the THREAD terminator (like BACKFILL_DONE). */
    int fd = c->fd;
    /* One recipient — the caller — so participation is asked once. It is
     * the TRUE answer: a replay reports who is in the thread just as the
     * live fan-out does, and the client suppresses its own toasts for
     * history it asked for. Reporting 0 here to stop the toasts would make
     * the byte mean something different depending on the path, which is
     * how the two copies of the rule drifted the first time. */
    int in_thread = r->list_participant;
    for (size_t i = 0; i < r->n_thread && conns[fd]; i++) {
        ocd_replay_msg *m = &r->thread[i];
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_slice body = { m->body, m->body_len };
        ocw_thread_reply tr = { .message_id  = m->message_id,
                               .channel_id  = m->channel_id,
                               .parent_id   = r->parent_id,
                               .author_id   = m->author_id,
                               .server_time = m->server_time,
                               .reply_count = (uint32_t)r->n_thread,
                               .participant = (uint8_t)(in_thread != 0),
                               .body        = body,
                               .broadcast_stored = m->broadcast_stored,   /* REQ-221 */
                               .via = ocw_slice_str(m->via ? m->via : ""),
                               .kind = m->kind, .call_id = m->call_id,      /* a call's card (REQ-304) */
                               .author_name = ocw_slice_str(m->author_name ? m->author_name : ""),
                               .author_icon = ocw_slice_str(m->author_icon ? m->author_icon : "") };
        tr.n_attach = ocd_nl_fill_attach_entries(tr.attach, m->attach, m->n_attach);
        ocw_encode_thread_reply(&w, OCW_PROTOCOL_VERSION, &tr);
        ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
        size_t bklen = m->blocks ? ocd_nl_encode_blocks(m->channel_id, m->message_id, m->blocks) : 0;
        if (bklen && conns[fd]) ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, bklen);
    }
    /* The replies' actions, before the terminator, so a client has them by
     * the time it is told the thread is complete (REQ-058). */
    for (size_t i = 0; i < r->n_ract && conns[fd]; i++) {
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocd_nl_encode_action_entry(&w, &r->ract[i])) ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
    }
    /* And their polls, with the asker's own selection (REQ-225). */
    for (size_t i = 0; i < r->n_rpoll && conns[fd]; i++) {
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocd_nl_encode_poll_entry(&w, &r->rpoll[i], 1)) ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
    }
    /* And their to-do lists. */
    for (size_t i = 0; i < r->n_rtodo && conns[fd]; i++) {
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocd_nl_encode_todo_entry(&w, &r->rtodo[i])) ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
    }
    if (!conns[fd]) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_thread th = { r->parent_id, (uint32_t)r->n_thread, r->truncated };
    ocw_encode_thread(&w, OCW_PROTOCOL_VERSION, &th);
    ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_search(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    size_t n = r->n_search;   /* already bounded by SEARCH_MAX */
    ocw_search_result_entry *ents = n ? malloc(n * sizeof *ents) : NULL;
    if (n && !ents) n = 0;
    for (size_t i = 0; i < n; i++) {
        ents[i].message_id = r->search[i].message_id;
        ents[i].channel_id = r->search[i].channel_id;
        ents[i].author_id = r->search[i].author_id;
        ents[i].server_time = r->search[i].server_time;
        ents[i].snippet.ptr = r->search[i].body;
        ents[i].snippet.len = r->search[i].body_len;
        ents[i].action = r->search[i].action;   /* REQ-058 */
        ents[i].rank = r->search[i].rank;
        ents[i].call_id = r->search[i].call_line ? r->search[i].call_id : 0;   /* a transcript's line */
        ents[i].line_id = r->search[i].call_line;
    }
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    /* A result that is a to-do list carries its state, ahead of the
     * results, so a client has it by the time it shows them. */
    for (size_t i = 0; i < r->n_rtodo && conns[c->fd]; i++) {
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (ocd_nl_encode_todo_entry(&w, &r->rtodo[i])) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    }
    if (!conns[c->fd]) { free(ents); return; }
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_search_results sr = { (uint16_t)n, ents, r->truncated };
    ocw_encode_search_results(&w, OCW_PROTOCOL_VERSION, &sr);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    free(ents);
}

void ocd_nl_result_thread_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    for (size_t i = 0; i < r->n_threads && conns[c->fd]; i++) {
        const ocd_thread_row *t = &r->threads[i];
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_thread_summary ts = { t->root_id, t->channel_id, t->root_author,
                                 t->root_at, t->last_reply_at, t->reply_count,
                                 t->unread, t->following,
                                 ocw_slice_str(t->preview ? t->preview : ""), t->action };
        ocw_encode_thread_summary(&w, OCW_PROTOCOL_VERSION, &ts);
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    }
    if (!conns[c->fd]) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_threads term = { (uint32_t)r->n_threads };
    ocw_encode_threads(&w, OCW_PROTOCOL_VERSION, &term);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_thread_one(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* The one row that changed, to every one of the user's connections: a
     * follow or a read mark is a fact about them, not about this device. */
    if (!r->n_threads) return;
    const ocd_thread_row *t = &r->threads[0];
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_thread_summary ts = { t->root_id, t->channel_id, t->root_author,
                             t->root_at, t->last_reply_at, t->reply_count,
                             t->unread, t->following,
                             ocw_slice_str(t->preview ? t->preview : ""), t->action };
    ocw_encode_thread_summary(&w, OCW_PROTOCOL_VERSION, &ts);
    size_t len = w.len;
    ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, len);
}

void ocd_nl_result_read_cursor(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Seen-by (REQ-090): tell the channel's other members that this member
     * advanced their read cursor, and backfill the acker with the others'
     * current cursors so opening a channel shows who has already read it. */
    ocw_read_cursor rc = { r->channel_id, r->user_id, r->message_id };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_read_cursor(&w, OCW_PROTOCOL_VERSION, &rc);
    size_t len = w.len;
    /* Only when receipts are on and this reader shares (REQ-090); the
     * others' positions are already filtered to those who share. */
    if (r->rc_share) ocd_nl_fanout_members(ep, conns, r->members, r->n_members, r->user_id, ocd_nl_enc, len);
    /* And to the reader's own other devices, whatever they share: it is their
     * own reading. Left out, a conversation read on the phone stayed unread on
     * the desktop, and its notification was never withdrawn. */
    ocd_nl_send_to_user(ep, conns, r->user_id, r->conn_id, ocd_nl_enc, len);
    conn *ac = ocd_nl_find_by_id(conns, r->conn_id);
    if (ac) {
        for (size_t i = 0; i < r->n_rcur; i++) {
            ocw_read_cursor rb = { r->channel_id, r->rcur[i].user_id, r->rcur[i].message_id };
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            ocw_encode_read_cursor(&w, OCW_PROTOCOL_VERSION, &rb);
            ocd_nl_send_bytes(ep, conns, ac->fd, ocd_nl_enc, w.len);
        }
    }
}

void ocd_nl_result_read_receipts(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* My choice to share read receipts: to the device that asked, or, set,
     * to every device of mine so each shows it. */
    ocw_read_receipts rr = { r->rc_share };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_read_receipts(&w, OCW_PROTOCOL_VERSION, &rr);
    if (r->rc_asked) {
        conn *ac = ocd_nl_find_by_id(conns, r->conn_id);
        if (ac) ocd_nl_send_bytes(ep, conns, ac->fd, ocd_nl_enc, w.len);
    } else {
        ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, w.len);
    }
}

void ocd_nl_result_own_read_cursor(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* Mark unread (REQ-235): every device of the reader, the one that asked
     * included, learns its new position. */
    ocw_read_cursor rc = { r->channel_id, r->user_id, r->message_id };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_read_cursor(&w, OCW_PROTOCOL_VERSION, &rc);
    ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, w.len);
}

/* Encode the head result's next frame into ocd_nl_enc: its length, or 0 when the
 * result has no frames left. */
static size_t backfill_next(conn *c) {
    ocd_dbres *r = c->bf[0];
    ocw_wbuf w;
    for (;;) {
        size_t i = c->bf_i;
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        switch (c->bf_phase) {
        case BF_MSG: {
            if (i >= r->n_replay) { c->bf_phase = BF_EDITED; c->bf_i = 0; continue; }
            ocd_replay_msg *m = &r->replay[i];
            ocw_slice body = { m->body, m->body_len };
            ocw_broadcast b = { m->message_id, m->channel_id, m->author_id, m->server_time, m->kind, body, 0, {{0}}, {0}, m->broadcast_stored, 0, 0, {0}, {0} };
            ocd_nl_broadcast_set_attach(&b, m->attach, m->n_attach);
            b.author_name = ocw_slice_str(m->author_name ? m->author_name : "");
            b.author_icon = ocw_slice_str(m->author_icon ? m->author_icon : "");   /* an app's own icon */
            b.parent_id = m->parent_id;   /* a reply also in the channel, with its thread (REQ-062) */
            b.call_id = m->call_id;       /* a call message's call (CALLS.md §1) */
            b.via = ocw_slice_str(m->via ? m->via : "");   /* the AI client it came through */
            ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &b);
            c->bf_phase = BF_BLOCKS;
            return w.len;
        }
        case BF_BLOCKS: {   /* its Block Kit, right behind it (APPS.md §7) */
            ocd_replay_msg *m = &r->replay[i];
            c->bf_phase = BF_META;
            if (!m->blocks) continue;
            ocw_message_blocks mb = { m->channel_id, m->message_id, ocw_slice_str(m->blocks) };
            if (ocw_encode_message_blocks(&w, OCW_PROTOCOL_VERSION, &mb) != OCW_OK) continue;
            return w.len;
        }
        case BF_META: {
            ocd_replay_msg *m = &r->replay[i];
            c->bf_phase = BF_MSG; c->bf_i = i + 1;
            if (m->reply_count <= 0) continue;
            ocw_thread_meta tm = { .message_id = m->message_id, .reply_count = m->reply_count,
                                   .last_reply_at = m->last_reply_at, .n_repliers = m->n_repliers };
            memcpy(tm.repliers, m->repliers, sizeof tm.repliers);
            ocw_encode_thread_meta(&w, OCW_PROTOCOL_VERSION, &tm);
            return w.len;
        }
        case BF_EDITED: {   /* "(edited)" across a reload (REQ-051) */
            if (i >= r->n_replay) { c->bf_phase = BF_PIN; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            const ocd_replay_msg *m = &r->replay[i];
            if (!m->edited_at) continue;
            ocw_msg_edited me = { m->message_id, m->channel_id, m->author_id, m->edited_at,
                                  { m->body, m->body_len } };
            ocw_encode_msg_edited(&w, OCW_PROTOCOL_VERSION, &me);
            return w.len;
        }
        case BF_PIN: {
            if (i >= r->n_replay) { c->bf_phase = BF_SAVED; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            if (!r->replay[i].pinned_by && !r->replay[i].pinned_at) continue;
            ocw_pin_updated pu = { r->replay[i].message_id, r->replay[i].channel_id,
                                  r->replay[i].pinned_by, OCW_PIN_ADD,
                                  r->replay[i].pinned_at };
            ocw_encode_pin_updated(&w, OCW_PROTOCOL_VERSION, &pu);
            return w.len;
        }
        case BF_SAVED: {
            /* Private (REQ-231): only down this connection, keyed to the requester. */
            if (i >= r->n_replay) { c->bf_phase = BF_COLLAPSED; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            if (!r->replay[i].saved) continue;
            ocw_saved_updated su = { r->replay[i].message_id, OCW_SAVE_ADD,
                                    r->replay[i].saved_at, r->replay[i].remind_at, r->replay[i].saved_done_at };
            ocw_encode_saved_updated(&w, OCW_PROTOCOL_VERSION, &su);
            return w.len;
        }
        case BF_COLLAPSED: {
            /* As private as saved (migration 0070): this connection only. */
            if (i >= r->n_replay) { c->bf_phase = BF_REACT; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            if (!r->replay[i].collapsed) continue;
            ocw_set_collapsed sc = { r->replay[i].message_id, 1 };
            ocw_encode_collapsed_updated(&w, OCW_PROTOCOL_VERSION, &sc);
            return w.len;
        }
        case BF_REACT: {
            /* op=ADD with the aggregate count reconstructs the chip; user_id is
             * the requester when they reacted, which marks the chip as theirs. */
            if (i >= r->n_rreact) { c->bf_phase = BF_UNFURL; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            ocw_reaction_updated ru = { r->rreact[i].message_id, r->rreact[i].channel_id,
                                       r->rreact[i].user_id,
                                       ocw_slice_str(r->rreact[i].emoji ? r->rreact[i].emoji : ""),
                                       OCW_REACT_ADD, r->rreact[i].count };
            ocw_encode_reaction_updated(&w, OCW_PROTOCOL_VERSION, &ru);
            return w.len;
        }
        case BF_UNFURL: {
            if (i >= r->n_runfurl) { c->bf_phase = BF_FWD; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            ocw_unfurl uf = { r->runfurl[i].message_id, r->runfurl[i].channel_id,
                             ocw_slice_str(r->runfurl[i].url ? r->runfurl[i].url : ""),
                             ocw_slice_str(r->runfurl[i].title ? r->runfurl[i].title : ""),
                             ocw_slice_str(r->runfurl[i].descr ? r->runfurl[i].descr : "") };
            ocw_encode_unfurl(&w, OCW_PROTOCOL_VERSION, &uf);
            return w.len;
        }
        case BF_FWD: {
            if (i >= r->n_rfwd) { c->bf_phase = BF_ACT; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            ocw_forward fw = { r->rfwd[i].message_id, r->rfwd[i].channel_id,
                              r->rfwd[i].src_channel, r->rfwd[i].src_message,
                              r->rfwd[i].src_author,
                              ocw_slice_str(r->rfwd[i].excerpt ? r->rfwd[i].excerpt : ""),
                              r->rfwd[i].n_attach,
                              ocw_slice_str(r->rfwd[i].attach_name ? r->rfwd[i].attach_name : ""),
                              r->rfwd[i].src_action };
            ocw_encode_forward(&w, OCW_PROTOCOL_VERSION, &fw);
            return w.len;
        }
        case BF_ACT: {
            if (i >= r->n_ract) { c->bf_phase = BF_POLL; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            if (!ocd_nl_encode_action_entry(&w, &r->ract[i])) continue;
            return w.len;
        }
        case BF_POLL: {
            /* Polls (REQ-225), down this connection only, so each carries the
             * requester's own selection. */
            if (i >= r->n_rpoll) { c->bf_phase = BF_TODO; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            if (!ocd_nl_encode_poll_entry(&w, &r->rpoll[i], 1)) continue;
            return w.len;
        }
        case BF_TODO: {
            /* To-do lists, each as it stands now. */
            if (i >= r->n_rtodo) { c->bf_phase = BF_DONE; c->bf_i = 0; continue; }
            c->bf_i = i + 1;
            if (!ocd_nl_encode_todo_entry(&w, &r->rtodo[i])) continue;
            return w.len;
        }
        case BF_DONE: {
            c->bf_phase = BF_END;
            ocw_backfill_done done = { r->high_water, r->truncated };
            ocw_encode_backfill_done(&w, OCW_PROTOCOL_VERSION, &done);
            return w.len;
        }
        default:
            return 0;
        }
    }
}

/* Move the replay on by a slice: frames while little is waiting to be written,
 * then, once every queued replay is out, the frames that waited behind them, by
 * the same measure. -1 when the output cap is reached (the caller closes). */
int ocd_nl_backfill_pump(conn *c) {
    if (!c->bf_n && !c->dq_len) return 0;
    c->bf_pumping = 1;
    int rc = 0;
    for (int frames = 0; c->bf_n && frames < BF_SLICE; ) {
        if (ocd_nl_pending_out(c) >= BF_SOFT) goto out;
        size_t len = backfill_next(c);
        if (!len) {
            ocd_dbres_free(c->bf[0]);
            memmove(&c->bf[0], &c->bf[1], (size_t)(c->bf_n - 1) * sizeof c->bf[0]);
            c->bf_n--;
            c->bf_phase = BF_MSG; c->bf_i = 0;
            continue;
        }
        if (ocd_nl_out_append(c, ocd_nl_enc, len) != 0) { rc = -1; goto out; }
        frames++;
    }
    if (!c->bf_n && c->dq_len) {
        size_t pending = ocd_nl_pending_out(c);
        size_t room = pending < BF_SOFT ? BF_SOFT - pending : 0;
        size_t n = c->dq_len < room ? c->dq_len : room;
        if (n) {
            if (ocd_nl_out_append(c, c->dq, n) != 0) { rc = -1; goto out; }
            memmove(c->dq, c->dq + n, c->dq_len - n);
            c->dq_len -= n;
        }
    }
out:
    c->bf_pumping = 0;
    return rc;
}

/* A BACKFILL_OK arrives: the connection takes the result and starts replaying
 * it. The result is freed here whatever happens to the connection. */
void ocd_nl_backfill_accept(int ep, conn **conns, ocd_dbres *r) {
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) { ocd_dbres_free(r); return; }
    if (c->bf_n == BF_QUEUE) { ocd_dbres_free(r); ocd_nl_conn_close(ep, conns, c->fd); return; }
    c->bf[c->bf_n++] = r;
    if (ocd_nl_backfill_pump(c) < 0 || ocd_nl_flush_out(c) < 0) { ocd_nl_conn_close(ep, conns, c->fd); return; }
    ocd_nl_update_interest(ep, c);
}
