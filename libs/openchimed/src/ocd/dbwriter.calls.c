/* The database writer (dbwriter.h): calls -- their record, history, log and
 * transcript, and recordings (CALLS.md). */

#include "ocd/dbwriter.priv.h"

/* Strings a page is built from, kept until it is encoded. */
typedef struct { char **v; size_t n, cap; } str_arena;

static const char *const CALL_EVENT_KINDS[] = {
    NULL, "camera_on", "camera_off", "share_on", "share_off", "record_on", "record_off", "subject"
};

void ocd_job_free(ocd_job *j) { ocd_dbw_job_free(j); }

/* An account that exists and is not disabled: someone a call can invite. */
static int user_is_active(sqlite3 *db, uint64_t user_id) {
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE id=? AND disabled=0;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)user_id);
        ok = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return ok;
}

/* Who of the people named may be invited to a call (CALLS.md §1): an account
 * that is on and is not a visitor. Whether the asker is in the call, and the
 * cap, are the net thread's, which holds the call. Read (query connection). */
ocd_dbres *ocd_dbw_process_call_auth(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    r->call_op = j->call_op;
    r->call_id = j->call_id;
    r->type = OCD_RES_CALL_AUTH;
    if (j->n_call_uids) {
        r->call_uids = malloc(j->n_call_uids * sizeof *r->call_uids);
        for (uint16_t i = 0; r->call_uids && i < j->n_call_uids; i++) {
            uint64_t u = j->call_uids[i];
            if (u && u != j->user_id && user_is_active(db, u) && !ocd_dbw_user_is_visitor(db, u))
                r->call_uids[r->n_call_uids++] = u;
        }
    }
    return r;
}

/* One statement with up to four integer binds and an optional text one, run
 * to its end; 0 when it did. */
int ocd_dbw_call_exec(sqlite3 *db, const char *sql, int n, const sqlite3_int64 *v,
                     int text_at, const char *text) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); return -1; }
    for (int i = 0; i < n; i++) sqlite3_bind_int64(st, i + 1, v[i]);
    if (text_at) sqlite3_bind_text(st, text_at, text ? text : "", -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? 0 : -1;
}

/* What a call's message in its conversation says (CALLS.md §1), so it reads
 * sensibly anywhere -- in a client that draws it as the call, and in one that
 * shows only the body: "alice started a call: Q3 pricing review", and once it
 * is over, how long it lasted. Heap, or NULL. */
static char *call_message_text(sqlite3 *db, uint64_t call) {
    sqlite3_stmt *st = NULL;
    char *out = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT c.subject, c.started_at_ms, c.ended_at_ms, COALESCE(NULLIF(u.display_name,''), 'Someone')"
            "  FROM calls c LEFT JOIN users u ON u.id = c.starter WHERE c.id = ?1;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return NULL;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)call);
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *subject = (const char *)sqlite3_column_text(st, 0);
        const char *who = (const char *)sqlite3_column_text(st, 3);
        char len[48] = "";
        if (sqlite3_column_type(st, 2) != SQLITE_NULL) {
            uint64_t ms = (uint64_t)(sqlite3_column_int64(st, 2) - sqlite3_column_int64(st, 1));
            uint64_t min = ms / 60000;
            if (min == 0)      snprintf(len, sizeof len, " (ended after less than a minute)");
            else if (min == 1) snprintf(len, sizeof len, " (ended after 1 minute)");
            else               snprintf(len, sizeof len, " (ended after %llu minutes)", (unsigned long long)min);
        }
        size_t n = strlen(who ? who : "") + strlen(subject ? subject : "") + strlen(len) + 32;
        if ((out = malloc(n)) != NULL)
            snprintf(out, n, "%s started a call: %s%s", who ? who : "", subject ? subject : "", len);
    }
    sqlite3_finalize(st);
    return out;
}

/* The call's message, brought up to date with the call (a rename, the end):
 * its body rewritten in place -- it is the daemon's, so this is not an edit
 * anyone made -- and answered as OCD_RES_CALL_EVENT for the conversation's
 * members, or NULL when the call left no message. */
ocd_dbres *ocd_dbw_call_message_refresh(sqlite3 *db, uint64_t call) {
    sqlite3_stmt *st = NULL;
    uint64_t mid = 0, ch = 0, author = 0, at = 0;
    if (sqlite3_prepare_v2(db, "SELECT id, channel_id, author_id, created_at_ms FROM messages "
                               "WHERE call_id = ?1 AND kind = 1 AND deleted_at_ms IS NULL LIMIT 1;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)call);
        if (sqlite3_step(st) == SQLITE_ROW) {
            mid = (uint64_t)sqlite3_column_int64(st, 0);
            ch = (uint64_t)sqlite3_column_int64(st, 1);
            author = (uint64_t)sqlite3_column_int64(st, 2);
            at = (uint64_t)sqlite3_column_int64(st, 3);
        }
    }
    sqlite3_finalize(st);
    if (!mid) return NULL;
    char *text = call_message_text(db, call);
    if (!text) return NULL;
    sqlite3_int64 v[1] = { (sqlite3_int64)mid };
    if (ocd_dbw_call_exec(db, "UPDATE messages SET body = ?2 WHERE id = ?1;", 1, v, 2, text) != 0) { free(text); return NULL; }
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) { free(text); return NULL; }
    r->type = OCD_RES_CALL_EVENT;
    r->message_id = mid;
    r->channel_id = ch;
    r->author_id = author;
    r->server_time = at;
    r->call_id = call;
    r->body = (uint8_t *)text;
    r->body_len = strlen(text);
    /* Not an action, said as every live message frame says it (ARCH-115). */
    ocd_dbw_append_action(db, r, mid, ch, 1);
    ocd_dbw_load_members(db, ch, r);
    return r;
}

/* Invite `uid` to `call`, asked by `by`, unless already asked. */
static void call_row_invite(sqlite3 *db, uint64_t call, uint64_t uid, uint64_t by, uint64_t ts) {
    sqlite3_int64 v[4] = { (sqlite3_int64)call, (sqlite3_int64)uid, (sqlite3_int64)by, (sqlite3_int64)ts };
    ocd_dbw_call_exec(db, "INSERT OR IGNORE INTO call_invitees(call_id, user_id, invited_by, invited_at_ms) "
                  "VALUES(?1, ?2, ?3, ?4);", 4, v, 0, NULL);
}

/* A call begins (CALLS.md §1): its row, and its invitees -- the starter first,
 * then each person named who has an account that is on, is not a visitor and
 * is not the starter. A call started from a conversation needs the starter to
 * be able to read it; who else is in it does not matter, since the call is not
 * the conversation's. The subject is checked by the net thread as it is here:
 * one that is blank or too long is refused. Write. */
