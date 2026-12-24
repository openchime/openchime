/* The event loop (netloop.h): summaries and release notes. */

#include "ocd/netloop.priv.h"

static void send_places(int ep, conn **conns, const ocd_dbres *r);

ocd_release_notes_worker *ocd_nl_rn;

__thread ocd_release_notes_worker *ocd_nl_rn_held;

__thread int ocd_nl_rn_fd = -1;

int ocd_nl_sum_failed_pending;

/* Release notes fetched by the worker, each to the connection that asked, if it
 * is still here. */
void ocd_nl_deliver_release_notes(int ep, conn **conns) {
    /* A worker set after the loop started (or taken away) is taken up here,
     * at the top of the turn, before any request is read. */
    ocd_nl_rn_sync(ep);
    ocd_release_notes_worker *rn = ocd_nl_rn_held;
    ocd_rn_answer a;
    while (rn && ocd_release_notes_next(rn, &a)) {
        conn *c = ocd_nl_find_by_id(conns, a.conn_id);
        size_t len = 0;
        if (c && c->authed && ocd_nl_rn_frame(&a, &len) == 0) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, len);
        ocd_rn_answer_free(&a);
    }
}

/* This loop lets go of the worker it holds: its eventfd out of the epoll set
 * first, so it is never closed while registered. Under ocd_nl_rn_mu. */
void ocd_nl_rn_let_go(int ep) {
    if (!ocd_nl_rn_held) return;
    if (ocd_nl_rn_fd >= 0) epoll_ctl(ep, EPOLL_CTL_DEL, ocd_nl_rn_fd, NULL);
    ocd_nl_rn_fd = -1;
    if (ocd_nl_rn_held == ocd_nl_rn) ocd_nl_rn_holders--;
    else if (--ocd_nl_rn_old_left == 0) pthread_cond_broadcast(&ocd_nl_rn_cv);
    ocd_nl_rn_held = NULL;
}

/* This loop moves to the current worker, if it changed. */
void ocd_nl_rn_sync(int ep) {
    pthread_mutex_lock(&ocd_nl_rn_mu);
    if (ocd_nl_rn_held != ocd_nl_rn) {
        ocd_nl_rn_let_go(ep);
        if (ocd_nl_rn) {
            ocd_nl_rn_held = ocd_nl_rn;
            ocd_nl_rn_holders++;
            ocd_nl_rn_fd = ocd_release_notes_eventfd(ocd_nl_rn);
            if (ocd_nl_rn_fd >= 0) {
                struct epoll_event rev;
                memset(&rev, 0, sizeof rev);
                rev.events = EPOLLIN; rev.data.fd = ocd_nl_rn_fd;
                epoll_ctl(ep, EPOLL_CTL_ADD, ocd_nl_rn_fd, &rev);
            }
        }
    }
    pthread_mutex_unlock(&ocd_nl_rn_mu);
}

void ocd_nl_rn_leave(int ep) {
    pthread_mutex_lock(&ocd_nl_rn_mu);
    ocd_nl_rn_let_go(ep);
    pthread_mutex_unlock(&ocd_nl_rn_mu);
}

/* An answer as its frame: the notes, or RELEASE_NOTES_UNAVAILABLE. 0 with the
 * frame in ocd_nl_enc and its length in *len. */
int ocd_nl_rn_frame(const ocd_rn_answer *a, size_t *len) {
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (a->ok) {
        ocw_release_notes m = { ocw_slice_str(a->build_id), (uint16_t)a->status,
                               { (const uint8_t *)a->body, a->body ? a->body_len : 0 } };
        if (ocw_encode_release_notes(&w, OCW_PROTOCOL_VERSION, &m) != OCW_OK) return -1;
    } else {
        ocw_error e = { OCW_ERR_RELEASE_NOTES_UNAVAILABLE, 0, { NULL, 0 },
                       ocw_slice_str("the release notes could not be fetched") };
        if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) != OCW_OK) return -1;
    }
    *len = w.len;
    return 0;
}

static ocd_sum_worker *sum_worker(void) { return __atomic_load_n(&ocd_nl_sum, __ATOMIC_ACQUIRE); }

