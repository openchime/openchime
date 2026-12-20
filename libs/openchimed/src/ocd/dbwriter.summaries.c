/* The database writer (dbwriter.h): summaries (REQ-310, ARCH-116). */

#include "ocd/sum_store.h"
#include "ocd/dbwriter.priv.h"

/* The worker's batch: it waits on `cv` until the writer has stored it. */
struct ocd_sum_batch {
    pthread_mutex_t      mu;
    pthread_cond_t       cv;
    int                  done, rc;
    const ocd_sum_answer *a;       /* STORE */
    ocd_sum_new          *nodes;
    int                  n;
};

static ocd_dbres *sum_answer(uint64_t conn_id, uint32_t req, uint8_t status, uint64_t channel);

static ocd_dbres *sum_answer(uint64_t conn_id, uint32_t req, uint8_t status, uint64_t channel);

/* Who watches a request: the connection on it (summary_requests.conn_id), the
 * last to ask, 0 when nobody does; and any that asked for the same span before
 * from another device (summary_watchers). */

/* One statement with up to four ids: how many rows it changed. */
static int watch_exec(sqlite3 *db, const char *sql, int64_t a, int64_t b, int64_t c, int64_t d) {
    sqlite3_stmt *st = NULL;
    int n = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        const int64_t v[4] = { a, b, c, d };
        for (int i = 0; i < 4 && i < sqlite3_bind_parameter_count(st); i++) sqlite3_bind_int64(st, i + 1, (sqlite3_int64)v[i]);
        if (sqlite3_step(st) == SQLITE_DONE) n = sqlite3_changes(db);
    }
    sqlite3_finalize(st);
    return n;
}

/* Connection `conn` no longer watches: its request `req`, or, with -1, any of
 * them. A request it was on goes to the last of the others, if there is one. */
static void unwatch(sqlite3 *db, uint64_t conn, int64_t req) {
    watch_exec(db, "DELETE FROM summary_watchers WHERE conn_id=?1 AND (?2=-1 OR req_id=?2);", (int64_t)conn, req, 0, 0);
    if (!watch_exec(db, "UPDATE summary_requests SET "
                        "conn_id=COALESCE((SELECT w.conn_id FROM summary_watchers w WHERE w.request_id=summary_requests.id ORDER BY w.id DESC LIMIT 1), 0), "
                        "req_id=COALESCE((SELECT w.req_id FROM summary_watchers w WHERE w.request_id=summary_requests.id ORDER BY w.id DESC LIMIT 1), 0) "
                        "WHERE conn_id=?1 AND (?2=-1 OR req_id=?2);", (int64_t)conn, req, 0, 0)) return;
    watch_exec(db, "DELETE FROM summary_watchers WHERE EXISTS(SELECT 1 FROM summary_requests r WHERE r.id=request_id "
                   "AND r.conn_id=summary_watchers.conn_id);", 0, 0, 0, 0);
}

/* Where every request in the queue is, for each connection watching it: the one
 * being made first (0), then the rest in the order they came, each with how
 * many are ahead of it. */
static int fill_sum_places(sqlite3 *db, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT r.conn_id, r.req_id, r.id, 0 AS also, r.state='running' AS made FROM summary_requests r "
                               "UNION ALL SELECT w.conn_id, w.req_id, r.id, w.id, r.state='running' "
                               "FROM summary_watchers w JOIN summary_requests r ON r.id=w.request_id "
                               "ORDER BY made DESC, 3, also;", -1, &st, NULL) != SQLITE_OK)
        return -1;
    size_t cap = 0, ahead = 0;
    int64_t last = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        int64_t row = sqlite3_column_int64(st, 2);
        if (last && row != last) ahead++;
        last = row;
        if (r->n_sum_places == cap) {
            size_t nc = cap ? cap * 2 : 16;
            struct ocd_sum_place *nv = realloc(r->sum_places, nc * sizeof *nv);
            if (!nv) break;
            r->sum_places = nv;
            cap = nc;
        }
        struct ocd_sum_place *pl = &r->sum_places[r->n_sum_places];
        pl->conn_id = (uint64_t)sqlite3_column_int64(st, 0);
        pl->req_id = (uint32_t)sqlite3_column_int64(st, 1);
        pl->position = ahead > 0xFFFF ? 0xFFFF : (uint16_t)ahead;
        r->n_sum_places++;
    }
    sqlite3_finalize(st);
    return 0;
}