ocd_dbres *ocd_dbw_process_call_start(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    r->channel_id = j->channel_id;
    r->gen = j->gen;
    memcpy(r->call_key, j->call_key, sizeof r->call_key);
    r->call_codecs = j->call_codecs;
    r->type = OCD_RES_CALL_ERR;
    size_t sl = j->call_subject ? strlen(j->call_subject) : 0;
    int blank = 1;
    for (size_t i = 0; i < sl; i++) if (!isspace((unsigned char)j->call_subject[i])) blank = 0;
    if (blank || sl > OCW_CALL_SUBJECT_MAX) { r->err_code = OCW_ERR_CALL_SUBJECT; return r; }
    if (j->channel_id && !ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        r->err_code = OCW_ERR_NOT_A_MEMBER;
        return r;
    }
    /* From a thread (REQ-304): its root, a top-level message of that
     * conversation and not deleted; anything else is no thread to call from. */
    if (j->parent_id) {
        sqlite3_stmt *rs = NULL;
        int root_ok = 0;
        if (sqlite3_prepare_v2(db, "SELECT 1 FROM messages WHERE id=?1 AND channel_id=?2 AND parent_id IS NULL "
                                   "AND deleted_at_ms IS NULL;", -1, &rs, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(rs, 1, (sqlite3_int64)j->parent_id);
            sqlite3_bind_int64(rs, 2, (sqlite3_int64)j->channel_id);
            root_ok = sqlite3_step(rs) == SQLITE_ROW;
        }
        sqlite3_finalize(rs);
        if (!root_ok) { r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r; }
    }

    /* A channel may keep starting calls from it to some, or to nobody (REQ-301). */
    if (j->channel_id && !ocd_dbw_may_call(db, j->channel_id, j->user_id)) {
        r->err_code = OCW_ERR_CALLS_RESTRICTED;
        return r;
    }
    r->err_code = OCW_ERR_INTERNAL;
    uint64_t ts = dbw_now_ms();
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) return r;
    sqlite3_stmt *st = NULL;
    int ok = sqlite3_prepare_v2(db,
        "INSERT INTO calls(subject, starter, from_channel, started_at_ms) VALUES(?1, ?2, ?3, ?4);",
        -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_text (st, 1, j->call_subject, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
        if (j->channel_id) sqlite3_bind_int64(st, 3, (sqlite3_int64)j->channel_id);
        else               sqlite3_bind_null (st, 3);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)ts);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    uint64_t call = ok ? (uint64_t)sqlite3_last_insert_rowid(db) : 0;
    /* The call's chat: a conversation of its own, a DM in kind, marked with
     * its call, whose members are the call's invitees (SCHEMA.md §3bz). */
    uint64_t chat = 0;
    if (ok) {
        sqlite3_stmt *cs = NULL;
        ok = sqlite3_prepare_v2(db, "INSERT INTO channels(kind, is_public, created_at_ms, call_id) VALUES('dm', 0, ?1, ?2);",
                                -1, &cs, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_int64(cs, 1, (sqlite3_int64)ts);
            sqlite3_bind_int64(cs, 2, (sqlite3_int64)call);
            ok = sqlite3_step(cs) == SQLITE_DONE;
        }
        sqlite3_finalize(cs);
        if (ok) chat = (uint64_t)sqlite3_last_insert_rowid(db);
    }
    if (ok) {
        call_row_invite(db, call, j->user_id, j->user_id, ts);
        ocd_dbw_membership_sync(db, chat, j->user_id, 1);
        if (j->n_call_uids) r->call_uids = malloc(j->n_call_uids * sizeof *r->call_uids);
        for (uint16_t i = 0; r->call_uids && i < j->n_call_uids; i++) {
            uint64_t u = j->call_uids[i];
            int dup = 0;
            for (size_t k = 0; k < r->n_call_uids; k++) if (r->call_uids[k] == u) dup = 1;
            if (dup || !u || u == j->user_id || !user_is_active(db, u) || ocd_dbw_user_is_visitor(db, u)) continue;
            call_row_invite(db, call, u, j->user_id, ts);
            ocd_dbw_membership_sync(db, chat, u, 1);
            r->call_uids[r->n_call_uids++] = u;
        }
    }
    /* Started from a conversation: one message there about it, which is all
     * the conversation gets. It notifies nobody -- the invitation does that,
     * and only for those asked. */
    char *text = ok && j->channel_id ? call_message_text(db, call) : NULL;
    if (ok && j->channel_id) {
        st = NULL;
        ok = text && sqlite3_prepare_v2(db,
            "INSERT INTO messages(channel_id, author_id, body, created_at_ms, kind, call_id, parent_id) "
            "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7);",
            -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
            sqlite3_bind_text (st, 3, text, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)ts);
            sqlite3_bind_int  (st, 5, (int)OCW_MSG_KIND_CALL);
            sqlite3_bind_int64(st, 6, (sqlite3_int64)call);
            if (j->parent_id) sqlite3_bind_int64(st, 7, (sqlite3_int64)j->parent_id);   /* a reply in that thread */
            else              sqlite3_bind_null (st, 7);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
        if (ok) r->message_id = (uint64_t)sqlite3_last_insert_rowid(db);
    }
    if (!ok || sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        free(r->call_uids); r->call_uids = NULL; r->n_call_uids = 0;
        free(text);
        r->message_id = 0;
        return r;
    }
    r->type = OCD_RES_CALL_STARTED;
    r->err_code = 0;
    r->call_id = call;
    r->call_chat = chat;
    r->call_subject = strdup(j->call_subject);
    r->server_time = ts;
    if (r->message_id) {
        r->author_id = j->user_id;
        r->body = (uint8_t *)text;
        r->body_len = strlen(text);
        text = NULL;
        /* A call message is never an action, and says so like every live
         * message frame does (ARCH-115). */
        ocd_dbw_append_action(db, r, r->message_id, j->channel_id, 1);
        ocd_dbw_load_members(db, j->channel_id, r);
        if (j->parent_id) {   /* a reply: its thread, and how many replies it has now */
            r->parent_id = j->parent_id;
            sqlite3_stmt *cs = NULL;
            if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM messages WHERE parent_id=?1 AND deleted_at_ms IS NULL;",
                                   -1, &cs, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(cs, 1, (sqlite3_int64)j->parent_id);
                if (sqlite3_step(cs) == SQLITE_ROW) r->reply_count = (uint32_t)sqlite3_column_int(cs, 0);
            }
            sqlite3_finalize(cs);
        }
    }
    free(text);
    return r;
}

/* One change to a call's record, as the net thread makes it: a stay opened
 * or closed, people asked, an invitation declined, an event on the timeline,
 * a new subject, the end. Write, fire and forget -- except that a new subject
 * or the end changes the message the call left in its conversation, which is
 * answered for its members (OCD_RES_CALL_EVENT). */
