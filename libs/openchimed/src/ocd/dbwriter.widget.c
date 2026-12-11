/* The database writer (dbwriter.h): the web widget's visitors (WEB-WIDGET.md).
 * A visitor is a users row of kind 'visitor' (REQ-375) with a session; its
 * chat is a thread in the widget channel, rooted by its first message, and it
 * reaches nothing else: it is no member of the channel, and its posts are held
 * to its own thread here, not by membership. */

#include "ocd/dbwriter.priv.h"

/* The widget channel: the public, unarchived channel OPENCHIME_WIDGET_CHANNEL
 * names; 0 when it names none. */
static uint64_t widget_channel(sqlite3 *db) {
    const char *name = ocd_config_get()->widget.channel;
    if (!name || !*name) return 0;
    sqlite3_stmt *st = NULL;
    uint64_t id = 0;
    if (sqlite3_prepare_v2(db, "SELECT id FROM channels WHERE kind='channel' AND is_public=1 AND name=?1 "
                               "AND archived_at_ms IS NULL;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, name[0] == '#' ? name + 1 : name, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) id = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return id;
}

ocd_dbres *ocd_dbw_process_widget_session(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_WIDGET_SESSION;
    r->channel_id = widget_channel(db);       /* where its chat goes */
    uint64_t now = dbw_now_ms();
    sqlite3_stmt *st = NULL;
    if (!j->wg_create) {
        /* Resumed by its token: the visitor, and its thread. */
        if (sqlite3_prepare_v2(db, "SELECT s.user_id, s.thread_root FROM widget_sessions s JOIN users u ON u.id=s.user_id "
                                   "WHERE s.token_hash=?1 AND u.kind='visitor' AND u.disabled=0;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_blob(st, 1, j->wg_token, (int)sizeof j->wg_token, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) {
                r->author_id = (uint64_t)sqlite3_column_int64(st, 0);
                r->message_id = (uint64_t)sqlite3_column_int64(st, 1);
            }
        }
        sqlite3_finalize(st);
        if (r->author_id) {
            sqlite3_int64 v[2] = { (sqlite3_int64)r->author_id, (sqlite3_int64)now };
            ocd_dbw_call_exec(db, "UPDATE widget_sessions SET seen_at_ms=?2 WHERE user_id=?1;", 2, v, 0, NULL);
        }
        return r;
    }
    /* Made: a visitor of its own, under a subject nobody else has. */
    uint8_t rnd[16];
    char subject[48];
    if (ocd_rand_bytes(rnd, sizeof rnd) != 0) return r;
    int n = snprintf(subject, sizeof subject, "visitor:");
    for (size_t i = 0; i < sizeof rnd; i++) n += snprintf(subject + n, sizeof subject - (size_t)n, "%02x", rnd[i]);
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) return r;
    int ok = sqlite3_prepare_v2(db, "INSERT INTO users(subject, display_name, created_at_ms, kind) "
                                    "VALUES(?1, 'Visitor', ?2, 'visitor');", -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_text(st, 1, subject, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)now);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st); st = NULL;
    uint64_t uid = ok ? (uint64_t)sqlite3_last_insert_rowid(db) : 0;
    if (ok) {
        ok = sqlite3_prepare_v2(db, "INSERT INTO widget_sessions(user_id, token_hash, origin, created_at_ms, seen_at_ms) "
                                    "VALUES(?1, ?2, ?3, ?4, ?4);", -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
            sqlite3_bind_blob(st, 2, j->wg_token, (int)sizeof j->wg_token, SQLITE_STATIC);
            sqlite3_bind_text(st, 3, j->wg_origin ? j->wg_origin : "", -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)now);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
    }
    if (!ok || sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        return r;
    }
    r->author_id = uid;
    return r;
}