static ocd_dbres *places_result(sqlite3 *db) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_SUMMARY_QUEUE;
    fill_sum_places(db, r);
    return r;
}

/* A request with no stored answer joins the queue, unless it is full. */
ocd_dbres *ocd_dbw_process_summary_queue(sqlite3 *db, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    int n = 0;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM summary_requests;", -1, &st, NULL) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW)
        n = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    if (n >= OCD_SUM_QUEUE_MAX) {
        ocd_dbres *r = sum_answer(j->conn_id, j->sum_req, OCW_SUM_UNAVAILABLE, j->channel_id);
        if (r) {
            r->type = OCD_RES_SUMMARY_QUEUE;
            r->sum_start = (int64_t)j->sum_start;
            r->sum_end = (int64_t)j->sum_end;
        }
        return r;
    }
    /* The same span asked for again by the same person -- after a reconnect, or
     * from another device -- is the request already waiting: it is made once, and
     * whoever asked is answered, this connection by the id it asked with now. A
     * range is the same when its days are; the other spans when they start the
     * same day. */
    int64_t same = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT id FROM summary_requests "
            "WHERE user_id=?1 AND channel_id=?2 AND scope=?3 AND tz_offset_min=?4 AND start_ms=?5 "
            "AND (scope<>?7 OR end_ms=?6) AND root_id=?8 AND attachment_id=?9 ORDER BY id LIMIT 1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        sqlite3_bind_int(st, 3, j->sum_scope);
        sqlite3_bind_int(st, 4, j->sum_tz);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)j->sum_start);
        sqlite3_bind_int64(st, 6, (sqlite3_int64)j->sum_end);
        sqlite3_bind_int(st, 7, OCW_SUM_RANGE);
        sqlite3_bind_int64(st, 8, (sqlite3_int64)j->sum_root);
        sqlite3_bind_int64(st, 9, (sqlite3_int64)j->sum_attachment);
        if (sqlite3_step(st) == SQLITE_ROW) same = sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    st = NULL;
    if (same) {
        watch_exec(db, "DELETE FROM summary_watchers WHERE request_id=?1 AND conn_id=?2;", same, (int64_t)j->conn_id, 0, 0);
        watch_exec(db, "INSERT INTO summary_watchers(request_id, conn_id, req_id) SELECT id, conn_id, req_id FROM summary_requests "
                       "WHERE id=?1 AND conn_id<>0 AND conn_id<>?2;", same, (int64_t)j->conn_id, 0, 0);
        watch_exec(db, "UPDATE summary_requests SET conn_id=?2, req_id=?3 WHERE id=?1;", same, (int64_t)j->conn_id, (int64_t)j->sum_req, 0);
    }
    if (!same && sqlite3_prepare_v2(db,
            "INSERT INTO summary_requests (conn_id, req_id, user_id, channel_id, scope, start_ms, end_ms, "
            "tz_offset_min, created_at_ms, root_id, attachment_id) VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->conn_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->sum_req);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)j->channel_id);
        sqlite3_bind_int(st, 5, j->sum_scope);
        sqlite3_bind_int64(st, 6, (sqlite3_int64)j->sum_start);
        sqlite3_bind_int64(st, 7, (sqlite3_int64)j->sum_end);
        sqlite3_bind_int(st, 8, j->sum_tz);
        sqlite3_bind_int64(st, 9, (sqlite3_int64)dbw_now_ms());
        sqlite3_bind_int64(st, 10, (sqlite3_int64)j->sum_root);
        sqlite3_bind_int64(st, 11, (sqlite3_int64)j->sum_attachment);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    ocd_dbres *r = places_result(db);
    if (r) { r->conn_id = j->conn_id; r->sum_req = j->sum_req; r->channel_id = j->channel_id; }
    return r;
}

ocd_dbres *ocd_dbw_process_summary_take(sqlite3 *db, const ocd_job *j) {
    struct ocd_sum_batch *b = j->sum_batch;
    int taken = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE summary_requests SET state='running', started_at_ms=?2 "
                               "WHERE id=?1 AND state='queued';", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->sum_row);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
        if (sqlite3_step(st) == SQLITE_DONE) taken = sqlite3_changes(db) == 1;
    }
    sqlite3_finalize(st);
    ocd_dbres *r = places_result(db);
    pthread_mutex_lock(&b->mu);
    b->rc = taken;
    b->done = 1;
    pthread_cond_signal(&b->cv);
    pthread_mutex_unlock(&b->mu);
    return r;
}

