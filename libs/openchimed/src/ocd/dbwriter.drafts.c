/* The database writer (dbwriter.h): drafts (REQ-223, ARCH-101), scheduled
 * messages (REQ-224, ARCH-102) and reminders. */

#include "ocd/activity.h"
#include "ocd/dbwriter.priv.h"

/* Upsert a draft, or delete it when the body is empty. Returns the row as
 * OCD_RES_DRAFT so the net thread can fan it to the user's other devices; a
 * delete is carried as the same frame with an empty body, which is exactly what
 * the client folds as "this draft is gone". */
ocd_dbres *ocd_dbw_process_set_draft(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    /* Read access, as every other read of a conversation has it: a public
     * channel you have not joined is one you can type in (sending joins you),
     * so a draft there is yours to keep. A private channel you are not in would
     * leak its existence back to you on any other device, so that is refused.
     * Membership alone was too strict: the client writes a conversation's draft
     * on the way out, and every public channel you had only read answered
     * "you are not in that channel" as you left it.
     *
     * channel_id 0 is the UNADDRESSED case (REQ-229) and has no channel to
     * check: it belongs to nobody's conversation yet, which is the point. */
    if (j->channel_id && !ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    if (ocd_dbw_channel_is_e2e(db, j->channel_id) && j->channel_id) { r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r; }
    size_t blen = j->body_len > OCW_DRAFT_BODY_MAX ? OCW_DRAFT_BODY_MAX : j->body_len;
    /* One reading, used for the stored row and the echoed one: two calls can
     * straddle a millisecond, and a device that compares them would think the
     * copy it just received was newer than the one it wrote. */
    uint64_t now = dbw_now_ms();
    sqlite3_stmt *st = NULL;
    if (!j->channel_id) {
        /* Unaddressed: one per user, which is what the pane holds. Written as
         * delete-then-insert because the partial unique index deliberately does
         * NOT cover these rows — there is no conversation to be unique on. */
        sqlite3_prepare_v2(db, "DELETE FROM drafts WHERE user_id=? AND channel_id IS NULL;",
                           -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_step(st); sqlite3_finalize(st);
        if (blen) {
            sqlite3_prepare_v2(db,
                "INSERT INTO drafts (user_id, channel_id, thread_root, recipients, body, updated_ms) "
                "VALUES (?, NULL, 0, ?, ?, ?);", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
            sqlite3_bind_text (st, 2, j->recipients ? j->recipients : "", -1, SQLITE_TRANSIENT);
            sqlite3_bind_text (st, 3, (const char *)j->body, (int)blen, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)now);
            sqlite3_step(st); sqlite3_finalize(st);
        }
        r->type = OCD_RES_DRAFT;
        r->draft.id = (uint64_t)sqlite3_last_insert_rowid(db);
        r->draft.channel_id = 0;
        r->draft.thread_root = 0;
        r->draft.updated_ms = now;
        r->draft.recipients = strdup(j->recipients ? j->recipients : "");
        r->draft.name = strdup("");
        r->draft.body = blen ? strndup((const char *)j->body, blen) : strdup("");
        return r;
    }
    if (j->draft_name || j->draft_id) {
        /* A NAMED draft (REQ-223): a row of its own, found by its id, up to
         * OCW_MAX_NAMED_DRAFTS a conversation; the composer's is untouched. */
        uint64_t id = j->draft_id;
        if (!blen) {
            sqlite3_prepare_v2(db, "DELETE FROM drafts WHERE id=? AND user_id=? AND name<>'';", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
            sqlite3_step(st); sqlite3_finalize(st);
        } else if (id) {
            sqlite3_prepare_v2(db, "UPDATE drafts SET body=?, name=?, updated_ms=? WHERE id=? AND user_id=? AND name<>'';",
                               -1, &st, NULL);
            sqlite3_bind_text (st, 1, (const char *)j->body, (int)blen, SQLITE_TRANSIENT);
            sqlite3_bind_text (st, 2, j->draft_name && j->draft_name[0] ? j->draft_name : "Draft", -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)now);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)id);
            sqlite3_bind_int64(st, 5, (sqlite3_int64)j->user_id);
            sqlite3_step(st); sqlite3_finalize(st);
        } else {
            sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM drafts WHERE user_id=? AND channel_id=? AND thread_root=? AND name<>'';",
                               -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)j->parent_id);
            int have = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : 0;
            sqlite3_finalize(st);
            if (have >= (int)OCW_MAX_NAMED_DRAFTS) { r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_TOO_MANY_DRAFTS; return r; }
            sqlite3_prepare_v2(db,
                "INSERT INTO drafts (user_id, channel_id, thread_root, body, name, updated_ms) VALUES (?,?,?,?,?,?);",
                -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)j->parent_id);
            sqlite3_bind_text (st, 4, (const char *)j->body, (int)blen, SQLITE_TRANSIENT);
            sqlite3_bind_text (st, 5, j->draft_name[0] ? j->draft_name : "Draft", -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 6, (sqlite3_int64)now);
            sqlite3_step(st); sqlite3_finalize(st);
            id = (uint64_t)sqlite3_last_insert_rowid(db);
        }
        r->type = OCD_RES_DRAFT;
        r->draft.id          = id;
        r->draft.channel_id  = j->channel_id;
        r->draft.thread_root = j->parent_id;
        r->draft.updated_ms  = now;
        r->draft.recipients  = strdup("");
        r->draft.body = blen ? strndup((const char *)j->body, blen) : strdup("");
        r->draft.name = strdup(j->draft_name && j->draft_name[0] ? j->draft_name : "Draft");
        return r;
    }
    if (blen == 0) {
        sqlite3_prepare_v2(db,
            "DELETE FROM drafts WHERE user_id=? AND channel_id=? AND thread_root=? AND name='';",
            -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->parent_id);
        sqlite3_step(st); sqlite3_finalize(st);
    } else {
        sqlite3_prepare_v2(db,
            "INSERT INTO drafts (user_id, channel_id, thread_root, body, updated_ms) "
            "VALUES (?,?,?,?,?) "
            /* The WHERE is not decoration: migration 0031 made this a PARTIAL
             * unique index, and SQLite requires a partial index's predicate
             * repeated here or the target "does not match any PRIMARY KEY or
             * UNIQUE constraint" and every upsert fails. It did — silently, from
             * the daemon's side, which is why the integration test hung waiting
             * for a reply that was never coming rather than failing. */
            "ON CONFLICT(user_id, channel_id, thread_root) WHERE channel_id IS NOT NULL AND name = '' "
            "DO UPDATE SET body=excluded.body, updated_ms=excluded.updated_ms;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->parent_id);
        sqlite3_bind_text (st, 4, (const char *)j->body, (int)blen, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)now);
        sqlite3_step(st); sqlite3_finalize(st);
    }
    r->type = OCD_RES_DRAFT;
    r->draft.id          = (uint64_t)sqlite3_last_insert_rowid(db);
    r->draft.channel_id  = j->channel_id;
    r->draft.thread_root = j->parent_id;
    r->draft.updated_ms  = now;
    r->draft.recipients  = strdup("");
    r->draft.body = blen ? strndup((const char *)j->body, blen) : strdup("");
    r->draft.name = strdup("");
    return r;
}