int ocd_nl_sum_offered(void) { return sum_worker() || __atomic_load_n(&ocd_nl_sum_starting, __ATOMIC_ACQUIRE); }

/* A closed connection: nobody waits on its summary requests now. */
void ocd_nl_sum_conn_closed(uint64_t conn_id) {
    if (!ocd_nl_sum_offered() || !ocd_nl_call_dbw) return;
    ocd_job *j = ocd_job_new(OCD_JOB_SUMMARY_DROP, conn_id);
    if (j) ocd_dbwriter_submit(ocd_nl_call_dbw, j);
}

/* A call's transcript, its lines read (CALLS.md §8.5): to the summary worker for
 * notes, which hands them to the writer to be told with; told without notes
 * when the worker takes none. */
void ocd_nl_result_transcript_lines(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)ep; (void)conns;
    ocd_sum_call who = { r->call_id, r->author_id, r->tr_from };
    ocd_sum_worker *sw = sum_worker();
    if (sw && r->body && ocd_sum_worker_call_notes(sw, &who, (const char *)r->body) == 0) return;
    ocd_dbwriter_transcript_post(dbw, r->call_id, r->author_id, r->tr_from, 0, NULL);
}

int ocd_nl_frame_summarize(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)frame; (void)flen; (void)hdr;
    /* A summary (REQ-310): the reader finds a stored one or names the
     * span; the worker builds what is missing (OCD_RES_SUMMARY_NEED). */
    ocw_summarize sm;
    if (ocw_decode_summarize(&p, &sm) != OCW_OK) return -1;
    if (ocd_nl_pdm_find(sm.channel_id)) {   /* ciphertext: nothing to summarize */
        ocd_nl_send_summary(ep, conns, c, sm.req_id, OCW_SUM_UNAVAILABLE, sm.channel_id, 0, 0, 0, "",
                     "An encrypted conversation cannot be summarized.");
        return FRAME_NEXT;
    }
    ocd_sum_worker *sw = sum_worker();
    if (!ocd_nl_sum_offered()) {
        ocd_nl_send_summary(ep, conns, c, sm.req_id, OCW_SUM_UNAVAILABLE, sm.channel_id, 0, 0, 0, "",
                     "Summaries are not turned on.");
        return FRAME_NEXT;
    }
    if (!ocd_nl_demo_ok(OCD_DL_SUMMARY, c->user_id)) {
        ocd_nl_send_summary(ep, conns, c, sm.req_id, OCW_SUM_UNAVAILABLE, sm.channel_id, 0, 0, 0, "",
                     ocd_dl_why(OCD_DL_SUMMARY));
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_SUMMARY_LOOKUP, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = sm.channel_id;
    j->sum_req = sm.req_id;
    j->sum_scope = sm.scope;
    j->sum_start = sm.start_ms;
    j->sum_end = sm.end_ms;
    j->sum_root = sm.scope == OCW_SUM_THREAD ? sm.thread_root : 0;
    j->sum_attachment = sm.scope == OCW_SUM_FILE ? sm.attachment_id : 0;
    /* While summaries come up there is no version yet: nothing stored
     * is found, and the request is queued for the worker. */
    j->sum_version = strdup(sw ? ocd_sum_worker_version(sw) : "");
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_summary_detach(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    /* The asker stops watching a request (it goes on, and they are told
     * when it is made), or cancels it. */
    ocw_summary_req sr;
    if (ocw_decode_summary_req(&p, &sr) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(hdr.msg_type == OCW_MSG_SUMMARY_DETACH ? OCD_JOB_SUMMARY_DETACH
                                                                 : OCD_JOB_SUMMARY_CANCEL, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->sum_req = sr.req_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_summary_open(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    /* A notice opened (answered as SUMMARY) or dismissed: the person's
     * own, whether summaries are on now or not. */
    ocw_summary_open so = {0};
    if (hdr.msg_type == OCW_MSG_SUMMARY_OPEN) {
        if (ocw_decode_summary_open(&p, &so) != OCW_OK) return -1;
    } else {
        ocw_summary_dismiss sd;
        if (ocw_decode_summary_dismiss(&p, &sd) != OCW_OK) return -1;
        so.notice_id = sd.notice_id;
    }
    ocd_job *j = ocd_job_new(hdr.msg_type == OCW_MSG_SUMMARY_OPEN ? OCD_JOB_SUMMARY_OPEN : OCD_JOB_SUMMARY_SEEN,
                           c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->sum_req = so.req_id;
    j->sum_notice = so.notice_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_summary(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    conn *c = r->conn_id ? ocd_nl_find_by_id(conns, r->conn_id) : NULL;
    /* A cancelled request being made: the worker stops it. */
    if (r->sum_row) ocd_sum_worker_cancel(sum_worker(), r->sum_row);
    if (r->sum_notice) {
        /* A request made: to every connection watching it that still is (and
         * then seen); with none, told to its person as a notice, on every
         * connection they have. */
        int given = 0;
        for (size_t i = 0; i <= r->n_sum_also; i++) {
            conn *to = i ? ocd_nl_find_by_id(conns, r->sum_also[i - 1].conn_id) : c;
            if (!to || !to->authed || to->user_id != r->sum_user) continue;
            ocd_nl_send_summary(ep, conns, to, i ? r->sum_also[i - 1].req_id : r->sum_req, r->sum_status, r->channel_id, r->sum_id,
                         r->sum_start, r->sum_end, r->sum_version, r->sum_body ? r->sum_body : "");
            given = 1;
        }
        if (given) {
            ocd_job *j = ocd_job_new(OCD_JOB_SUMMARY_SEEN, 0);
            if (j) { j->user_id = r->sum_user; j->sum_notice = r->sum_notice; ocd_dbwriter_submit(dbw, j); }
        } else {
            ocw_summary_ready rd = { r->sum_notice, r->channel_id, r->sum_scope, r->sum_status,
                                    (uint64_t)r->sum_start, (uint64_t)r->sum_end, r->sum_made_at };
            uint8_t buf[64];
            ocw_wbuf w;
            ocw_wbuf_init(&w, buf, sizeof buf);
            if (ocw_encode_summary_ready(&w, OCW_PROTOCOL_VERSION, &rd) == OCW_OK)
                ocd_nl_send_to_user(ep, conns, r->sum_user, 0, buf, w.len);
            fprintf(stderr, "summary: notice %llu for user %llu\n", (unsigned long long)r->sum_notice,
                    (unsigned long long)r->sum_user);
        }
        send_places(ep, conns, r);
        return;
    }
    if (!c) { send_places(ep, conns, r); return; }
    const char *why = r->sum_status == OCW_SUM_FORBIDDEN ? "You cannot read that conversation."
                    : r->sum_status == OCW_SUM_FAILED && !r->sum_body ? "The summary could not be made."
                    : r->sum_body;
    ocd_nl_send_summary(ep, conns, c, r->sum_req, r->sum_status, r->channel_id, r->sum_id, r->sum_start,
                 r->sum_end, r->sum_version, why);
    send_places(ep, conns, r);   /* the queue moved up */
}

void ocd_nl_result_summary_need(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    /* Nothing stored: into the queue, through the writer (summary_requests). */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    if (!ocd_nl_sum_offered()) {
        ocd_nl_send_summary(ep, conns, c, r->sum_req, OCW_SUM_UNAVAILABLE, r->channel_id, 0, r->sum_start,
                     r->sum_end, "", "Summaries are not turned on.");
        return;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_SUMMARY_QUEUE, r->conn_id);
    if (!j) return;
    j->user_id = c->user_id;
    j->channel_id = r->channel_id;
    j->sum_req = r->sum_req;
    j->sum_start = (uint64_t)r->sum_start;
    j->sum_end = (uint64_t)r->sum_end;
    j->sum_tz = r->sum_tz;
    j->sum_scope = r->sum_scope;
    j->sum_root = r->sum_root;
    j->sum_attachment = r->sum_attachment;
    ocd_dbwriter_submit(dbw, j);
}

void ocd_nl_result_summary_queue(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    /* The queue moved: a request joined it (r->conn_id set), or one was
     * taken, or a closed connection's left it. */
    if (r->conn_id && r->sum_status == OCW_SUM_UNAVAILABLE) {
        conn *c = ocd_nl_find_by_id(conns, r->conn_id);
        if (c)
            ocd_nl_send_summary(ep, conns, c, r->sum_req, OCW_SUM_UNAVAILABLE, r->channel_id, 0, r->sum_start,
                         r->sum_end, "", "Too many summaries are being made; try again shortly.");
        return;
    }
    if (r->conn_id) {
        for (size_t i = 0; i < r->n_sum_places; i++)
            if (r->sum_places[i].conn_id == r->conn_id && r->sum_places[i].req_id == r->sum_req)
                fprintf(stderr, "summary: request queued: channel %llu, position %u\n",
                        (unsigned long long)r->channel_id, (unsigned)r->sum_places[i].position);
        ocd_sum_worker_wake(sum_worker());
    }
    send_places(ep, conns, r);
}

/* Each request waiting on a summary, where it now is in the queue: a
 * SUMMARY_QUEUED to its connection (REQ-311). */
static void send_places(int ep, conn **conns, const ocd_dbres *r) {
    for (size_t i = 0; i < r->n_sum_places; i++) {
        conn *c = ocd_idmap_get(&ocd_nl_by_id, r->sum_places[i].conn_id);
        if (!c) continue;
        /* While summaries come up, every request waits for them. */
        ocw_summary_queued q = { r->sum_places[i].req_id,
                                sum_worker() ? r->sum_places[i].position : (uint16_t)OCW_SUM_POS_STARTING };
        uint8_t buf[32];
        ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf);
        if (ocw_encode_summary_queued(&w, OCW_PROTOCOL_VERSION, &q) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, buf, w.len);
    }
}

/* A SUMMARY frame to one connection (REQ-310). */
void ocd_nl_send_summary(int ep, conn **conns, conn *c, uint32_t req, uint8_t status, uint64_t channel,
                         uint64_t id, int64_t start, int64_t end, const char *version, const char *body) {
    ocw_summary sm;
    memset(&sm, 0, sizeof sm);
    sm.req_id = req;
    sm.status = status;
    sm.summary_id = id;
    sm.channel_id = channel;
    sm.start_ms = (uint64_t)start;
    sm.end_ms = (uint64_t)end;
    sm.version = ocw_slice_str(version ? version : "");
    sm.body = ocw_slice_str(body ? body : "");
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_summary(&w, OCW_PROTOCOL_VERSION, &sm) != OCW_OK) return;
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

/* ---- the daily recap (REQ-310) ---- */

int ocd_nl_frame_recap_set(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocd_job *j = ocd_job_new(OCD_JOB_RECAP_SET, c->conn_id);
    if (!j) return -1;
    if (ocw_decode_recap(&p, &j->recap) != OCW_OK) { ocd_job_free(j); return -1; }
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

/* RECAP: to every connection of its person after a change; at sign-in to the
 * connection signing in, when its person has chosen channels. */
void ocd_nl_result_recap(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_recap(&w, OCW_PROTOCOL_VERSION, OCW_MSG_RECAP, &r->recap) != OCW_OK) return;
    if (r->recap_all) { ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, w.len); return; }
    if (!r->recap.count) return;    /* at sign-in, only to someone with channels chosen: else the defaults stand */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (c) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

/* Recaps queued: the worker looks now. */
void ocd_nl_result_recap_queued(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)ep; (void)conns; (void)dbw;
    if (r->recap_queued) {
        fprintf(stderr, "summary: %d daily recap request(s) queued\n", r->recap_queued);
        ocd_sum_worker_wake(sum_worker());
    }
}

/* As a connection signs in: its person's recap. */
void ocd_nl_recap_signed_in(ocd_dbwriter *dbw, conn *c) {
    ocd_job *j = ocd_job_new(OCD_JOB_RECAP_GET, c->conn_id);
    if (!j) return;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
}