ocd_dbres *ocd_dbw_process_call_log(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = 0;
    r->type = OCD_RES_OK;
    uint64_t ts = dbw_now_ms();
    sqlite3_int64 v[4] = { (sqlite3_int64)j->call_id, (sqlite3_int64)j->user_id, (sqlite3_int64)ts, 0 };
    switch (j->call_log) {
    case OCD_CALL_LOG_JOIN:
        ocd_dbw_call_exec(db, "INSERT INTO call_participants(call_id, user_id, joined_at_ms) VALUES(?1, ?2, ?3);",
                  3, v, 0, NULL);
        break;
    case OCD_CALL_LOG_LEAVE:
        ocd_dbw_call_exec(db, "UPDATE call_participants SET left_at_ms=?3 "
                      "WHERE call_id=?1 AND user_id=?2 AND left_at_ms IS NULL;", 3, v, 0, NULL);
        break;
    case OCD_CALL_LOG_INVITE: {
        /* Asked to the call, and so a member of its chat. */
        uint64_t chat = 0;
        sqlite3_stmt *cs = NULL;
        if (sqlite3_prepare_v2(db, "SELECT id FROM channels WHERE call_id=?1;", -1, &cs, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(cs, 1, (sqlite3_int64)j->call_id);
            if (sqlite3_step(cs) == SQLITE_ROW) chat = (uint64_t)sqlite3_column_int64(cs, 0);
        }
        sqlite3_finalize(cs);
        for (uint16_t i = 0; i < j->n_call_uids; i++) {
            call_row_invite(db, j->call_id, j->call_uids[i], j->user_id, ts);
            if (chat) ocd_dbw_membership_sync(db, chat, j->call_uids[i], 1);
        }
        break;
    }
    case OCD_CALL_LOG_DECLINE:
        ocd_dbw_call_exec(db, "UPDATE call_invitees SET declined_at_ms=?3 "
                      "WHERE call_id=?1 AND user_id=?2 AND declined_at_ms IS NULL;", 3, v, 0, NULL);
        break;
    case OCD_CALL_LOG_SUBJECT: {
        ocd_dbw_call_exec(db, "UPDATE calls SET subject=?4 WHERE id=?1;", 1, v, 4, j->call_subject);
        ocd_dbw_call_exec(db, "INSERT INTO call_events(call_id, at_ms, user_id, kind, detail) "
                      "VALUES(?1, ?3, ?2, 'subject', ?4);", 3, v, 4, j->call_subject);
        ocd_dbres *m = ocd_dbw_call_message_refresh(db, j->call_id);
        if (m) { free(r); return m; }
        break;
    }
    case OCD_CALL_LOG_EVENT:
        if (j->call_event >= 1 && j->call_event < sizeof CALL_EVENT_KINDS / sizeof CALL_EVENT_KINDS[0])
            ocd_dbw_call_exec(db, "INSERT INTO call_events(call_id, at_ms, user_id, kind) VALUES(?1, ?3, ?2, ?4);",
                      3, v, 4, CALL_EVENT_KINDS[j->call_event]);
        break;
    case OCD_CALL_LOG_END: {
        static const char *const why[] = { "left", "ended", "stopped" };
        sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
        ocd_dbw_call_exec(db, "UPDATE call_participants SET left_at_ms=?3 WHERE call_id=?1 AND left_at_ms IS NULL;",
                  3, v, 0, NULL);
        ocd_dbw_call_exec(db, "UPDATE calls SET ended_at_ms=?3, end_reason=?4 WHERE id=?1 AND ended_at_ms IS NULL;",
                  3, v, 4, why[j->call_reason <= OCD_CALL_END_STOPPED ? j->call_reason : 0]);
        if (sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        ocd_dbres *m = ocd_dbw_call_message_refresh(db, j->call_id);
        if (m) { free(r); return m; }
        break;
    }
    default: break;
    }
    return r;
}

/* Whether `uid` was asked to `call` -- the starter included -- the one test of
 * who may see a call, its page, chat, recording and transcript (CALLS.md §1). */
static int call_invitee(sqlite3 *db, uint64_t call, uint64_t uid) {
    sqlite3_stmt *st = NULL;
    int yes = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM call_invitees WHERE call_id=?1 AND user_id=?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)call);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)uid);
        yes = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return yes;
}

static uint8_t call_end_wire(const unsigned char *why) {
    if (!why) return OCW_CALL_RUNNING;
    if (!strcmp((const char *)why, "ended"))   return OCW_CALL_ENDED_ALL;
    if (!strcmp((const char *)why, "stopped")) return OCW_CALL_ENDED_STOPPED;
    return OCW_CALL_ENDED_LEFT;
}

static uint8_t call_event_wire(const unsigned char *kind) {
    for (uint8_t k = 1; kind && k < sizeof CALL_EVENT_KINDS / sizeof CALL_EVENT_KINDS[0]; k++)
        if (!strcmp((const char *)kind, CALL_EVENT_KINDS[k])) return k;
    return 0;
}

static ocw_slice arena_keep(str_arena *a, const unsigned char *t) {
    char *d = strdup(t ? (const char *)t : "");
    if (d && a->n == a->cap) {
        size_t cap = a->cap ? a->cap * 2 : 64;
        char **g = realloc(a->v, cap * sizeof *g);
        if (!g) { free(d); d = NULL; } else { a->v = g; a->cap = cap; }
    }
    if (!d) return ocw_slice_str("");
    a->v[a->n++] = d;
    return ocw_slice_str(d);
}

/* The answer, encoded here whole, into r->frame. */
static void call_frame_take(ocd_dbres *r, const uint8_t *buf, size_t len) {
    if ((r->frame = malloc(len)) != NULL) { memcpy(r->frame, buf, len); r->frame_len = len; }
}

/* Calls home's history (CALLS.md §1): the calls this user was asked to, newest
 * first, as they saw them -- running and asked, taken part in, missed,
 * declined. Read. */