/* Every draft this user holds, newest first. Bounded by OCW_MAX_DRAFTS: the cap
 * exists so one account cannot make a reply the net thread has to stream
 * without end, not because more would be meaningless. */
ocd_dbres *ocd_dbw_process_list_drafts(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    r->type = OCD_RES_DRAFTS;
    size_t cap = 16;
    r->drafts = malloc(cap * sizeof *r->drafts);
    if (!r->drafts) return r;
    sqlite3_stmt *st = NULL;
    /* Listed for the conversations the user can READ, the rule the write
     * follows (ocd_dbw_process_set_draft): a public channel whether or not they have
     * joined it, a private one only while they are in it. A draft for a private
     * channel the user has since left stays stored (ARCH-101: leaving is
     * reversible) but is not listed — "a draft for a channel you are not in is
     * simply invisible until you return". */
    sqlite3_prepare_v2(db,
        /* LEFT JOINs, and the test allows a NULL channel: an UNADDRESSED draft
         * (REQ-229) belongs to no conversation yet, so an inner join would hide
         * exactly the drafts the New Message pane depends on. */
        "SELECT d.channel_id, d.thread_root, d.body, d.updated_ms, d.id, d.recipients, d.name "
        "FROM drafts d "
        "LEFT JOIN channel_members m ON m.channel_id = d.channel_id AND m.user_id = d.user_id "
        "LEFT JOIN channels c ON c.id = d.channel_id "
        "WHERE d.user_id=? AND (d.channel_id IS NULL OR m.user_id IS NOT NULL OR c.is_public = 1) "
        "ORDER BY d.updated_ms DESC LIMIT ?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int  (st, 2, (int)OCW_MAX_DRAFTS);
    while (sqlite3_step(st) == SQLITE_ROW && r->n_drafts < OCW_MAX_DRAFTS) {
        if (r->n_drafts == cap) {
            cap *= 2;
            ocd_draft_row *g = realloc(r->drafts, cap * sizeof *g);
            if (!g) break;
            r->drafts = g;
        }
        const unsigned char *b = sqlite3_column_text(st, 2);
        const unsigned char *rc2 = sqlite3_column_text(st, 5);
        r->drafts[r->n_drafts].channel_id  = (uint64_t)sqlite3_column_int64(st, 0);
        r->drafts[r->n_drafts].thread_root = (uint64_t)sqlite3_column_int64(st, 1);
        r->drafts[r->n_drafts].body        = strdup(b ? (const char *)b : "");
        r->drafts[r->n_drafts].updated_ms  = (uint64_t)sqlite3_column_int64(st, 3);
        r->drafts[r->n_drafts].id          = (uint64_t)sqlite3_column_int64(st, 4);
        r->drafts[r->n_drafts].recipients  = strdup(rc2 ? (const char *)rc2 : "");
        {   const unsigned char *nm = sqlite3_column_text(st, 6);
            r->drafts[r->n_drafts].name = strdup(nm ? (const char *)nm : ""); }
        r->n_drafts++;
    }
    sqlite3_finalize(st);
    return r;
}

/* Load one row into `out`; 0 if it is not this user's or does not exist. */
static int sched_load(sqlite3 *db, uint64_t id, uint64_t user_id, ocd_sched_row *out) {
    sqlite3_stmt *st = NULL;
    int got = 0;
    sqlite3_prepare_v2(db,
        "SELECT id, channel_id, thread_root, send_at_ms, created_ms, state, "
        "       fail_reason, body FROM scheduled_messages WHERE id=? AND user_id=?;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)user_id);
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *stt = sqlite3_column_text(st, 5);
        const unsigned char *fr  = sqlite3_column_text(st, 6);
        const unsigned char *bd  = sqlite3_column_text(st, 7);
        out->id          = (uint64_t)sqlite3_column_int64(st, 0);
        out->channel_id  = (uint64_t)sqlite3_column_int64(st, 1);
        out->thread_root = (uint64_t)sqlite3_column_int64(st, 2);
        out->send_at_ms  = (uint64_t)sqlite3_column_int64(st, 3);
        out->created_ms  = (uint64_t)sqlite3_column_int64(st, 4);
        out->state = (stt && !strcmp((const char *)stt, "sent"))   ? OCW_SCHED_SENT :
                     (stt && !strcmp((const char *)stt, "failed")) ? OCW_SCHED_FAILED
                                                                   : OCW_SCHED_PENDING;
        out->fail_reason = strdup(fr ? (const char *)fr : "");
        out->body        = strdup(bd ? (const char *)bd : "");
        got = 1;
    }
    sqlite3_finalize(st);
    return got;
}

ocd_dbres *ocd_dbw_process_schedule(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id; r->user_id = j->user_id;
    if (!j->channel_id || !ocd_dbw_is_member(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    if (ocd_dbw_channel_is_e2e(db, j->channel_id)) { r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r; }
    /* An empty scheduled message is refused rather than stored: there is nothing
     * to deliver, and a row that fires into nothing at 09:00 is worse than a
     * refusal now. BODY_TOO_LARGE would be a lie about which end of the range
     * was wrong, so this reuses the send path's own "there is no message here"
     * refusal — INVALID_MESSAGE — added beside it. */
    if (!j->body_len) { r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_INVALID_MESSAGE; return r; }
    size_t blen = j->body_len > OCW_MAX_BODY_SIZE ? OCW_MAX_BODY_SIZE : j->body_len;
    uint64_t now = dbw_now_ms();
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT INTO scheduled_messages "
        "  (user_id, channel_id, thread_root, body, send_at_ms, created_ms, state) "
        "VALUES (?,?,?,?,?,?,'pending');", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)j->parent_id);
    sqlite3_bind_text (st, 4, (const char *)j->body, (int)blen, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)j->sched_at_ms);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)now);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }
    r->type = OCD_RES_SCHEDULED;
    r->sched.id          = (uint64_t)sqlite3_last_insert_rowid(db);
    r->sched.channel_id  = j->channel_id;
    r->sched.thread_root = j->parent_id;
    r->sched.send_at_ms  = j->sched_at_ms;
    r->sched.created_ms  = now;
    r->sched.state       = OCW_SCHED_PENDING;
    r->sched.fail_reason = strdup("");
    r->sched.body        = strndup((const char *)j->body, blen);
    return r;
}