int ocd_dbw_widget_access(sqlite3 *db, const ocd_job *j, uint64_t root) {
    if (!ocd_dbw_user_is_visitor(db, j->user_id) || j->widget != j->user_id) return CH_DENIED;
    uint64_t ch = widget_channel(db);
    if (!ch || ch != j->channel_id) return ocd_dbw_channel_is_archived(db, j->channel_id) ? CH_ARCHIVED : CH_DENIED;
    sqlite3_stmt *st = NULL;
    int have = 0;
    uint64_t thread = 0;
    if (sqlite3_prepare_v2(db, "SELECT thread_root FROM widget_sessions WHERE user_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        if (sqlite3_step(st) == SQLITE_ROW) { have = 1; thread = (uint64_t)sqlite3_column_int64(st, 0); }
    }
    sqlite3_finalize(st);
    if (!have) return CH_DENIED;
    return (root == 0 ? thread == 0 : root == thread) ? CH_OK : CH_DENIED;
}

void ocd_dbw_widget_rooted(sqlite3 *db, uint64_t visitor, uint64_t channel, uint64_t root, uint64_t ts) {
    sqlite3_int64 v[4] = { (sqlite3_int64)visitor, (sqlite3_int64)root, (sqlite3_int64)channel, (sqlite3_int64)ts };
    ocd_dbw_call_exec(db, "UPDATE widget_sessions SET thread_root=?2 WHERE user_id=?1 AND thread_root=0;", 2, v, 0, NULL);
    /* The answering group follows it, so each reply reaches them. */
    const char *h = ocd_config_get()->widget.answerers;
    uint64_t g = h && *h ? ocd_dbw_group_by_handle(db, h[0] == '@' ? h + 1 : h) : 0;
    if (!g) return;
    sqlite3_int64 w[4] = { (sqlite3_int64)g, (sqlite3_int64)root, (sqlite3_int64)channel, (sqlite3_int64)ts };
    ocd_dbw_call_exec(db, "INSERT OR REPLACE INTO thread_follows(user_id, root_id, channel_id, state, updated_ms) "
                          "SELECT m.user_id, ?2, ?3, 1, ?4 FROM user_group_members m JOIN users u ON u.id=m.user_id "
                          "WHERE m.group_id=?1 AND u.disabled=0;", 4, w, 0, NULL);
}

/* The most a poll answers at once; the rest come on the next. */
#define WIDGET_POLL_MAX 50

ocd_dbres *ocd_dbw_process_widget_poll(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_WIDGET_MESSAGES;
    r->author_id = j->user_id;
    owh_sb b = {0};
    sqlite3_stmt *st = NULL;
    /* The visitor's thread, its root aside (the visitor wrote it as the chat's
     * first message, which came back to it then): every reply, the visitor's
     * own marked, never one deleted. */
    if (sqlite3_prepare_v2(db,
            "SELECT m.id, m.author_id, COALESCE(NULLIF(u.display_name,''), 'Someone'), CAST(m.body AS TEXT), m.created_at_ms "
            "FROM widget_sessions s JOIN messages m ON m.parent_id=s.thread_root "
            "LEFT JOIN users u ON u.id=m.author_id "
            "WHERE s.user_id=?1 AND s.thread_root<>0 AND m.id>?2 AND m.deleted_at_ms IS NULL "
            "ORDER BY m.id LIMIT ?3;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->wg_after);
        sqlite3_bind_int(st, 3, WIDGET_POLL_MAX);
        while (sqlite3_step(st) == SQLITE_ROW) {
            uint64_t id = (uint64_t)sqlite3_column_int64(st, 0);
            uint64_t author = (uint64_t)sqlite3_column_int64(st, 1);
            ocd_dbw_sb_fmt(&b, "{\"type\":\"message\",\"id\":%llu,\"from\":", (unsigned long long)id);
            ocd_dbw_sb_jstr(&b, author == j->user_id ? "you" : (const char *)sqlite3_column_text(st, 2));
            ocd_dbw_sb_str(&b, ",\"text\":");
            ocd_dbw_sb_jstr(&b, sqlite3_column_text(st, 3) ? (const char *)sqlite3_column_text(st, 3) : "");
            ocd_dbw_sb_fmt(&b, ",\"ts\":%llu,\"mine\":%s}\n", (unsigned long long)sqlite3_column_int64(st, 4),
                           author == j->user_id ? "true" : "false");
            r->message_id = id;
        }
    }
    sqlite3_finalize(st);
    if (b.bad) { free(b.p); r->message_id = 0; return r; }
    r->body = (uint8_t *)b.p;
    r->body_len = b.n;
    return r;
}