/* A connection closed (DROP: all it watched) or its person stopped watching
 * one request (DETACH): the requests go on, watched by the person's other
 * devices that asked for them, or by nobody, and then told as notices when
 * made. */
ocd_dbres *ocd_dbw_process_summary_drop(sqlite3 *db, const ocd_job *j) {
    unwatch(db, j->conn_id, j->type == OCD_JOB_SUMMARY_DETACH ? (int64_t)j->sum_req : -1);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (r) r->type = OCD_RES_OK;
    return r;
}

/* Its asker cancelled a request: answered CANCELLED, and, with no other of
 * their devices watching it, out of the queue; one being made is named
 * (`sum_row`) for the worker to stop. A request already answered is left as it
 * was. */
ocd_dbres *ocd_dbw_process_summary_cancel(sqlite3 *db, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    int64_t row = 0;
    int running = 0;
    if (sqlite3_prepare_v2(db, "SELECT r.id, r.state='running', r.conn_id FROM summary_requests r "
                               "WHERE (r.conn_id=?1 AND r.req_id=?2) OR EXISTS(SELECT 1 FROM summary_watchers w "
                               "WHERE w.request_id=r.id AND w.conn_id=?1 AND w.req_id=?2);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->conn_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->sum_req);
        if (sqlite3_step(st) == SQLITE_ROW) { row = sqlite3_column_int64(st, 0); running = sqlite3_column_int(st, 1); }
    }
    sqlite3_finalize(st);
    if (!row) {
        ocd_dbres *r = calloc(1, sizeof *r);
        if (r) r->type = OCD_RES_OK;
        return r;
    }
    unwatch(db, j->conn_id, (int64_t)j->sum_req);
    /* Nobody watches it now: it is not made. Another device still does: it is. */
    if (!watch_exec(db, "DELETE FROM summary_requests WHERE id=?1 AND conn_id=0;", row, 0, 0, 0)) running = 0;
    ocd_dbres *r = sum_answer(j->conn_id, j->sum_req, OCW_SUM_CANCELLED, j->channel_id);
    if (r) {
        r->sum_body = strdup("Summary canceled.");
        r->sum_version = strdup("");
        r->sum_row = running ? row : 0;
        fill_sum_places(db, r);
    }
    return r;
}

/* A notice opened: its summary as it was made (or why it was not), answered as
 * SUMMARY to the asking request, and the notice seen. Only its own person's. */
ocd_dbres *ocd_dbw_process_summary_open(sqlite3 *db, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    ocd_dbres *r = NULL;
    if (sqlite3_prepare_v2(db, "SELECT channel_id, start_ms, end_ms, tz_offset_min, status, body, reason "
                               "FROM summary_notices WHERE id=?1 AND user_id=?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->sum_notice);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            int status = sqlite3_column_int(st, 4);
            r = sum_answer(j->conn_id, j->sum_req, (uint8_t)status, (uint64_t)sqlite3_column_int64(st, 0));
            if (r) {
                r->sum_start = sqlite3_column_int64(st, 1);
                r->sum_end = sqlite3_column_int64(st, 2);
                r->sum_tz = sqlite3_column_int(st, 3);
                const char *t = (const char *)sqlite3_column_text(st, status == OCW_SUM_OK ? 5 : 6);
                r->sum_body = strdup(t ? t : "");
                r->sum_version = strdup("");
                r->sum_id = j->sum_notice;
            }
        }
    }
    sqlite3_finalize(st);
    if (!r) {
        r = sum_answer(j->conn_id, j->sum_req, OCW_SUM_UNAVAILABLE, 0);
        if (r) { r->sum_body = strdup("This summary is no longer kept."); r->sum_version = strdup(""); }
        return r;
    }
    if (sqlite3_prepare_v2(db, "UPDATE summary_notices SET seen_at_ms=?3 WHERE id=?1 AND user_id=?2 "
                               "AND seen_at_ms IS NULL;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->sum_notice);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    return r;
}

/* A notice seen without being opened: dismissed, or its summary delivered to
 * the person watching it. */
ocd_dbres *ocd_dbw_process_summary_seen(sqlite3 *db, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE summary_notices SET seen_at_ms=?3 WHERE id=?1 AND user_id=?2 "
                               "AND seen_at_ms IS NULL;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->sum_notice);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (r) r->type = OCD_RES_OK;
    return r;
}

/* Summaries did not come up: what someone is watching is answered and leaves
 * the queue; what nobody watches waits for a start that brings them up. */
ocd_dbres *ocd_dbw_process_summary_fail(sqlite3 *db) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_SUMMARY_FAILALL;
    fill_sum_places(db, r);
    sqlite3_exec(db, "DELETE FROM summary_requests WHERE conn_id<>0;", NULL, NULL, NULL);
    return r;
}

static ocd_dbres *sum_answer(uint64_t conn_id, uint32_t req, uint8_t status, uint64_t channel) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_SUMMARY;
    r->conn_id = conn_id;
    r->sum_req = req;
    r->sum_status = status;
    r->channel_id = channel;
    return r;
}

ocd_dbres *ocd_dbw_process_summary_store(sqlite3 *db, const ocd_job *j) {
    struct ocd_sum_batch *b = j->sum_batch;
    const ocd_sum_answer *a = b->a;
    ocd_dbres *r = NULL;
    int rc = b->n ? ocd_sum_store(db, a->channel, a->version, b->nodes, b->n) : 0;
    /* A request's answer -- unless it was cancelled meanwhile (its row gone):
     * who watches it now, and whose it is. */
    sqlite3_stmt *st = NULL;
    uint64_t conn = 0, user = 0;
    uint32_t req = 0;
    int scope = 0, found = 0;
    int64_t recap_run = 0;
    struct ocd_sum_place *also = NULL;        /* the other devices that asked for it */
    size_t n_also = 0;
    /* A build that failed is answered whatever became of its pieces. */
    if (a->request_id && (rc != 1 || !a->ok) &&
        sqlite3_prepare_v2(db, "SELECT conn_id, req_id, user_id, scope, recap_run FROM summary_requests WHERE id=?1;", -1, &st,
                           NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)a->request_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            conn = (uint64_t)sqlite3_column_int64(st, 0);
            req = (uint32_t)sqlite3_column_int64(st, 1);
            user = (uint64_t)sqlite3_column_int64(st, 2);
            scope = sqlite3_column_int(st, 3);
            recap_run = sqlite3_column_int64(st, 4);
            found = 1;
        }
    }
    sqlite3_finalize(st);
    st = NULL;
    if (found && recap_run) {
        /* A daily recap's (REQ-310): out of the queue, kept as its part, and the
         * recap posted once it is the last. Nobody watches it and no notice. */
        if (sqlite3_prepare_v2(db, "DELETE FROM summary_requests WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)a->request_id);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        st = NULL;
        int ok = a->ok && rc == 0;
        r = ocd_dbw_recap_answered(db, recap_run, (uint64_t)a->channel, ok,
                                   ok ? a->body : (a->err ? a->err : "the summary could not be made"));
        found = 0;
    }
    if (found) {
        if (sqlite3_prepare_v2(db, "SELECT conn_id, req_id FROM summary_watchers WHERE request_id=?1 ORDER BY id;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)a->request_id);
            while (sqlite3_step(st) == SQLITE_ROW) {
                struct ocd_sum_place *g = realloc(also, (n_also + 1) * sizeof *g);
                if (!g) break;
                also = g;
                also[n_also++] = (struct ocd_sum_place){ (uint64_t)sqlite3_column_int64(st, 0), (uint32_t)sqlite3_column_int64(st, 1), 0 };
            }
        }
        sqlite3_finalize(st);
        st = NULL;
        /* Answered: out of the queue, and kept as a notice -- seen at once if
         * anyone watching is given it, told to its person otherwise. */
        if (sqlite3_prepare_v2(db, "DELETE FROM summary_requests WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)a->request_id);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        st = NULL;
        int ok = a->ok && rc == 0;
        uint8_t status = ok ? OCW_SUM_OK : OCW_SUM_FAILED;
        const char *why = a->err ? a->err : "The summary could not be made.";
        uint64_t now = dbw_now_ms(), notice = 0;
        if (sqlite3_prepare_v2(db,
                "INSERT INTO summary_notices (user_id, channel_id, scope, start_ms, end_ms, tz_offset_min, status, "
                "body, reason, made_at_ms) VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10);", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)user);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)a->channel);
            sqlite3_bind_int(st, 3, scope);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)a->start_ms);
            sqlite3_bind_int64(st, 5, (sqlite3_int64)a->end_ms);
            sqlite3_bind_int(st, 6, a->tz_offset_min);
            sqlite3_bind_int(st, 7, status);
            if (ok) sqlite3_bind_text(st, 8, a->body, -1, SQLITE_TRANSIENT);
            else sqlite3_bind_text(st, 9, why, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 10, (sqlite3_int64)now);
            if (sqlite3_step(st) == SQLITE_DONE) notice = (uint64_t)sqlite3_last_insert_rowid(db);
        }
        sqlite3_finalize(st);
        r = sum_answer(conn, req, status, (uint64_t)a->channel);
        if (r) {
            r->sum_start = a->start_ms;
            r->sum_end = a->end_ms;
            r->sum_tz = a->tz_offset_min;
            r->sum_id = ok ? (uint64_t)(b->n ? b->nodes[b->n - 1].id : a->summary_id) : 0;
            r->sum_body = strdup(ok ? a->body : why);
            r->sum_version = strdup(a->version ? a->version : "");
            r->sum_notice = notice;
            r->sum_user = user;
            r->sum_scope = (uint8_t)scope;
            r->sum_made_at = now;
            r->sum_also = also; r->n_sum_also = n_also;
            also = NULL;
            fill_sum_places(db, r);
        }
        free(also);
    }
    if (!r) {
        r = calloc(1, sizeof *r);
        if (r) r->type = OCD_RES_OK;
    }
    pthread_mutex_lock(&b->mu);
    b->rc = rc;
    b->done = 1;
    pthread_cond_signal(&b->cv);
    pthread_mutex_unlock(&b->mu);
    return r;
}