ocd_dbres *ocd_dbw_process_list_scheduled(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id; r->user_id = j->user_id;
    r->type = OCD_RES_SCHEDULED_LIST;
    size_t cap = 16;
    r->scheds = malloc(cap * sizeof *r->scheds);
    if (!r->scheds) return r;
    sqlite3_stmt *st = NULL;
    /* Everything still waiting, plus anything that FAILED — a message that was
     * promised and could not be sent is the one thing its author must see
     * (ARCH-102). Delivered ones drop out: they are messages now. */
    sqlite3_prepare_v2(db,
        "SELECT id, channel_id, thread_root, send_at_ms, created_ms, state, fail_reason, body "
        "FROM scheduled_messages WHERE user_id=? AND state IN ('pending','failed') "
        "ORDER BY send_at_ms ASC LIMIT ?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int  (st, 2, (int)OCW_MAX_SCHEDULED);
    while (sqlite3_step(st) == SQLITE_ROW && r->n_scheds < OCW_MAX_SCHEDULED) {
        if (r->n_scheds == cap) {
            cap *= 2;
            ocd_sched_row *g = realloc(r->scheds, cap * sizeof *g);
            if (!g) break;
            r->scheds = g;
        }
        ocd_sched_row *row = &r->scheds[r->n_scheds];
        const unsigned char *stt = sqlite3_column_text(st, 5);
        const unsigned char *fr  = sqlite3_column_text(st, 6);
        const unsigned char *bd  = sqlite3_column_text(st, 7);
        row->id          = (uint64_t)sqlite3_column_int64(st, 0);
        row->channel_id  = (uint64_t)sqlite3_column_int64(st, 1);
        row->thread_root = (uint64_t)sqlite3_column_int64(st, 2);
        row->send_at_ms  = (uint64_t)sqlite3_column_int64(st, 3);
        row->created_ms  = (uint64_t)sqlite3_column_int64(st, 4);
        row->state = (stt && !strcmp((const char *)stt, "failed")) ? OCW_SCHED_FAILED
                                                                  : OCW_SCHED_PENDING;
        row->fail_reason = strdup(fr ? (const char *)fr : "");
        row->body        = strdup(bd ? (const char *)bd : "");
        r->n_scheds++;
    }
    sqlite3_finalize(st);
    return r;
}

ocd_dbres *ocd_dbw_process_cancel_scheduled(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id; r->user_id = j->user_id;
    ocd_sched_row row = {0};
    if (!sched_load(db, j->message_id, j->user_id, &row)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r;
    }
    free(row.fail_reason); free(row.body);
    sqlite3_stmt *st = NULL;
    /* Only a message that has not gone: cancelling one already delivered is a
     * request to unsend, which is REQ-058's territory and not this op's. */
    sqlite3_prepare_v2(db,
        "DELETE FROM scheduled_messages WHERE id=? AND user_id=? AND state<>'sent';",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_step(st); sqlite3_finalize(st);
    r->type = OCD_RES_SCHEDULED;
    r->sched.id = j->message_id;
    r->sched.state = OCW_SCHED_GONE;      /* the client drops it on this */
    r->sched.fail_reason = strdup("");
    r->sched.body = strdup("");
    return r;
}

ocd_dbres *ocd_dbw_process_update_scheduled(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id; r->user_id = j->user_id;
    ocd_sched_row row = {0};
    if (!sched_load(db, j->message_id, j->user_id, &row) || row.state == OCW_SCHED_SENT) {
        free(row.fail_reason); free(row.body);
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r;
    }
    size_t blen = j->body_len > OCW_MAX_BODY_SIZE ? OCW_MAX_BODY_SIZE : j->body_len;
    sqlite3_stmt *st = NULL;
    /* Editing a FAILED one puts it back in the queue: the author has just fixed
     * whatever the reason said, and making them cancel and retype would be a
     * punishment for the daemon's report. */
    sqlite3_prepare_v2(db,
        "UPDATE scheduled_messages SET body=?, send_at_ms=?, state='pending', "
        "  fail_reason=NULL WHERE id=? AND user_id=?;", -1, &st, NULL);
    sqlite3_bind_text (st, 1, blen ? (const char *)j->body : row.body, blen ? (int)blen : -1,
                       SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)(j->sched_at_ms ? j->sched_at_ms : row.send_at_ms));
    sqlite3_bind_int64(st, 3, (sqlite3_int64)j->message_id);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)j->user_id);
    sqlite3_step(st); sqlite3_finalize(st);
    free(row.fail_reason); free(row.body);
    r->type = OCD_RES_SCHEDULED;
    if (!sched_load(db, j->message_id, j->user_id, &r->sched)) {
        r->sched.fail_reason = strdup(""); r->sched.body = strdup("");
    }
    return r;
}