ocd_dbres *ocd_dbw_process_call_history(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_CALL_FRAME;
    unsigned lim = j->call_limit && j->call_limit <= OCW_CALL_HISTORY_PAGE ? j->call_limit : OCW_CALL_HISTORY_PAGE;
    sqlite3_stmt *st = NULL;
    ocw_call_hist_entry ents[OCW_CALL_HISTORY_PAGE];
    char *subj[OCW_CALL_HISTORY_PAGE];
    uint16_t n = 0;
    uint8_t more = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT c.id, c.subject, c.starter, c.started_at_ms, COALESCE(c.ended_at_ms,0), c.end_reason,"
            "       COALESCE(c.from_channel,0), COALESCE((SELECT ch.id FROM channels ch WHERE ch.call_id=c.id),0),"
            "       (SELECT COUNT(DISTINCT p.user_id) FROM call_participants p WHERE p.call_id=c.id),"
            "       EXISTS(SELECT 1 FROM call_participants p WHERE p.call_id=c.id AND p.user_id=?1),"
            "       i.declined_at_ms IS NOT NULL,"
            "       EXISTS(SELECT 1 FROM call_recordings cr WHERE cr.call_id=c.id AND cr.state='ready'),"
            "       EXISTS(SELECT 1 FROM call_transcripts t WHERE t.call_id=c.id)"
            "  FROM call_invitees i JOIN calls c ON c.id = i.call_id"
            " WHERE i.user_id=?1 AND (?2 = 0 OR c.started_at_ms < ?2)"
            " ORDER BY c.started_at_ms DESC, c.id DESC LIMIT ?3;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->call_before_ms);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)lim + 1);
        while (sqlite3_step(st) == SQLITE_ROW) {
            if (n == lim) { more = 1; break; }
            ocw_call_hist_entry *e = &ents[n];
            memset(e, 0, sizeof *e);
            e->call_id = (uint64_t)sqlite3_column_int64(st, 0);
            const char *t = (const char *)sqlite3_column_text(st, 1);
            subj[n] = strdup(t ? t : "");
            e->subject = ocw_slice_str(subj[n] ? subj[n] : "");
            e->starter = (uint64_t)sqlite3_column_int64(st, 2);
            e->started_at = (uint64_t)sqlite3_column_int64(st, 3);
            e->ended_at = (uint64_t)sqlite3_column_int64(st, 4);
            e->end_reason = sqlite3_column_type(st, 5) == SQLITE_NULL ? OCW_CALL_RUNNING
                                                                       : call_end_wire(sqlite3_column_text(st, 5));
            e->from_channel = (uint64_t)sqlite3_column_int64(st, 6);
            e->chat_channel = (uint64_t)sqlite3_column_int64(st, 7);
            e->n_people = (uint16_t)sqlite3_column_int(st, 8);
            int joined = sqlite3_column_int(st, 9), declined = sqlite3_column_int(st, 10);
            int mine = e->starter == j->user_id, over = e->ended_at != 0;
            e->flags = (uint8_t)((joined ? OCW_CALL_HIST_JOINED : 0) |
                                 (declined ? OCW_CALL_HIST_DECLINED : 0) |
                                 (!joined && !declined && !mine && over ? OCW_CALL_HIST_MISSED : 0) |
                                 (!joined && !declined && !mine && !over ? OCW_CALL_HIST_PENDING : 0) |
                                 (sqlite3_column_int(st, 11) ? OCW_CALL_HIST_RECORDING : 0) |
                                 (sqlite3_column_int(st, 12) ? OCW_CALL_HIST_TRANSCRIPT : 0));
            n++;
        }
    }
    sqlite3_finalize(st);
    /* Each row's faces: who took part, in the order they first joined. */
    st = NULL;
    if (n && sqlite3_prepare_v2(db, "SELECT user_id FROM call_participants WHERE call_id=?1 GROUP BY user_id"
                                    " ORDER BY MIN(joined_at_ms), user_id LIMIT ?2;", -1, &st, NULL) == SQLITE_OK) {
        for (uint16_t i = 0; i < n; i++) {
            sqlite3_reset(st);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)ents[i].call_id);
            sqlite3_bind_int(st, 2, (int)OCW_CALL_HIST_FACES);
            while (ents[i].n_faces < OCW_CALL_HIST_FACES && sqlite3_step(st) == SQLITE_ROW)
                ents[i].faces[ents[i].n_faces++] = (uint64_t)sqlite3_column_int64(st, 0);
        }
    }
    sqlite3_finalize(st);
    uint8_t *buf = malloc(OCW_MAX_FRAME_SIZE);
    if (buf) {
        ocw_wbuf w; ocw_wbuf_init(&w, buf, OCW_MAX_FRAME_SIZE);
        ocw_call_history_page pg = { n, ents, more };
        if (ocw_encode_call_history_page(&w, OCW_PROTOCOL_VERSION, &pg) == OCW_OK) call_frame_take(r, buf, w.len);
        free(buf);
    }
    for (uint16_t i = 0; i < n; i++) free(subj[i]);
    return r;
}

/* One call's page (CALLS.md §1), for its invitees and nobody else: when and
 * how long, who came and went and who was asked, the timeline, the
 * recordings, and the transcript's lines from `call_line_from`, as many as fit
 * one frame. Read. */