int ocd_dbwriter_sum_take(ocd_dbwriter *w, int64_t row) {
    struct ocd_sum_batch b;
    memset(&b, 0, sizeof b);
    pthread_mutex_init(&b.mu, NULL);
    pthread_cond_init(&b.cv, NULL);
    ocd_job *j = ocd_job_new(OCD_JOB_SUMMARY_TAKE, 0);
    if (!j) { pthread_mutex_destroy(&b.mu); pthread_cond_destroy(&b.cv); return -1; }
    j->sum_batch = &b;
    j->sum_row = row;
    ocd_dbwriter_submit(w, j);
    ocd_dbw_run(w);   /* inline: done here, before the wait */
    pthread_mutex_lock(&b.mu);
    while (!b.done) pthread_cond_wait(&b.cv, &b.mu);
    pthread_mutex_unlock(&b.mu);
    pthread_mutex_destroy(&b.mu);
    pthread_cond_destroy(&b.cv);
    return b.rc;
}

int ocd_dbwriter_sum_store(ocd_dbwriter *w, const ocd_sum_answer *a, ocd_sum_new *nodes, int n) {
    struct ocd_sum_batch b;
    memset(&b, 0, sizeof b);
    pthread_mutex_init(&b.mu, NULL);
    pthread_cond_init(&b.cv, NULL);
    b.a = a;
    b.nodes = nodes;
    b.n = n;
    ocd_job *j = ocd_job_new(OCD_JOB_SUMMARY_STORE, 0);
    if (!j) { pthread_mutex_destroy(&b.mu); pthread_cond_destroy(&b.cv); return -1; }
    j->sum_batch = &b;
    ocd_dbwriter_submit(w, j);
    ocd_dbw_run(w);   /* inline: done here, before the wait */
    pthread_mutex_lock(&b.mu);
    while (!b.done) pthread_cond_wait(&b.cv, &b.mu);
    pthread_mutex_unlock(&b.mu);
    pthread_mutex_destroy(&b.mu);
    pthread_cond_destroy(&b.cv);
    return b.rc;
}