/* Reminders come due (REQ-283): every saved item whose time has passed and
 * that has not fired, still the owner's to read, is marked fired and answered
 * as one OCD_RES_REMINDER_DUE each, for the owner's connections and push. Run on
 * the scheduled-message tick, so a reminder lands within that tick of its
 * time. A batch at a time; the rest on the next tick. */
/* The earliest time `sql` (one integer column) gives, 0 for none: when the
 * timed work it reads is next due, for the activity (activity.h). */
static uint64_t earliest(sqlite3 *db, const char *sql) {
    sqlite3_stmt *st = NULL;
    uint64_t at = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW &&
        sqlite3_column_type(st, 0) != SQLITE_NULL)
        at = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return at;
}

/* The next reminder of any kind -- a saved item's, a to-do's, a person's or a
 * channel's -- each as its own firing reads it. */
static void publish_next_reminder(sqlite3 *db) {
    if (!ocd_activity_on()) return;
    static const char *const SQL[] = {
        "SELECT MIN(remind_at_ms) FROM saved_items WHERE remind_at_ms IS NOT NULL AND reminded_at_ms IS NULL "
        "AND done_at_ms IS NULL;",
        "SELECT MIN(remind_at_ms) FROM todo_items WHERE remind_at_ms IS NOT NULL AND reminded_at_ms IS NULL "
        "AND done_at_ms IS NULL;",
        "SELECT MIN(next_at_ms) FROM reminders;",
    };
    uint64_t next = 0;
    for (size_t k = 0; k < sizeof SQL / sizeof SQL[0]; k++) {
        uint64_t at = earliest(db, SQL[k]);
        if (at && (!next || at < next)) next = at;
    }
    ocd_activity_wake_at(OCD_WAKE_REMINDERS, next);
}