ocd_dbres *ocd_dbw_process_call_detail(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->call_id = j->call_id;
    if (!call_invitee(db, j->call_id, j->user_id)) {
        r->type = OCD_RES_CALL_ERR;
        r->err_code = OCW_ERR_NOT_A_MEMBER;
        return r;
    }
    r->type = OCD_RES_CALL_FRAME;
    /* The strings live in an arena freed at the end: the frame is encoded here. */
    str_arena ar = { NULL, 0, 0 };
    #define KEEP(t) arena_keep(&ar, (t))
    ocw_call_page pg;
    memset(&pg, 0, sizeof pg);
    static __thread ocw_call_stay stays[OCW_CALL_PAGE_STAYS];
    static __thread ocw_call_invitee invs[OCW_CALL_PAGE_INVITEES];
    static __thread ocw_call_event evs[OCW_CALL_PAGE_EVENTS];
    static __thread ocw_call_recording recs[OCW_CALL_PAGE_RECORDINGS];
    static __thread ocw_call_tline lines[OCW_CALL_PAGE_LINES];
    pg.stays = stays; pg.invitees = invs; pg.events = evs; pg.recordings = recs; pg.lines = lines;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT subject, starter, started_at_ms, COALESCE(ended_at_ms,0), end_reason, COALESCE(from_channel,0),"
            "       COALESCE((SELECT id FROM channels WHERE call_id=calls.id),0) FROM calls WHERE id=?1;",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->call_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            pg.call_id = j->call_id;
            pg.subject = KEEP(sqlite3_column_text(st, 0));
            pg.starter = (uint64_t)sqlite3_column_int64(st, 1);
            pg.started_at = (uint64_t)sqlite3_column_int64(st, 2);
            pg.ended_at = (uint64_t)sqlite3_column_int64(st, 3);
            pg.end_reason = sqlite3_column_type(st, 4) == SQLITE_NULL ? OCW_CALL_RUNNING : call_end_wire(sqlite3_column_text(st, 4));
            pg.from_channel = (uint64_t)sqlite3_column_int64(st, 5);
            pg.chat_channel = (uint64_t)sqlite3_column_int64(st, 6);
        }
    }
    sqlite3_finalize(st); st = NULL;
    ocw_call_stay *sp = stays; ocw_call_invitee *ip = invs; ocw_call_event *ep = evs;
    ocw_call_recording *rp = recs; ocw_call_tline *lp = lines;
    if (sqlite3_prepare_v2(db, "SELECT user_id, joined_at_ms, COALESCE(left_at_ms,0) FROM call_participants "
                               "WHERE call_id=?1 ORDER BY joined_at_ms, id LIMIT ?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->call_id);
        sqlite3_bind_int(st, 2, (int)OCW_CALL_PAGE_STAYS);
        while (sqlite3_step(st) == SQLITE_ROW) {
            sp[pg.n_stays].user_id = (uint64_t)sqlite3_column_int64(st, 0);
            sp[pg.n_stays].joined_at = (uint64_t)sqlite3_column_int64(st, 1);
            sp[pg.n_stays].left_at = (uint64_t)sqlite3_column_int64(st, 2);
            pg.n_stays++;
        }
    }
    sqlite3_finalize(st); st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT user_id, invited_by, invited_at_ms, COALESCE(declined_at_ms,0) FROM call_invitees "
                               "WHERE call_id=?1 ORDER BY invited_at_ms, user_id LIMIT ?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->call_id);
        sqlite3_bind_int(st, 2, (int)OCW_CALL_PAGE_INVITEES);
        while (sqlite3_step(st) == SQLITE_ROW) {
            ip[pg.n_invitees].user_id = (uint64_t)sqlite3_column_int64(st, 0);
            ip[pg.n_invitees].invited_by = (uint64_t)sqlite3_column_int64(st, 1);
            ip[pg.n_invitees].invited_at = (uint64_t)sqlite3_column_int64(st, 2);
            ip[pg.n_invitees].declined_at = (uint64_t)sqlite3_column_int64(st, 3);
            pg.n_invitees++;
        }
    }
    sqlite3_finalize(st); st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT at_ms, user_id, kind, COALESCE(detail,'') FROM call_events "
                               "WHERE call_id=?1 ORDER BY at_ms, id LIMIT ?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->call_id);
        sqlite3_bind_int(st, 2, (int)OCW_CALL_PAGE_EVENTS);
        while (sqlite3_step(st) == SQLITE_ROW) {
            ep[pg.n_events].at = (uint64_t)sqlite3_column_int64(st, 0);
            ep[pg.n_events].user_id = (uint64_t)sqlite3_column_int64(st, 1);
            ep[pg.n_events].kind = call_event_wire(sqlite3_column_text(st, 2));
            ep[pg.n_events].detail = KEEP(sqlite3_column_text(st, 3));
            pg.n_events++;
        }
    }
    sqlite3_finalize(st); st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT id, state, started_by, started_at_ms, COALESCE(stopped_at_ms,0),"
                               "       COALESCE(duration_ms,0), COALESCE(bytes,0), COALESCE(attachment_id,0)"
                               "  FROM call_recordings WHERE call_id=?1 ORDER BY id LIMIT ?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->call_id);
        sqlite3_bind_int(st, 2, (int)OCW_CALL_PAGE_RECORDINGS);
        while (sqlite3_step(st) == SQLITE_ROW) {
            ocw_call_recording *rc = &rp[pg.n_recordings];
            const char *state = (const char *)sqlite3_column_text(st, 1);
            rc->id = (uint64_t)sqlite3_column_int64(st, 0);
            rc->state = !state ? 0 : !strcmp(state, "recording") ? OCW_CALL_REC_RECORDING
                      : !strcmp(state, "processing") ? OCW_CALL_REC_PROCESSING
                      : !strcmp(state, "ready") ? OCW_CALL_REC_READY : OCW_CALL_REC_FAILED;
            rc->started_by = (uint64_t)sqlite3_column_int64(st, 2);
            rc->started_at = (uint64_t)sqlite3_column_int64(st, 3);
            rc->stopped_at = (uint64_t)sqlite3_column_int64(st, 4);
            rc->duration_ms = (uint32_t)sqlite3_column_int64(st, 5);
            rc->bytes = (uint64_t)sqlite3_column_int64(st, 6);
            rc->attachment_id = rc->state == OCW_CALL_REC_READY ? (uint64_t)sqlite3_column_int64(st, 7) : 0;
            pg.n_recordings++;
        }
    }
    sqlite3_finalize(st); st = NULL;
    uint64_t tid = 0;
    if (sqlite3_prepare_v2(db, "SELECT id, COALESCE(language,''), (SELECT COUNT(*) FROM call_transcript_lines l "
                               "WHERE l.transcript_id=t.id) FROM call_transcripts t WHERE call_id=?1;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->call_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            tid = (uint64_t)sqlite3_column_int64(st, 0);
            pg.has_transcript = 1;
            pg.transcript_lang = KEEP(sqlite3_column_text(st, 1));
            pg.n_lines_total = (uint32_t)sqlite3_column_int64(st, 2);
        }
    }
    sqlite3_finalize(st); st = NULL;
    pg.line_from = j->call_line_from;
    if (tid && sqlite3_prepare_v2(db, "SELECT id, COALESCE(speaker,0), start_ms, end_ms, text FROM call_transcript_lines "
                                      "WHERE transcript_id=?1 ORDER BY start_ms, id LIMIT ?2 OFFSET ?3;",
                                  -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)tid);
        sqlite3_bind_int(st, 2, (int)OCW_CALL_PAGE_LINES);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->call_line_from);
        size_t text = 0;
        while (sqlite3_step(st) == SQLITE_ROW) {
            size_t tl = (size_t)sqlite3_column_bytes(st, 4);
            if (pg.n_lines && text + tl > OCW_CALL_PAGE_TEXT) break;   /* the rest on the next page */
            text += tl;
            lp[pg.n_lines].id = (uint64_t)sqlite3_column_int64(st, 0);
            lp[pg.n_lines].speaker = (uint64_t)sqlite3_column_int64(st, 1);
            lp[pg.n_lines].start_ms = (uint32_t)sqlite3_column_int64(st, 2);
            lp[pg.n_lines].end_ms = (uint32_t)sqlite3_column_int64(st, 3);
            lp[pg.n_lines].text = KEEP(sqlite3_column_text(st, 4));
            pg.n_lines++;
        }
    }
    sqlite3_finalize(st);
    #undef KEEP
    uint8_t *buf = malloc(OCW_MAX_FRAME_SIZE);
    if (buf && pg.call_id) {
        ocw_wbuf w; ocw_wbuf_init(&w, buf, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_call_page(&w, OCW_PROTOCOL_VERSION, &pg) == OCW_OK) call_frame_take(r, buf, w.len);
    }
    free(buf);
    for (size_t i = 0; i < ar.n; i++) free(ar.v[i]);
    free(ar.v);
    if (!r->frame) { r->type = OCD_RES_CALL_ERR; r->err_code = OCW_ERR_INTERNAL; }
    return r;
}

/* Delete a call's transcript -- an admin's to do -- or one of its recordings
 * -- the person who started it, or an admin (CALLS.md §1). The call's invitees
 * are told; a recording's bytes go. Write. */
ocd_dbres *ocd_dbw_process_call_delete(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->call_id = j->call_id;
    r->call_del_what = j->call_del_what;
    r->call_del_id = j->call_del_id;
    r->type = OCD_RES_CALL_ERR;
    uint8_t role = OCW_ROLE_MEMBER;
    int admin = ocd_dbw_user_role(db, j->user_id, &role) && (role == OCW_ROLE_ADMIN || role == OCW_ROLE_OWNER);
    sqlite3_stmt *st = NULL;
    sqlite3_int64 v[2] = { (sqlite3_int64)j->call_id, (sqlite3_int64)j->call_del_id };
    if (j->call_del_what == OCW_CALL_DEL_TRANSCRIPT) {
        if (!admin) { r->err_code = OCW_ERR_FORBIDDEN; return r; }
        uint64_t tid = 0;
        if (sqlite3_prepare_v2(db, "SELECT id FROM call_transcripts WHERE call_id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, v[0]);
            if (sqlite3_step(st) == SQLITE_ROW) tid = (uint64_t)sqlite3_column_int64(st, 0);
        }
        sqlite3_finalize(st);
        if (!tid) { r->err_code = OCW_ERR_NOT_IN_CALL; return r; }
        sqlite3_int64 t[1] = { (sqlite3_int64)tid };
        sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
        ocd_dbw_call_exec(db, "DELETE FROM call_transcript_lines WHERE transcript_id=?1;", 1, t, 0, NULL);
        ocd_dbw_call_exec(db, "DELETE FROM call_transcripts WHERE id=?1;", 1, t, 0, NULL);
        if (sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
            sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
            r->err_code = OCW_ERR_INTERNAL;
            return r;
        }
        ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "call.transcript.delete", j->user_id, j->call_id, "call", 1, NULL);
    } else if (j->call_del_what == OCW_CALL_DEL_RECORDING) {
        uint64_t by = 0, aid = 0;
        int found = 0;
        if (sqlite3_prepare_v2(db, "SELECT started_by, COALESCE(attachment_id,0) FROM call_recordings "
                                   "WHERE id=?2 AND call_id=?1 AND state IN ('ready','failed');", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, v[0]);
            sqlite3_bind_int64(st, 2, v[1]);
            if (sqlite3_step(st) == SQLITE_ROW) {
                found = 1;
                by = (uint64_t)sqlite3_column_int64(st, 0);
                aid = (uint64_t)sqlite3_column_int64(st, 1);
            }
        }
        sqlite3_finalize(st);
        if (!found) { r->err_code = OCW_ERR_NOT_IN_CALL; return r; }
        if (by != j->user_id && !admin) { r->err_code = OCW_ERR_FORBIDDEN; return r; }
        char *key = NULL;
        if (aid && sqlite3_prepare_v2(db, "SELECT storage_key FROM attachments WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)aid);
            if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0)) key = strdup((const char *)sqlite3_column_text(st, 0));
        }
        sqlite3_finalize(st);
        ocd_dbw_call_exec(db, "DELETE FROM call_recordings WHERE id=?2 AND call_id=?1;", 2, v, 0, NULL);
        if (key) {
            r->reclaim = calloc(1, sizeof *r->reclaim);
            if (r->reclaim) ocd_dbw_reclaim_add(db, r, 1, aid, key, dbw_now_ms(), OCD_RECLAIM_DELETED);
            free(key);
        }
        if (by != j->user_id)
            ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "call.recording.delete", j->user_id, j->call_id, "call", 1, NULL);
    } else {
        r->err_code = OCW_ERR_NOT_IN_CALL;
        return r;
    }
    r->type = OCD_RES_CALL_DELETED;
    r->err_code = 0;
    /* Who is told: the call's invitees, the deleter besides. */
    if (sqlite3_prepare_v2(db, "SELECT user_id FROM call_invitees WHERE call_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, v[0]);
        size_t cap = 16;
        r->members = malloc(cap * sizeof *r->members);
        while (r->members && sqlite3_step(st) == SQLITE_ROW) {
            if (r->n_members == cap) {
                uint64_t *g = realloc(r->members, cap * 2 * sizeof *g);
                if (!g) break;
                r->members = g; cap *= 2;
            }
            r->members[r->n_members++] = (uint64_t)sqlite3_column_int64(st, 0);
        }
    }
    sqlite3_finalize(st);
    return r;
}