/* A SUMMARIZE: who may read the channel, the span as the reader means it, and
 * the summary if one is stored (an older version's too: it is served while the
 * worker makes the new one). */
/* A text file's summary (OCW_SUM_FILE): a text file or snippet of up to
 * OCW_SUM_FILE_MAX in a conversation the asker can read, its message not
 * deleted and its bytes kept; stored under the file's key ("f:<id>"). */
static ocd_dbres *file_lookup(sqlite3 *rdb, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    uint64_t cid = 0, size = 0;
    int ok = 0, text = 0, gone = 1;
    if (sqlite3_prepare_v2(rdb,
            "SELECT a.channel_id, a.size, (a.mime LIKE 'text/%' OR COALESCE(m.kind,0)=2), "
            "       (COALESCE(a.reclaimed_at_ms,0) <> 0 OR a.message_id IS NULL OR "
            "        EXISTS(SELECT 1 FROM messages x WHERE x.id=a.message_id AND x.deleted_at_ms IS NOT NULL)) "
            "  FROM attachments a LEFT JOIN attachment_media m ON m.attachment_id=a.id WHERE a.id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->sum_attachment);
        if (sqlite3_step(st) == SQLITE_ROW) {
            ok = 1;
            cid = (uint64_t)sqlite3_column_int64(st, 0);
            size = (uint64_t)sqlite3_column_int64(st, 1);
            text = sqlite3_column_int(st, 2);
            gone = sqlite3_column_int(st, 3);
        }
    }
    sqlite3_finalize(st);
    if (!ok || !cid || !ocd_dbw_channel_read_access(rdb, cid, j->user_id))
        return sum_answer(j->conn_id, j->sum_req, OCW_SUM_FORBIDDEN, cid ? cid : j->channel_id);
    if (gone || !text || size > OCW_SUM_FILE_MAX) {
        ocd_dbres *r = sum_answer(j->conn_id, j->sum_req, OCW_SUM_UNAVAILABLE, cid);
        if (r) r->sum_body = strdup(gone ? "That file is no longer here."
                                         : "Only a text file of up to 1 MB can be summarized.");
        return r;
    }
    char key[40];
    snprintf(key, sizeof key, "f:%llu", (unsigned long long)j->sum_attachment);
    int64_t id = 0;
    char *body = NULL;
    if (ocd_sum_find_ikey(rdb, key, j->sum_version ? j->sum_version : "", &id, &body) && ocd_sum_body_readable(body)) {
        ocd_dbres *r = sum_answer(j->conn_id, j->sum_req, OCW_SUM_OK, cid);
        if (r) {
            r->sum_id = (uint64_t)id;
            r->sum_body = ocd_sum_client_body(rdb, body, (int64_t)cid, 0, 0);
            r->sum_version = strdup(j->sum_version ? j->sum_version : "");
            if (!r->sum_body) r->sum_status = OCW_SUM_FAILED;
        }
        free(body);
        return r;
    }
    free(body);
    ocd_dbres *r = sum_answer(j->conn_id, j->sum_req, OCW_SUM_OK, cid);
    if (r) { r->type = OCD_RES_SUMMARY_NEED; r->sum_scope = OCW_SUM_FILE; r->sum_attachment = j->sum_attachment; }
    return r;
}

ocd_dbres *ocd_dbw_process_summary_lookup(sqlite3 *rdb, const ocd_job *j) {
    if (j->sum_scope == OCW_SUM_FILE) return file_lookup(rdb, j);
    if (!ocd_dbw_channel_read_access(rdb, j->channel_id, j->user_id))
        return sum_answer(j->conn_id, j->sum_req, OCW_SUM_FORBIDDEN, j->channel_id);
    int tz = 0;
    int64_t now = (int64_t)dbw_now_ms();
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(rdb, "SELECT COALESCE(tz_offset_min,0) FROM users WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        if (sqlite3_step(st) == SQLITE_ROW) tz = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    const int64_t day = 86400000;
    int64_t today = ocd_sum_day_start(now, tz), start = 0, end = 0;
    if (j->sum_scope == OCW_SUM_THREAD) {
        /* A thread: from its root to its newest reply, which a new reply moves,
         * so a stored summary of it is out of date the moment one comes. */
        int64_t root_at = 0, last = 0, replies = 0;
        if (sqlite3_prepare_v2(rdb,
                "SELECT r.created_at_ms, (SELECT COUNT(*) FROM messages x WHERE x.parent_id=r.id AND x.deleted_at_ms IS NULL), "
                "(SELECT MAX(x.created_at_ms) FROM messages x WHERE x.parent_id=r.id AND x.deleted_at_ms IS NULL) "
                "FROM messages r WHERE r.id=?1 AND r.channel_id=?2 AND r.parent_id IS NULL AND r.deleted_at_ms IS NULL "
                "AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id=?3 AND wm.message_id=r.id) "
                "AND" OCD_SQL_ABOVE_FLOOR("?3", "r.id") ";",
                -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->sum_root);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
            if (sqlite3_step(st) == SQLITE_ROW) {
                root_at = sqlite3_column_int64(st, 0);
                replies = sqlite3_column_int64(st, 1);
                last = sqlite3_column_int64(st, 2);
            }
        }
        sqlite3_finalize(st);
        if (!root_at || !replies) return sum_answer(j->conn_id, j->sum_req, OCW_SUM_FAILED, j->channel_id);
        start = root_at; end = last + 1;
        int64_t id = 0;
        char *body = NULL, version[160] = "";
        int found = ocd_sum_find_thread(rdb, (int64_t)j->channel_id, (int64_t)j->sum_root, start, end,
                                        j->sum_version ? j->sum_version : "", 1, &id, &body, version, sizeof version);
        if (found && !ocd_sum_body_readable(body)) { free(body); body = NULL; found = 0; }
        ocd_dbres *r = sum_answer(j->conn_id, j->sum_req, OCW_SUM_OK, j->channel_id);
        if (r) {
            r->sum_start = start; r->sum_end = end; r->sum_tz = 0; r->sum_root = j->sum_root;
            if (found) {
                r->sum_id = (uint64_t)id;
                ocd_sum_people_root((int64_t)j->sum_root);
                r->sum_body = ocd_sum_client_body(rdb, body, (int64_t)j->channel_id, start, end);
                ocd_sum_people_root(0);
                r->sum_version = strdup(version);
                if (!r->sum_body) r->sum_status = OCW_SUM_FAILED;
            } else { r->type = OCD_RES_SUMMARY_NEED; r->sum_scope = j->sum_scope; }
        }
        free(body);
        return r;
    }
    switch (j->sum_scope) {
    case OCW_SUM_WEEK:
        start = today - 6 * day; end = today + day;
        break;
    case OCW_SUM_TODAY:
        start = today; end = now + 1;
        break;
    case OCW_SUM_DAILY:   /* since yesterday: yesterday, and today so far */
        start = today - day; end = now + 1;
        break;
    case OCW_SUM_RANGE:
        start = (int64_t)j->sum_start; end = (int64_t)j->sum_end;
        if (end <= start)
            return sum_answer(j->conn_id, j->sum_req, OCW_SUM_FAILED, j->channel_id);
        break;
    default: {   /* OCW_SUM_UNREAD: from the reader's place to now */
        start = 0;
        if (sqlite3_prepare_v2(rdb,
                "SELECT m.created_at_ms FROM delivery_cursors c JOIN messages m ON m.id=c.message_id "
                "WHERE c.user_id=?1 AND c.channel_id=?2;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
            if (sqlite3_step(st) == SQLITE_ROW) {
                int64_t c = sqlite3_column_int64(st, 0) + 1;
                if (c > start) start = c;
            }
        }
        sqlite3_finalize(st);
        end = now + 1;
        break;
    }
    }
    int64_t id = 0;
    char *body = NULL, version[160] = "";
    /* One made by an earlier version is answered while its rebuild waits, when
     * it has the shape clients read. */
    int found = ocd_sum_find_period(rdb, (int64_t)j->channel_id, start, end, tz, j->sum_version ? j->sum_version : "",
                                   1, &id, &body, version, sizeof version);
    if (found && !ocd_sum_body_readable(body)) { free(body); body = NULL; found = 0; }
    if (found) {
        ocd_dbres *r = sum_answer(j->conn_id, j->sum_req, OCW_SUM_OK, j->channel_id);
        if (r) {
            r->sum_id = (uint64_t)id;
            r->sum_start = start; r->sum_end = end; r->sum_tz = tz;
            r->sum_body = ocd_sum_client_body(rdb, body, (int64_t)j->channel_id, start, end);
            r->sum_version = strdup(version);
            if (!r->sum_body) r->sum_status = OCW_SUM_FAILED;
        }
        free(body);
        return r;
    }
    ocd_dbres *r = sum_answer(j->conn_id, j->sum_req, OCW_SUM_OK, j->channel_id);
    if (r) {
        r->type = OCD_RES_SUMMARY_NEED; r->sum_start = start; r->sum_end = end; r->sum_tz = tz;
        r->sum_scope = j->sum_scope;
    }
    return r;
}