ocd_dbres *ocd_dbw_process_fire_reminders(sqlite3 *db, const ocd_job *j) {
    (void)j;
    uint64_t now = dbw_now_ms();
    ocd_dbres *head = NULL, **tail = &head;
    sqlite3_stmt *st = NULL;
    sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
    if (sqlite3_prepare_v2(db,
            "SELECT s.user_id, s.message_id, m.channel_id, s.created_at_ms, s.remind_at_ms "
            "  FROM saved_items s JOIN messages m ON m.id = s.message_id "
            " WHERE s.remind_at_ms IS NOT NULL AND s.reminded_at_ms IS NULL AND s.remind_at_ms <= ?1 "
            "   AND s.done_at_ms IS NULL "                 /* checked off: it does not fire */
            "   AND m.deleted_at_ms IS NULL "
            "   AND EXISTS(SELECT 1 FROM channel_members cm "
            "               WHERE cm.channel_id = m.channel_id AND cm.user_id = s.user_id) "
            " ORDER BY s.remind_at_ms LIMIT 64;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)now);
        while (sqlite3_step(st) == SQLITE_ROW) {
            ocd_dbres *r = calloc(1, sizeof *r);
            if (!r) break;
            r->type = OCD_RES_REMINDER_DUE;
            r->user_id    = (uint64_t)sqlite3_column_int64(st, 0);
            r->message_id = (uint64_t)sqlite3_column_int64(st, 1);
            r->channel_id = (uint64_t)sqlite3_column_int64(st, 2);
            r->saved_at   = (uint64_t)sqlite3_column_int64(st, 3);
            r->remind_at  = (uint64_t)sqlite3_column_int64(st, 4);
            r->server_time = now;
            *tail = r; tail = &r->next;
        }
        sqlite3_finalize(st);
    }
    /* And to-do items' reminders (REQ-283), not done, as one each. */
    if (sqlite3_prepare_v2(db,
            "SELECT user_id, id, text, remind_at_ms FROM todo_items "
            " WHERE remind_at_ms IS NOT NULL AND reminded_at_ms IS NULL AND remind_at_ms <= ?1 AND done_at_ms IS NULL "
            " ORDER BY remind_at_ms LIMIT 64;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)now);
        while (sqlite3_step(st) == SQLITE_ROW) {
            ocd_dbres *r = calloc(1, sizeof *r);
            if (!r) break;
            r->type = OCD_RES_REMINDER_DUE;
            r->todo_reminder = 1;
            r->user_id    = (uint64_t)sqlite3_column_int64(st, 0);
            r->message_id = (uint64_t)sqlite3_column_int64(st, 1);
            const unsigned char *tx = sqlite3_column_text(st, 2);
            r->todo_text  = strdup(tx ? (const char *)tx : "");
            r->remind_at  = (uint64_t)sqlite3_column_int64(st, 3);
            r->server_time = now;
            *tail = r; tail = &r->next;
        }
        sqlite3_finalize(st);
    }
    for (ocd_dbres *r = head; r; r = r->next) {
        if (r->todo_reminder) {
            if (sqlite3_prepare_v2(db, "UPDATE todo_items SET reminded_at_ms=?2 WHERE id=?1;", -1, &st, NULL) != SQLITE_OK) break;
            sqlite3_bind_int64(st, 1, (sqlite3_int64)r->message_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)now);
            sqlite3_step(st); sqlite3_finalize(st);
            continue;
        }
        if (sqlite3_prepare_v2(db, "UPDATE saved_items SET reminded_at_ms=?3 WHERE user_id=?1 AND message_id=?2;",
                               -1, &st, NULL) != SQLITE_OK) break;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)r->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)r->message_id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)now);
        sqlite3_step(st); sqlite3_finalize(st);
    }
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    /* Reminders for people and channels (REQ-283), each posted by the
     * workspace's own sender in a transaction of its own. */
    ocd_dbw_fire_due_reminders(db, now, &tail);
    publish_next_reminder(db);
    if (!head) {                                /* nothing due: a benign no-op */
        head = calloc(1, sizeof *head);
        if (head) head->type = OCD_RES_REMINDER_DUE;
    }
    return head;
}