/* A transcript stored (the daemon's transcript function), replacing the one
 * the call had: its lines indexed for search. Write, fire and forget. */
ocd_dbres *ocd_dbw_process_call_transcript(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = 0;
    r->type = OCD_RES_OK;
    sqlite3_int64 v[2] = { (sqlite3_int64)j->call_id, (sqlite3_int64)dbw_now_ms() };
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) return r;
    ocd_dbw_call_exec(db, "DELETE FROM call_transcript_lines WHERE transcript_id IN "
                  "(SELECT id FROM call_transcripts WHERE call_id=?1);", 1, v, 0, NULL);
    ocd_dbw_call_exec(db, "DELETE FROM call_transcripts WHERE call_id=?1;", 1, v, 0, NULL);
    int ok = ocd_dbw_call_exec(db, "INSERT INTO call_transcripts(call_id, created_at_ms, language) "
                           "SELECT ?1, ?2, NULLIF(?3,'') FROM calls WHERE id=?1;", 2, v, 3, j->tr_lang) == 0 &&
             sqlite3_changes(db) == 1;
    uint64_t tid = ok ? (uint64_t)sqlite3_last_insert_rowid(db) : 0;
    sqlite3_stmt *st = NULL;
    if (ok && sqlite3_prepare_v2(db, "INSERT INTO call_transcript_lines(transcript_id, speaker, start_ms, end_ms, text) "
                                     "VALUES(?1, NULLIF(?2,0), ?3, ?4, ?5);", -1, &st, NULL) == SQLITE_OK) {
        for (size_t i = 0; ok && i < j->n_tr_lines; i++) {
            sqlite3_reset(st);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)tid);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)j->tr_lines[i].speaker);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)j->tr_lines[i].start_ms);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)j->tr_lines[i].end_ms);
            sqlite3_bind_text(st, 5, j->tr_lines[i].text ? j->tr_lines[i].text : "", -1, SQLITE_STATIC);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
    }
    sqlite3_finalize(st);
    if (!ok || sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
    return r;
}

/* A recording begins (CALLS.md §8): its row, unless the recordings already
 * take the space they may. Write. */
ocd_dbres *ocd_dbw_process_recording_start(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->call_id = j->call_id;
    r->user_id = j->user_id;
    r->type = OCD_RES_CALL_ERR;
    r->err_code = OCW_ERR_RECORDING_UNAVAILABLE;
    sqlite3_stmt *st = NULL;
    if (j->call_cap_bytes) {
        uint64_t used = 0;
        if (sqlite3_prepare_v2(db, "SELECT COALESCE(SUM(bytes),0) FROM call_recordings;", -1, &st, NULL) == SQLITE_OK &&
            sqlite3_step(st) == SQLITE_ROW) used = (uint64_t)sqlite3_column_int64(st, 0);
        sqlite3_finalize(st); st = NULL;
        if (used >= j->call_cap_bytes) return r;
    }
    if (sqlite3_prepare_v2(db, "INSERT INTO call_recordings(call_id, started_by, started_at_ms, state, spool) "
                               "VALUES(?1, ?2, ?3, 'recording', ?4);", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        r->err_code = OCW_ERR_INTERNAL;
        return r;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->call_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
    sqlite3_bind_text(st, 4, j->call_spool ? j->call_spool : "", -1, SQLITE_TRANSIENT);
    int ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) { r->err_code = OCW_ERR_INTERNAL; return r; }
    r->rec_id = (uint64_t)sqlite3_last_insert_rowid(db);
    /* Its spool is a directory of its own under the one named: <dir>/<id>. */
    sqlite3_int64 v[1] = { (sqlite3_int64)r->rec_id };
    ocd_dbw_call_exec(db, "UPDATE call_recordings SET spool = spool || '/' || id WHERE id=?1;", 1, v, 0, NULL);
    r->type = OCD_RES_RECORDING_STARTED;
    r->err_code = 0;
    return r;
}

/* A recording stopped: processing makes it from its spool. Write, fire and
 * forget. */
ocd_dbres *ocd_dbw_process_recording_stop(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_OK;
    sqlite3_int64 v[2] = { (sqlite3_int64)j->rec_id, (sqlite3_int64)dbw_now_ms() };
    ocd_dbw_call_exec(db, "UPDATE call_recordings SET stopped_at_ms=?2, state='processing' "
                  "WHERE id=?1 AND state='recording';", 2, v, 0, NULL);
    return r;
}

/* Who people in a recording are: each one's name (its display name) and the
 * store key of their avatar, while its bytes are there. Read. */
ocd_dbres *ocd_dbw_process_rec_people(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_REC_PEOPLE;
    r->call_id = j->call_id;
    if (!j->n_call_uids || !(r->rec_people = calloc(j->n_call_uids, sizeof *r->rec_people))) return r;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT COALESCE(u.display_name, ''),"
            "       COALESCE((SELECT a.storage_key FROM attachments a WHERE a.id = u.avatar_attachment_id"
            "                 AND a.reclaimed_at_ms = 0), '')"
            "  FROM users u WHERE u.id = ?1;", -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); return r; }
    for (uint16_t i = 0; i < j->n_call_uids; i++) {
        sqlite3_reset(st);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->call_uids[i]);
        if (sqlite3_step(st) != SQLITE_ROW) continue;
        ocd_rec_person *p = &r->rec_people[r->n_rec_people++];
        p->user = j->call_uids[i];
        snprintf(p->name, sizeof p->name, "%s", (const char *)sqlite3_column_text(st, 0));
        snprintf(p->avatar_key, sizeof p->avatar_key, "%s", (const char *)sqlite3_column_text(st, 1));
    }
    sqlite3_finalize(st);
    return r;
}

/* The recordings stopped and not yet made, oldest first, with their spools:
 * what the worker is given as the daemon starts. Read. */
ocd_dbres *ocd_dbw_process_recordings_pending(sqlite3 *db, const ocd_job *j) {
    (void)j;
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_RECORDINGS_PENDING;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT id, spool FROM call_recordings WHERE state='processing' AND spool IS NOT NULL "
                               "ORDER BY id LIMIT 64;", -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); return r; }
    r->rec_ids = calloc(64, sizeof *r->rec_ids);
    r->rec_spools = calloc(64, sizeof *r->rec_spools);
    while (r->rec_ids && r->rec_spools && sqlite3_step(st) == SQLITE_ROW) {
        const char *sp = (const char *)sqlite3_column_text(st, 1);
        if (!(r->rec_spools[r->n_recs] = strdup(sp ? sp : ""))) break;
        r->rec_ids[r->n_recs++] = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return r;
}

/* A recording made (CALLS.md §8): an attachment of the call's chat -- a video,
 * as a video message is -- carried by a message there from who started it,
 * and the recording ready with it. Or not made: failed, with why. Write. */
ocd_dbres *ocd_dbw_process_recording_done(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_OK;
    sqlite3_int64 v[1] = { (sqlite3_int64)j->rec_id };
    if (j->rec_failed) {
        char why[200];
        snprintf(why, sizeof why, "%.*s", (int)(j->body_len < 190 ? j->body_len : 190), j->body ? (const char *)j->body : "");
        ocd_dbw_call_exec(db, "UPDATE call_recordings SET state='failed', spool=NULL, error=?2 WHERE id=?1 AND state='processing';", 1, v, 2, why);
        return r;
    }
    uint64_t call = 0, by = 0, chat = 0;
    char subject[OCW_CALL_SUBJECT_MAX + 1] = "";
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT r.call_id, r.started_by, c.subject, (SELECT id FROM channels WHERE call_id=c.id) "
                               "FROM call_recordings r JOIN calls c ON c.id=r.call_id WHERE r.id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, v[0]);
        if (sqlite3_step(st) == SQLITE_ROW) {
            call = (uint64_t)sqlite3_column_int64(st, 0);
            by = (uint64_t)sqlite3_column_int64(st, 1);
            snprintf(subject, sizeof subject, "%s", sqlite3_column_text(st, 2) ? (const char *)sqlite3_column_text(st, 2) : "");
            chat = (uint64_t)sqlite3_column_int64(st, 3);
        }
    }
    sqlite3_finalize(st); st = NULL;
    if (!call || !chat) return r;
    uint64_t ts = dbw_now_ms();
    char fname[OCW_CALL_SUBJECT_MAX + 32], body[OCW_CALL_SUBJECT_MAX + 32];
    snprintf(fname, sizeof fname, "Recording of %s.mp4", subject);
    snprintf(body, sizeof body, "Recording of %s", subject);
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) return r;
    int ok = sqlite3_prepare_v2(db, "INSERT INTO messages(channel_id, author_id, body, created_at_ms) VALUES(?1, ?2, ?3, ?4);",
                                -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)chat);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)by);
        sqlite3_bind_blob (st, 3, body, (int)strlen(body), SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)ts);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st); st = NULL;
    uint64_t mid = ok ? (uint64_t)sqlite3_last_insert_rowid(db) : 0, aid = 0;
    if (ok) {
        ok = sqlite3_prepare_v2(db, "INSERT INTO attachments(channel_id, message_id, uploader_id, storage_key, filename, mime, "
                                    "size, created_at_ms, sha256) VALUES(?1, ?2, ?3, ?4, ?5, 'video/mp4', ?6, ?7, ?8);",
                                -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)chat);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)mid);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)by);
            sqlite3_bind_text (st, 4, j->call_spool ? j->call_spool : "", -1, SQLITE_TRANSIENT);
            sqlite3_bind_text (st, 5, fname, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 6, (sqlite3_int64)j->exp_bytes);
            sqlite3_bind_int64(st, 7, (sqlite3_int64)ts);
            sqlite3_bind_blob (st, 8, j->att_sha256, (int)sizeof j->att_sha256, SQLITE_TRANSIENT);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st); st = NULL;
        aid = ok ? (uint64_t)sqlite3_last_insert_rowid(db) : 0;
    }
    if (ok) {
        sqlite3_int64 m[6] = { (sqlite3_int64)aid, (sqlite3_int64)j->exp_duration_ms, OCD_CALLREC_WIDTH, OCD_CALLREC_HEIGHT,
                               (sqlite3_int64)ts, OCW_MEDIA_VIDEO_MESSAGE };
        /* A video, played as a video message is. */
        ok = ocd_dbw_call_exec(db, "INSERT INTO attachment_media(attachment_id, kind, duration_ms, width, height, poster_id, created_at_ms) "
                           "VALUES(?1, ?6, ?2, ?3, ?4, NULL, ?5);", 6, m, 0, NULL) == 0;
    }
    if (ok) {
        sqlite3_int64 u[4] = { (sqlite3_int64)j->rec_id, (sqlite3_int64)aid, (sqlite3_int64)j->exp_bytes,
                               (sqlite3_int64)j->exp_duration_ms };
        ok = ocd_dbw_call_exec(db, "UPDATE call_recordings SET state='ready', spool=NULL, attachment_id=?2, bytes=?3, "
                           "duration_ms=?4 WHERE id=?1 AND state='processing';", 4, u, 0, NULL) == 0;
    }
    if (!ok || sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        ocd_dbw_call_exec(db, "UPDATE call_recordings SET state='failed', spool=NULL, error='its row could not be written' "
                      "WHERE id=?1;", 1, v, 0, NULL);
        return r;
    }
    /* The message, to the call's people, as a message with its file is sent. */
    r->type = OCD_RES_RECORDING_DONE;
    r->message_id = mid;
    r->channel_id = chat;
    r->author_id = by;
    r->server_time = ts;
    r->call_id = call;
    r->body = malloc(strlen(body));
    if (r->body) { memcpy(r->body, body, strlen(body)); r->body_len = strlen(body); }
    ocd_dbw_load_message_attachments(db, mid, r->attach, &r->n_attach);
    ocd_dbw_append_action(db, r, mid, chat, 1);
    ocd_dbw_load_members(db, chat, r);
    return r;
}