/* The sweep, ONE due message per job. Delivery is literally `ocd_dbw_process_send`, and
 * the result is handed back UNCHANGED — so the net thread broadcasts it, pushes
 * it and acks it through the same code a typed message uses, without knowing it
 * was scheduled. That is ARCH-102's "the ordinary send path" taken at its word
 * rather than reimplemented beside it.
 *
 * One at a time because the result IS the send: the netloop raises another job
 * as soon as one fires (see maybe_fire_scheduled), so a backlog drains at queue
 * speed rather than one per tick. */
ocd_dbres *ocd_dbw_process_fire_scheduled(sqlite3 *db, const ocd_job *j) {
    (void)j;
    uint64_t id = 0, uid = 0, cid = 0, root = 0;
    char *body = NULL;
    uint64_t now = dbw_now_ms();
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT id, user_id, channel_id, thread_root, body FROM scheduled_messages "
        "WHERE state='pending' AND send_at_ms <= ? ORDER BY send_at_ms LIMIT 1;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)now);
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *b = sqlite3_column_text(st, 4);
        id   = (uint64_t)sqlite3_column_int64(st, 0);
        uid  = (uint64_t)sqlite3_column_int64(st, 1);
        cid  = (uint64_t)sqlite3_column_int64(st, 2);
        root = (uint64_t)sqlite3_column_int64(st, 3);
        body = strdup(b ? (const char *)b : "");
    }
    sqlite3_finalize(st);
    if (!id) {                                  /* nothing due: a benign no-op */
        if (ocd_activity_on())
            ocd_activity_wake_at(OCD_WAKE_SCHEDULED,
                                 earliest(db, "SELECT MIN(send_at_ms) FROM scheduled_messages WHERE state='pending';"));
        ocd_dbres *idle = calloc(1, sizeof *idle);
        if (idle) idle->type = OCD_RES_SCHED_FIRED;
        free(body);
        return idle;
    }

    /* The two ways a promise can no longer be kept (ARCH-102), both reported
     * rather than silently dropped or forced through a read-only channel. */
    const char *fail = NULL;
    if (!ocd_dbw_is_member(db, cid, uid)) fail = "you are no longer in that conversation";
    else {
        sqlite3_stmt *cs = NULL;
        int archived = 0;
        /* `archived_at_ms`, not `archived`: REQ-035 stores WHEN, and non-NULL is
         * the flag (migration 0026). Named wrongly here at first, which prepared
         * a statement that never stepped and left every channel looking open —
         * the failure was silent, and only visible because the test asserted
         * the specific REASON rather than merely that it failed. */
        sqlite3_prepare_v2(db, "SELECT archived_at_ms IS NOT NULL FROM channels WHERE id=?;",
                           -1, &cs, NULL);
        sqlite3_bind_int64(cs, 1, (sqlite3_int64)cid);
        if (sqlite3_step(cs) == SQLITE_ROW) archived = sqlite3_column_int(cs, 0);
        sqlite3_finalize(cs);
        if (archived) fail = "that channel was archived before it could be sent";
    }
    if (fail) {
        sqlite3_prepare_v2(db,
            "UPDATE scheduled_messages SET state='failed', fail_reason=? WHERE id=?;",
            -1, &st, NULL);
        sqlite3_bind_text (st, 1, fail, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)id);
        sqlite3_step(st); sqlite3_finalize(st);
        free(body);
        ocd_dbres *failed = calloc(1, sizeof *failed);
        /* the author sees it on next list; its id says one was handled, so the
         * sweep goes straight on to the next due one instead of waiting a tick */
        if (failed) { failed->type = OCD_RES_SCHED_FIRED; failed->sched.id = id; }
        return failed;
    }

    ocd_job sj;
    memset(&sj, 0, sizeof sj);
    /* A reply is a different send: ocd_dbw_process_send does not read parent_id, so a
     * scheduled thread reply went out as a channel message. It takes the reply
     * path, which also fans it out as a THREAD_REPLY rather than to the main
     * scroll (REQ-060). */
    sj.type = root ? OCD_JOB_SEND_REPLY : OCD_JOB_SEND;
    sj.conn_id = 0;                    /* nobody is waiting for an ack */
    sj.user_id = uid;
    sj.channel_id = cid;
    sj.parent_id = root;
    sj.body = (uint8_t *)body;
    sj.body_len = body ? strlen(body) : 0;
    /* The token is minted HERE (REQ-093, ARCH-102): it identifies a send
     * attempt, and the client's belonged to the scheduling request. Derived
     * from the row id, so a row swept twice deduplicates instead of double
     * posting — which is exactly what idempotency is for. */
    memcpy(sj.idem, "sched", 5);
    memcpy(sj.idem + 5, &id, sizeof id);
    ocd_dbres *sent = root ? ocd_dbw_process_send_reply(db, &sj) : ocd_dbw_process_send(db, &sj);
    int ok = sent && (sent->type == OCD_RES_SEND_OK || sent->type == OCD_RES_REPLY_OK);
    /* The one failure a reply adds: the message it answers is gone. Named, like
     * the two above, because a promise not kept is owed a reason. */
    const char *why = (sent && sent->type == OCD_RES_REPLY_ERR && sent->err_code == OCW_ERR_UNKNOWN_MESSAGE)
                    ? "the message it replies to was deleted"
                    : "the server could not deliver it";
    sqlite3_prepare_v2(db, ok
        ? "UPDATE scheduled_messages SET state='sent', message_id=? WHERE id=?;"
        : "UPDATE scheduled_messages SET state='failed', message_id=?, "
          "  fail_reason=? WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)(ok ? sent->message_id : 0));
    if (ok) sqlite3_bind_int64(st, 2, (sqlite3_int64)id);
    else  { sqlite3_bind_text(st, 2, why, -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)id); }
    sqlite3_step(st); sqlite3_finalize(st);
    free(body);
    if (ok) return sent;               /* handed back UNCHANGED — see the note above */
    /* Not delivered: marked failed above. Its id says one was handled, as for the
     * two failures before the send, so the messages due behind it are not held
     * back a tick each; nobody waits for the send's own error. */
    if (sent) ocd_dbres_free(sent);
    ocd_dbres *none = calloc(1, sizeof *none);
    if (none) { none->type = OCD_RES_SCHED_FIRED; none->sched.id = id; }
    return none;
}