ocd_job *ocd_dbwriter_call_transcript_job(uint64_t call_id, const char *language,
                                         const ocd_transcript_line *lines, size_t n) {
    ocd_job *j = ocd_job_new(OCD_JOB_CALL_TRANSCRIPT, 0);
    if (!j) return NULL;
    j->call_id = call_id;
    j->tr_lang = strdup(language ? language : "");
    j->tr_lines = n ? calloc(n, sizeof *j->tr_lines) : NULL;
    if (!j->tr_lang || (n && !j->tr_lines)) { ocd_job_free(j); return NULL; }
    for (size_t i = 0; i < n; i++) {
        j->tr_lines[i] = lines[i];
        j->tr_lines[i].text = strdup(lines[i].text ? lines[i].text : "");
        j->n_tr_lines = i + 1;
        if (!j->tr_lines[i].text) { ocd_job_free(j); return NULL; }
    }
    return j;
}

int ocd_dbwriter_call_transcript(ocd_dbwriter *w, uint64_t call_id, const char *language,
                                const ocd_transcript_line *lines, size_t n) {
    ocd_job *j = ocd_dbwriter_call_transcript_job(call_id, language, lines, n);
    if (!j) return -1;
    ocd_dbwriter_submit(w, j);
    return 0;
}

ocd_job *ocd_dbwriter_transcript_post_job(uint64_t call_id, uint64_t by, uint32_t from_ms, int want_notes,
                                         const char *notes) {
    ocd_job *j = ocd_job_new(OCD_JOB_TRANSCRIPT_POST, 0);
    if (!j) return NULL;
    j->call_id = call_id;
    j->user_id = by;
    j->tr_from = from_ms;
    j->tr_want_notes = want_notes ? 1 : 0;
    j->tr_notes = notes && *notes ? strdup(notes) : NULL;
    return j;
}

int ocd_dbwriter_transcript_post(ocd_dbwriter *w, uint64_t call_id, uint64_t by, uint32_t from_ms, int want_notes,
                                const char *notes) {
    ocd_job *j = ocd_dbwriter_transcript_post_job(call_id, by, from_ms, want_notes, notes);
    if (!j) return -1;
    ocd_dbwriter_submit(w, j);
    return 0;
}

/* A growing string for a told transcript; `oom` once anything failed. */
typedef struct { char *p; size_t n, cap; int oom; } tr_buf;

static void tr_add(tr_buf *b, const char *s, size_t n) {
    if (b->oom) return;
    if (b->n + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap * 2 : 1024;
        while (c < b->n + n + 1) c *= 2;
        char *g = realloc(b->p, c);
        if (!g) { b->oom = 1; return; }
        b->p = g; b->cap = c;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}

static void tr_puts(tr_buf *b, const char *s) { tr_add(b, s, strlen(s)); }

/* The message a transcript is told in (CALLS.md §8.5): a title, the notes when
 * there are any, then each line "m:ss Name: text", cut at a line before the
 * body's cap with a word that it was. */
#define TR_TOLD_MAX (OCW_MAX_BODY_SIZE - 256u)

ocd_dbres *ocd_dbw_process_transcript_post(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = 0;
    r->type = OCD_RES_OK;
    uint64_t chat = 0;
    char subject[OCW_CALL_SUBJECT_MAX + 1] = "";
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT c.subject, (SELECT id FROM channels WHERE call_id=c.id) FROM calls c WHERE c.id=?1;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->call_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            snprintf(subject, sizeof subject, "%s", sqlite3_column_text(st, 0) ? (const char *)sqlite3_column_text(st, 0) : "");
            chat = (uint64_t)sqlite3_column_int64(st, 1);
        }
    }
    sqlite3_finalize(st); st = NULL;
    if (!chat) return r;
    /* The lines told, with who said each. */
    tr_buf lines = {0};
    int n = 0, cut = 0;
    size_t notes_n = j->tr_notes ? strlen(j->tr_notes) : 0;
    if (notes_n > TR_TOLD_MAX / 2) notes_n = TR_TOLD_MAX / 2;
    while (notes_n && ((unsigned char)j->tr_notes[notes_n] & 0xC0) == 0x80) notes_n--;   /* not inside a character */
    size_t budget = TR_TOLD_MAX - notes_n;
    if (sqlite3_prepare_v2(db, "SELECT l.start_ms, COALESCE(NULLIF(u.display_name,''), 'Someone'), l.text "
                               "FROM call_transcript_lines l JOIN call_transcripts t ON t.id=l.transcript_id "
                               "LEFT JOIN users u ON u.id=l.speaker WHERE t.call_id=?1 AND l.start_ms>=?2 "
                               "ORDER BY l.start_ms, l.id;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->call_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->tr_from);
        while (sqlite3_step(st) == SQLITE_ROW) {
            uint64_t at = (uint64_t)sqlite3_column_int64(st, 0) / 1000u;
            const char *who = (const char *)sqlite3_column_text(st, 1);
            const char *text = (const char *)sqlite3_column_text(st, 2);
            char line[96];
            if (j->tr_want_notes) snprintf(line, sizeof line, "%s: ", who ? who : "Someone");
            else snprintf(line, sizeof line, "%llu:%02llu %s: ", (unsigned long long)(at / 60u), (unsigned long long)(at % 60u),
                          who ? who : "Someone");
            size_t need = strlen(line) + strlen(text ? text : "") + 1;
            if (!j->tr_want_notes && lines.n + need > budget) { cut = 1; break; }
            tr_puts(&lines, line);
            tr_puts(&lines, text ? text : "");
            tr_puts(&lines, "\n");
            n++;
        }
    }
    sqlite3_finalize(st); st = NULL;
    if (lines.oom || n == 0) { free(lines.p); return r; }
    if (j->tr_want_notes) {
        r->type = OCD_RES_TRANSCRIPT_LINES;
        r->call_id = j->call_id;
        r->author_id = j->user_id;
        r->tr_from = j->tr_from;
        r->body = (uint8_t *)lines.p;
        r->body_len = lines.n;
        return r;
    }
    tr_buf body = {0};
    tr_puts(&body, "**Notes and transcript of ");
    tr_puts(&body, subject[0] ? subject : "the call");
    tr_puts(&body, "**\n\n");
    if (notes_n) {
        tr_puts(&body, "**Notes**\n");
        tr_add(&body, j->tr_notes, notes_n);
        tr_puts(&body, "\n\n**Transcript**\n");
    }
    tr_add(&body, lines.p, lines.n);
    if (cut) tr_puts(&body, "\u2026 The transcript goes on past what one message holds; search finds all of it.\n");
    free(lines.p);
    if (body.oom) { free(body.p); return r; }
    uint64_t ts = dbw_now_ms();
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) { free(body.p); return r; }
    int ok = sqlite3_prepare_v2(db, "INSERT INTO messages(channel_id, author_id, body, created_at_ms) VALUES(?1, ?2, ?3, ?4);",
                                -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)chat);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
        sqlite3_bind_blob (st, 3, body.p, (int)body.n, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)ts);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    uint64_t mid = ok ? (uint64_t)sqlite3_last_insert_rowid(db) : 0;
    if (!ok || sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        free(body.p);
        return r;
    }
    /* Told to the call's people as any message in its chat is. */
    r->type = OCD_RES_TRANSCRIPT_POSTED;
    r->message_id = mid;
    r->channel_id = chat;
    r->author_id = j->user_id;
    r->server_time = ts;
    r->call_id = j->call_id;
    r->body = (uint8_t *)body.p;
    r->body_len = body.n;
    ocd_dbw_append_action(db, r, mid, chat, 1);
    ocd_dbw_load_members(db, chat, r);
    return r;
}
