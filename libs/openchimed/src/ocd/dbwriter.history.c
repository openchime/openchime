/* The database writer (dbwriter.h): reading -- history and backfill, threads,
 * search, jumping to a date, read marks and receipts, saved items, activity,
 * pins and reactions. */

#include "ocd/dbwriter.priv.h"

/* Max search results per response (REQ-080 has no history cutoff; this bounds a
 * single response, and a client can refine the query for more). */
#define SEARCH_MAX 50

/* Each replayed parent's repliers (THREAD_META, REQ-060), beside its count. */
/* Each replayed message's last edit (REQ-051): one small lookup a row. */
static void replay_edited(sqlite3 *db, ocd_replay_msg *arr, size_t n) {
    sqlite3_stmt *st = NULL;
    if (!arr || sqlite3_prepare_v2(db, "SELECT COALESCE(edited_at_ms,0) FROM messages WHERE id=?1;", -1, &st, NULL) != SQLITE_OK) return;
    for (size_t i = 0; i < n; i++) {
        sqlite3_reset(st);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)arr[i].message_id);
        if (sqlite3_step(st) == SQLITE_ROW) arr[i].edited_at = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
}

static void fill_replay_repliers(sqlite3 *db, ocd_dbres *r) {
    for (size_t i = 0; i < r->n_replay; i++)
        if (r->replay[i].reply_count)
            r->replay[i].n_repliers = ocd_dbw_thread_repliers(db, r->replay[i].message_id, r->replay[i].repliers);
}

/* Reaction aggregates for a replayed window (REQ-070/071). A BROADCAST has no
 * room for them, so a client that stores nothing (ARCH-88) loses every reaction
 * on any reload that does not go through the live fan-out.
 *
 * Shared by BOTH replay paths deliberately. It was inline in the reconnect
 * backfill and simply absent from the history page, so scrolling back or
 * following a permalink rendered messages permanently without their reactions —
 * the defect class this replay exists to prevent, reintroduced by a second
 * copy that was never written. One filler, both callers, as the unfurl fill
 * below already does it. */
static void fill_replay_reactions(sqlite3 *db, ocd_dbres *r, uint64_t for_user) {
    if (!r->n_replay) return;
    size_t cap = 16, n = 0;
    struct ocd_replay_react *ra = malloc(cap * sizeof *ra);
    for (size_t i = 0; i < r->n_replay && ra; i++) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db,
                "SELECT emoji, COUNT(*), "
                /* Prefer the requesting user's own id so the client can mark
                 * the chip as theirs; MIN() just picks a stable stand-in. */
                "  COALESCE(MAX(CASE WHEN user_id=?2 THEN user_id END), MIN(user_id)) "
                /* Not the people this user has muted (SET_USER_MUTE): their reactions
                 * are no part of the chips, as REACTION_UPDATED leaves them out. */
                "FROM reactions WHERE message_id=?1 "
                "  AND user_id NOT IN (SELECT muted_id FROM muted_users WHERE user_id=?2) "
                "GROUP BY emoji ORDER BY emoji;",
                -1, &st, NULL) != SQLITE_OK) break;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)r->replay[i].message_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)for_user);
        while (sqlite3_step(st) == SQLITE_ROW) {
            if (n == cap) {
                cap *= 2;
                struct ocd_replay_react *g = realloc(ra, cap * sizeof *ra);
                if (!g) break;
                ra = g;
            }
            const char *em = (const char *)sqlite3_column_text(st, 0);
            ra[n].message_id = r->replay[i].message_id;
            ra[n].channel_id = r->replay[i].channel_id;
            ra[n].count      = (uint64_t)sqlite3_column_int64(st, 1);
            ra[n].user_id    = (uint64_t)sqlite3_column_int64(st, 2);
            ra[n].emoji      = strdup(em ? em : "");
            n++;
        }
        sqlite3_finalize(st);
    }
    r->rreact = ra;
    r->n_rreact = n;
}

/* Unfurl rows for a replayed window (REQ-222, ARCH-105). A BROADCAST carries
 * none — an unfurl is fetched after the send and travels on its own frame — so
 * without this every preview vanished on reload, the same defect class the
 * reaction and pin replays exist to prevent. One query per replayed message,
 * the shape the reaction aggregates already use. */
static void fill_replay_unfurls(sqlite3 *db, ocd_dbres *r) {
    if (!r->n_replay) return;
    size_t cap = 8, n = 0;
    struct ocd_replay_unfurl *ua = malloc(cap * sizeof *ua);
    for (size_t i = 0; i < r->n_replay && ua; i++) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db,
                "SELECT url, COALESCE(title,''), COALESCE(descr,'') "
                "FROM unfurls WHERE message_id=?1 ORDER BY url;", -1, &st, NULL) != SQLITE_OK)
            break;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)r->replay[i].message_id);
        while (sqlite3_step(st) == SQLITE_ROW) {
            if (n == cap) {
                cap *= 2;
                struct ocd_replay_unfurl *g = realloc(ua, cap * sizeof *ua);
                if (!g) break;
                ua = g;
            }
            const char *u = (const char *)sqlite3_column_text(st, 0);
            const char *t = (const char *)sqlite3_column_text(st, 1);
            const char *d = (const char *)sqlite3_column_text(st, 2);
            ua[n].message_id = r->replay[i].message_id;
            ua[n].channel_id = r->replay[i].channel_id;
            ua[n].url   = strdup(u ? u : "");
            ua[n].title = strdup(t ? t : "");
            ua[n].descr = strdup(d ? d : "");
            n++;
        }
        sqlite3_finalize(st);
    }
    r->runfurl = ua;
    r->n_runfurl = n;
}

/* Append the forward reference of ONE message, if it has one (REQ-057).
 *
 * The same function serves the live send and both replay paths, which is the
 * whole point: reactions, pins and unfurls each got added to a fan-out and
 * forgotten in a replay, so the reference a client sees on send and the one it
 * sees after a reload are produced by a single query or they will eventually
 * disagree. The live caller reads the row BACK after inserting it, so what the
 * sender is told is what was actually stored. */
void ocd_dbw_append_forward(sqlite3 *db, ocd_dbres *r, uint64_t message_id, uint64_t channel_id) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT src_channel, src_message, src_author, excerpt, n_attach, attach_name, src_action "
            "FROM forwards WHERE message_id=?1;", -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)message_id);
    if (sqlite3_step(st) == SQLITE_ROW) {
        struct ocd_replay_forward *g = realloc(r->rfwd, (r->n_rfwd + 1) * sizeof *g);
        if (g) {
            r->rfwd = g;
            struct ocd_replay_forward *f = &g[r->n_rfwd];
            const char *ex = (const char *)sqlite3_column_text(st, 3);
            const char *an = (const char *)sqlite3_column_text(st, 5);
            f->message_id = message_id;
            f->channel_id = channel_id;
            f->src_channel = (uint64_t)sqlite3_column_int64(st, 0);
            f->src_message = (uint64_t)sqlite3_column_int64(st, 1);
            f->src_author  = (uint64_t)sqlite3_column_int64(st, 2);
            f->excerpt     = strdup(ex ? ex : "");
            f->n_attach    = (uint16_t)sqlite3_column_int(st, 4);
            f->attach_name = strdup(an ? an : "");
            f->src_action  = (uint8_t)sqlite3_column_int(st, 6);
            r->n_rfwd++;
        }
    }
    sqlite3_finalize(st);
}

/* Forward references for a replayed window (REQ-057). */
static void fill_replay_forwards(sqlite3 *db, ocd_dbres *r) {
    for (size_t i = 0; i < r->n_replay; i++)
        ocd_dbw_append_forward(db, r, r->replay[i].message_id, r->replay[i].channel_id);
}

/* Actions for a replayed window (REQ-058). */
static void fill_replay_actions(sqlite3 *db, ocd_dbres *r) {
    for (size_t i = 0; i < r->n_replay; i++)
        ocd_dbw_append_action(db, r, r->replay[i].message_id, r->replay[i].channel_id, 0);
}

/* The reader's reminders on the saved rows of a replay (REQ-283), so the
 * SAVED_UPDATED it turns into carries them rather than reading as none. */
static void fill_replay_reminders(sqlite3 *db, ocd_dbres *r, uint64_t viewer) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT COALESCE(remind_at_ms,0), COALESCE(done_at_ms,0) FROM saved_items WHERE user_id=?1 AND message_id=?2;",
                           -1, &st, NULL) != SQLITE_OK) return;
    for (size_t i = 0; i < r->n_replay; i++) {
        if (!r->replay[i].saved) continue;
        sqlite3_reset(st);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)viewer);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)r->replay[i].message_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            r->replay[i].remind_at = (uint64_t)sqlite3_column_int64(st, 0);
            r->replay[i].saved_done_at = (uint64_t)sqlite3_column_int64(st, 1);
        }
    }
    sqlite3_finalize(st);
}

/* Polls for a replayed window, each with the asker's own selection (REQ-225). */
static void fill_replay_polls(sqlite3 *db, ocd_dbres *r, uint64_t viewer) {
    for (size_t i = 0; i < r->n_replay; i++)
        ocd_dbw_append_poll(db, r, r->replay[i].message_id, r->replay[i].channel_id, viewer);
}

/* The call a call message is about (CALLS.md §1): a call event's own column,
 * read for those rows alone. */
static void fill_replay_calls(sqlite3 *db, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    for (size_t i = 0; i < r->n_replay; i++) {
        if (r->replay[i].kind != OCW_MSG_KIND_CALL) continue;
        if (!st && sqlite3_prepare_v2(db, "SELECT COALESCE(call_id,0) FROM messages WHERE id=?1;",
                                      -1, &st, NULL) != SQLITE_OK) break;
        sqlite3_reset(st);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)r->replay[i].message_id);
        if (sqlite3_step(st) == SQLITE_ROW) r->replay[i].call_id = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
}

/* Lists for a replayed window. */
static void fill_replay_todos(sqlite3 *db, ocd_dbres *r) {
    for (size_t i = 0; i < r->n_replay; i++) ocd_dbw_append_todo(db, r, r->replay[i].message_id);
}

/* Answer ARCH-104's participation question for every member already in
 * r->members, so the net thread can stamp THREAD_REPLY's per-recipient byte
 * without a database of its own. One prepared statement stepped per member: the
 * audience is a channel's membership, and the alternative — a second copy of the
 * predicate shaped as a join — is the duplication OCD_THREAD_PARTICIPANT_SQL
 * exists to prevent.
 *
 * On allocation failure the array stays NULL, which the fan-out reads as "nobody
 * is a participant": a missed toast, not a wrong one. */
static uint8_t thread_participant(sqlite3 *db, uint64_t user_id, uint64_t root_id) {
    if (!root_id) return 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT " OCD_THREAD_PARTICIPANT_SQL("?1", "?2") ";",
                           -1, &st, NULL) != SQLITE_OK) return 0;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)root_id);
    uint8_t in = (sqlite3_step(st) == SQLITE_ROW) ? (uint8_t)(sqlite3_column_int(st, 0) != 0) : 0;
    sqlite3_finalize(st);
    return in;
}

/* Save or unsave a message (REQ-231, ARCH-95).
 *
 * Private, so there is nothing to fan out — the ack goes to the actor and stops.
 * Keyed (user, message), which is what makes it the mirror of a pin rather than
 * another one: two people may save the same message and neither sees the other.
 * Saving twice is a no-op, as re-pinning is. */
ocd_dbres *ocd_dbw_process_save_item(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;   /* told to every connection of theirs */
    r->message_id = j->message_id;
    r->save_op = j->save_op;

    /* You may save anything you can READ; the channel check is the same one that
     * gates seeing it at all. A tombstone has nothing worth keeping. */
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT channel_id FROM messages WHERE id=? AND deleted_at_ms IS NULL;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    uint64_t cid = (sqlite3_step(st) == SQLITE_ROW) ? (uint64_t)sqlite3_column_int64(st, 0) : 0;
    sqlite3_finalize(st);
    if (!cid) { r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r; }
    if (ocd_dbw_channel_is_e2e(db, cid)) { r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r; }
    if (!ocd_dbw_is_member(db, cid, j->user_id)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }

    uint64_t now = dbw_now_ms();
    if (j->save_op == OCW_SAVE_ADD) {
        sqlite3_prepare_v2(db,
            "INSERT OR IGNORE INTO saved_items(user_id,message_id,created_at_ms) VALUES(?,?,?);",
            -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->message_id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)now);
        sqlite3_step(st); sqlite3_finalize(st);
        /* The reminder (REQ-283) is what this ADD says it is: a time sets it
         * afresh, to fire once more; 0 clears it. The frame is the item's whole
         * state, so a client re-saving one sends the reminder it holds. */
        sqlite3_prepare_v2(db,
            "UPDATE saved_items SET remind_at_ms=NULLIF(?3,0), reminded_at_ms=NULL "
            " WHERE user_id=?1 AND message_id=?2;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->message_id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->remind_at_ms);
        sqlite3_step(st); sqlite3_finalize(st);
        r->remind_at = j->remind_at_ms;
        /* Report the ORIGINAL save time, so a re-save does not appear to move the
         * item to the top of a list ordered by when you saved it. */
        sqlite3_prepare_v2(db, "SELECT created_at_ms FROM saved_items WHERE user_id=? AND message_id=?;",
                           -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->message_id);
        if (sqlite3_step(st) == SQLITE_ROW) r->saved_at = (uint64_t)sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    } else if (j->save_op == OCW_SAVE_DONE || j->save_op == OCW_SAVE_UNDONE) {
        /* Checked off, or back (REQ-231): an item kept, its reminder with it,
         * though a done one's does not fire. Only one that is saved. */
        sqlite3_prepare_v2(db, "UPDATE saved_items SET done_at_ms=?3 WHERE user_id=?1 AND message_id=?2;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->message_id);
        if (j->save_op == OCW_SAVE_DONE) sqlite3_bind_int64(st, 3, (sqlite3_int64)now); else sqlite3_bind_null(st, 3);
        sqlite3_step(st); sqlite3_finalize(st);
        if (!sqlite3_changes(db)) { r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r; }
    } else {
        sqlite3_prepare_v2(db, "DELETE FROM saved_items WHERE user_id=? AND message_id=?;",
                           -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->message_id);
        sqlite3_step(st); sqlite3_finalize(st);
    }
    if (j->save_op != OCW_SAVE_REMOVE) {
        /* The item's whole state, as SAVED_UPDATED carries it. */
        sqlite3_prepare_v2(db, "SELECT created_at_ms, COALESCE(remind_at_ms,0), COALESCE(done_at_ms,0) FROM saved_items "
                               " WHERE user_id=? AND message_id=?;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->message_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            r->saved_at = (uint64_t)sqlite3_column_int64(st, 0);
            r->remind_at = (uint64_t)sqlite3_column_int64(st, 1);
            r->saved_done_at = (uint64_t)sqlite3_column_int64(st, 2);
        }
        sqlite3_finalize(st);
    }
    r->type = OCD_RES_SAVED_OK;
    return r;
}

/* ---- to-do items (REQ-231) ---- */

#define TODO_DONE_KEPT_MS (30ull * 24 * 60 * 60 * 1000)   /* done ones listed for 30 days */

static void todo_row_load(sqlite3_stmt *st, ocd_todo_row *t) {
    t->id = (uint64_t)sqlite3_column_int64(st, 0);
    const unsigned char *tx = sqlite3_column_text(st, 1);
    t->text = strdup(tx ? (const char *)tx : "");
    t->due_ms = (uint64_t)sqlite3_column_int64(st, 2);
    t->remind_at_ms = (uint64_t)sqlite3_column_int64(st, 3);
    t->done_at_ms = (uint64_t)sqlite3_column_int64(st, 4);
    t->created_at_ms = (uint64_t)sqlite3_column_int64(st, 5);
}
#define TODO_COLS "id, text, COALESCE(due_ms,0), COALESCE(remind_at_ms,0), COALESCE(done_at_ms,0), created_at_ms"

/* A person's to-dos: every one open, and those done in the last 30 days. */
void ocd_dbw_todos_of(sqlite3 *db, uint64_t uid, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    size_t cap = OCW_TODO_OPEN_MAX + 200, n = 0;
    ocd_todo_row *arr = calloc(cap, sizeof *arr);
    if (!arr) return;
    if (sqlite3_prepare_v2(db, "SELECT " TODO_COLS " FROM todo_items WHERE user_id=?1 AND (done_at_ms IS NULL OR done_at_ms >= ?2) "
                               " ORDER BY created_at_ms DESC, id DESC;", -1, &st, NULL) == SQLITE_OK) {
        uint64_t now = dbw_now_ms();
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)(now > TODO_DONE_KEPT_MS ? now - TODO_DONE_KEPT_MS : 0));
        while (n < cap && sqlite3_step(st) == SQLITE_ROW) todo_row_load(st, &arr[n++]);
        sqlite3_finalize(st);
    }
    r->todos = arr; r->n_todos = n;
}

/* SET_TODO: add, edit, delete, done or not done one of the asker's own. */
ocd_dbres *ocd_dbw_process_set_todo(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    r->type = OCD_RES_LIST_ERR;
    r->err_code = OCW_ERR_INVALID_MESSAGE;
    uint64_t now = dbw_now_ms(), id = j->todo_id;
    sqlite3_stmt *st = NULL;
    int needs_text = j->todo_op == OCW_TODO_ADD || j->todo_op == OCW_TODO_EDIT;
    size_t tl = j->body ? j->body_len : 0;
    const char *text = (const char *)j->body;
    if (needs_text && (tl == 0 || tl > OCW_TODO_TEXT_MAX)) return r;
    if (j->todo_op == OCW_TODO_ADD) {
        sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM todo_items WHERE user_id=? AND done_at_ms IS NULL;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        int open = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : 0;
        sqlite3_finalize(st);
        if (open >= (int)OCW_TODO_OPEN_MAX) { r->err_code = OCW_ERR_TODO_FULL; return r; }
        sqlite3_prepare_v2(db, "INSERT INTO todo_items(user_id, text, due_ms, remind_at_ms, created_at_ms) "
                               "VALUES(?1, ?2, NULLIF(?3,0), NULLIF(?4,0), ?5);", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_text(st, 2, text, (int)tl, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->todo_due_ms);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)j->remind_at_ms);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)now);
        int ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
        if (!ok) { r->err_code = OCW_ERR_INTERNAL; return r; }
        id = (uint64_t)sqlite3_last_insert_rowid(db);
    } else {
        /* Only one's own: anyone else's reads as not there. */
        sqlite3_prepare_v2(db, "SELECT 1 FROM todo_items WHERE id=? AND user_id=?;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
        int mine = sqlite3_step(st) == SQLITE_ROW;
        sqlite3_finalize(st);
        if (!mine) { r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r; }
        const char *sql = j->todo_op == OCW_TODO_EDIT
            ? "UPDATE todo_items SET text=?2, due_ms=NULLIF(?3,0), remind_at_ms=NULLIF(?4,0), "
              " reminded_at_ms=CASE WHEN COALESCE(remind_at_ms,0)=?4 THEN reminded_at_ms ELSE NULL END WHERE id=?1;"
            : j->todo_op == OCW_TODO_DONE   ? "UPDATE todo_items SET done_at_ms=?5 WHERE id=?1;"
            : j->todo_op == OCW_TODO_UNDONE ? "UPDATE todo_items SET done_at_ms=NULL WHERE id=?1;"
            : j->todo_op == OCW_TODO_DELETE ? "DELETE FROM todo_items WHERE id=?1;" : NULL;
        if (!sql) return r;
        sqlite3_prepare_v2(db, sql, -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        if (j->todo_op == OCW_TODO_EDIT) {
            sqlite3_bind_text(st, 2, text, (int)tl, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)j->todo_due_ms);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)j->remind_at_ms);
        }
        if (j->todo_op == OCW_TODO_DONE) sqlite3_bind_int64(st, 5, (sqlite3_int64)now);
        sqlite3_step(st); sqlite3_finalize(st);
    }
    r->type = OCD_RES_TODO_ITEM;
    r->todo_item.id = id;
    if (j->todo_op == OCW_TODO_DELETE) { r->todo_item.deleted = 1; r->todo_item.text = strdup(""); return r; }
    sqlite3_prepare_v2(db, "SELECT " TODO_COLS " FROM todo_items WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
    if (sqlite3_step(st) == SQLITE_ROW) todo_row_load(st, &r->todo_item);
    sqlite3_finalize(st);
    return r;
}

/* My saved items, newest save first (REQ-231). Bodies travel with them, as with
 * pins: a saved message is usually far outside loaded history. */
ocd_dbres *ocd_dbw_process_list_saved(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_SAVED_LIST;

    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        /* An action travels as its action text, flagged (REQ-058). */
        "SELECT s.message_id, m.channel_id, m.author_id, m.created_at_ms, s.created_at_ms, substr(m.body,1+COALESCE((SELECT ac.text_start FROM actions ac WHERE ac.message_id=m.id),0)), "
        "       (SELECT a.filename FROM attachments a WHERE a.message_id = m.id ORDER BY a.id LIMIT 1), "
        "       EXISTS(SELECT 1 FROM actions ac WHERE ac.message_id=m.id), "
        "       COALESCE(s.remind_at_ms, 0), COALESCE(s.done_at_ms, 0) "
        "  FROM saved_items s JOIN messages m ON m.id = s.message_id "
        " WHERE s.user_id=?1 AND m.deleted_at_ms IS NULL "
        /* Done ones for 30 days (REQ-231), then they leave the list, kept. */
        "   AND (s.done_at_ms IS NULL OR s.done_at_ms >= ?3) "
        /* Still gated on membership: leaving a channel should not keep leaking
         * its messages through your saved list. */
        "   AND EXISTS(SELECT 1 FROM channel_members cm "
        "               WHERE cm.channel_id=m.channel_id AND cm.user_id=?1) "
        " ORDER BY s.created_at_ms DESC LIMIT ?2;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int(st, 2, (int)OCW_MAX_SAVED);
    {
        uint64_t now = dbw_now_ms();
        sqlite3_bind_int64(st, 3, (sqlite3_int64)(now > TODO_DONE_KEPT_MS ? now - TODO_DONE_KEPT_MS : 0));
    }

    ocd_saved_row *arr = calloc(OCW_MAX_SAVED, sizeof *arr);
    size_t n = 0;
    while (arr && n < OCW_MAX_SAVED && sqlite3_step(st) == SQLITE_ROW) {
        arr[n].message_id = (uint64_t)sqlite3_column_int64(st, 0);
        arr[n].channel_id = (uint64_t)sqlite3_column_int64(st, 1);
        arr[n].author_id  = (uint64_t)sqlite3_column_int64(st, 2);
        arr[n].created_at = (uint64_t)sqlite3_column_int64(st, 3);
        arr[n].saved_at   = (uint64_t)sqlite3_column_int64(st, 4);
        const unsigned char *b = sqlite3_column_text(st, 5);
        const unsigned char *an = sqlite3_column_text(st, 6);
        arr[n].body = b ? strdup((const char *)b) : NULL;
        arr[n].attach_name = an ? strdup((const char *)an) : NULL;
        arr[n].action = (uint8_t)(sqlite3_column_int(st, 7) != 0);
        arr[n].remind_at = (uint64_t)sqlite3_column_int64(st, 8);
        arr[n].done_at = (uint64_t)sqlite3_column_int64(st, 9);
        n++;
    }
    sqlite3_finalize(st);
    r->slist = arr; r->n_slist = n;
    ocd_dbw_todos_of(db, j->user_id, r);   /* and their to-dos, with them (REQ-231) */
    return r;
}

/* What involved me (REQ-139, ARCH-95): a union of three bounded queries over
 * rows that already exist and are already indexed — no maintained list to drift
 * out of sync with the truth.
 *
 *   mentions  — `idx_mentions_user`, built by ARCH-89 for exactly this read.
 *   reactions — someone else reacting to a message I wrote.
 *   replies   — someone else replying under a top-level message I wrote.
 *
 * Each excludes the actor being me: an activity feed of my own doings is noise.
 * Each is gated on my still being a member, so leaving a channel stops it
 * leaking. Ordered newest-first and capped as one page. */
ocd_dbres *ocd_dbw_process_list_activity(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_ACTIVITY;

    /* Read the watermark BEFORE stamping it, so this response can tell the
     * client what was already seen. */
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT activity_seen_ms FROM users WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    if (sqlite3_step(st) == SQLITE_ROW) r->activity_seen = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);

    /* The three UNREAD views (REQ-139). One query with three predicates, not
     * three features: messages past my read cursor, in a conversation I belong
     * to, narrowed by the channel's kind or its notification level.
     *
     * `delivery_cursors` is REQ-090's, already maintained per (user, channel) —
     * LEFT JOINed because a channel you have never acked has no row and every
     * message in it is unread, which an inner join would report as none.
     *
     * Muted conversations are excluded (REQ-137): mute is the strongest "do not
     * hear from this", and an inbox that lists what you muted is an inbox you
     * stop trusting. Your own messages are excluded too — you have read what
     * you wrote. */
    if (j->act_filter != OCW_ACTF_INVOLVED) {
        static const char *USQL =
            "SELECT ?5 AS kind, m.id, m.channel_id, m.author_id, m.created_at_ms, "
            "       oc_excerpt(substr(CASE WHEN (SELECT e2e FROM channels WHERE id=m.channel_id)=1 THEN '' ELSE COALESCE(m.body,'') END,1+COALESCE((SELECT ac.text_start FROM actions ac WHERE ac.message_id=m.id),0)),?2) AS text, EXISTS(SELECT 1 FROM actions ac WHERE ac.message_id=m.id) AS act "
            "  FROM messages m "
            "  JOIN channel_members cm ON cm.channel_id = m.channel_id AND cm.user_id = ?1 "
            "  JOIN channels c ON c.id = m.channel_id "
            "  LEFT JOIN delivery_cursors dc ON dc.channel_id = m.channel_id AND dc.user_id = ?1 "
            "  LEFT JOIN notification_prefs np ON np.channel_id = m.channel_id AND np.user_id = ?1 "
            " WHERE m.deleted_at_ms IS NULL "
            "   AND m.author_id <> ?1 "
            "   AND m.author_id NOT IN (SELECT su.id FROM users su WHERE su.is_system=1) "
            "   AND m.id > COALESCE(dc.message_id, 0) "
            "   AND COALESCE(np.muted, 0) = 0 "
            /* Nor from a person I muted: their messages are unread for nobody here. */
            "   AND NOT EXISTS(SELECT 1 FROM muted_users mu WHERE mu.user_id = ?1 AND mu.muted_id = m.author_id) "
            "   AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id = ?1 AND wm.message_id = m.id)" " AND" OCD_SQL_ABOVE_FLOOR("?1", "m.id") " "
            "   AND ( ?4 = 1 "
            "         OR (?4 = 2 AND c.kind = 'dm') "
            "         OR (?4 = 3 AND c.kind <> 'dm' "
            "             AND COALESCE(np.level, (SELECT notify_default FROM users WHERE id=?1)) = 0) ) "
            " ORDER BY m.created_at_ms DESC LIMIT ?3;";
        sqlite3_prepare_v2(db, USQL, -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int  (st, 2, (int)OCW_MAX_PREVIEW);
        sqlite3_bind_int  (st, 3, (int)OCW_MAX_ACTIVITY);
        sqlite3_bind_int  (st, 4, (int)j->act_filter);
        sqlite3_bind_int  (st, 5, (int)OCW_ACT_UNREAD);
        ocd_activity_row *uarr = calloc(OCW_MAX_ACTIVITY, sizeof *uarr);
        size_t un = 0;
        while (uarr && un < OCW_MAX_ACTIVITY && sqlite3_step(st) == SQLITE_ROW) {
            uarr[un].kind       = (uint8_t)sqlite3_column_int(st, 0);
            uarr[un].message_id = (uint64_t)sqlite3_column_int64(st, 1);
            uarr[un].channel_id = (uint64_t)sqlite3_column_int64(st, 2);
            uarr[un].actor_id   = (uint64_t)sqlite3_column_int64(st, 3);
            uarr[un].at         = (uint64_t)sqlite3_column_int64(st, 4);
            const unsigned char *t = sqlite3_column_text(st, 5);
            uarr[un].text = t ? strdup((const char *)t) : NULL;
            uarr[un].action = (uint8_t)(sqlite3_column_int(st, 6) != 0);   /* REQ-058 */
            un++;
        }
        sqlite3_finalize(st);
        r->alist = uarr; r->n_alist = un;
        /* No watermark stamp here: `activity_seen_ms` marks what is new in the
         * INVOLVED feed, and reading your unreads is not the same act. What
         * clears an unread is acking the conversation (REQ-090). */
        return r;
    }

    static const char *SQL =
        "SELECT kind, message_id, channel_id, actor_id, at, text, act FROM ("
        /* --- mentions of me --- */
        "  SELECT 0 AS kind, mn.message_id AS message_id, mn.channel_id AS channel_id, "
        "         m.author_id AS actor_id, m.created_at_ms AS at, "
        "         oc_excerpt(substr(CASE WHEN (SELECT e2e FROM channels WHERE id=m.channel_id)=1 THEN '' ELSE COALESCE(m.body,'') END,1+COALESCE((SELECT ac.text_start FROM actions ac WHERE ac.message_id=m.id),0)),?2) AS text, EXISTS(SELECT 1 FROM actions ac WHERE ac.message_id=m.id) AS act "
        "    FROM mentions mn JOIN messages m ON m.id = mn.message_id "
        /* Mine -- by name, keyword or group (0, 4, 5) -- or a broadcast
         * (1, 2, 3), named as push.c names them: `kind <> 0` also let in
         * somebody else's keyword hit, and would let in somebody else's row
         * of a group mention. */
        "   WHERE (mn.user_id = ?1 OR mn.kind IN (1,2,3)) AND m.author_id <> ?1 "
        "     AND m.deleted_at_ms IS NULL "
        /* Membership OR a public channel (REQ-288). This gate is where a mention
         * of a non-member actually lands: ocd_dbw_store_mentions can record the row, but
         * if this still demanded membership the feed would filter it straight
         * back out and the feature would look built and do nothing. A public
         * channel is readable by everyone here, so showing it discloses nothing
         * the person could not already open. */
        "     AND ( EXISTS(SELECT 1 FROM channel_members cm "
        "                   WHERE cm.channel_id = mn.channel_id AND cm.user_id = ?1) "
        "           OR EXISTS(SELECT 1 FROM channels c "
        "                      WHERE c.id = mn.channel_id AND c.is_public = 1 "
        "                        AND c.kind <> 'dm') ) "
        "  UNION ALL "
        /* --- reactions to what I wrote --- */
        "  SELECT 1, rx.message_id, m.channel_id, rx.user_id, rx.created_at_ms, rx.emoji, 0 "
        "    FROM reactions rx JOIN messages m ON m.id = rx.message_id "
        "   WHERE m.author_id = ?1 AND rx.user_id <> ?1 AND m.deleted_at_ms IS NULL "
        "     AND EXISTS(SELECT 1 FROM channel_members cm "
        "                 WHERE cm.channel_id = m.channel_id AND cm.user_id = ?1) "
        "  UNION ALL "
        /* --- replies under something I wrote --- */
        "  SELECT 2, c.id, c.channel_id, c.author_id, c.created_at_ms, "
        "         oc_excerpt(substr(CASE WHEN (SELECT e2e FROM channels WHERE id=c.channel_id)=1 THEN '' ELSE COALESCE(c.body,'') END,1+COALESCE((SELECT ac.text_start FROM actions ac WHERE ac.message_id=c.id),0)),?2), EXISTS(SELECT 1 FROM actions ac WHERE ac.message_id=c.id) "
        "    FROM messages c JOIN messages p ON p.id = c.parent_id "
        "   WHERE p.author_id = ?1 AND c.author_id <> ?1 AND c.deleted_at_ms IS NULL "
        "     AND EXISTS(SELECT 1 FROM channel_members cm "
        "                 WHERE cm.channel_id = c.channel_id AND cm.user_id = ?1) "
        "  UNION ALL "
        /* --- summaries I asked for, made while I was not watching (REQ-310):
         * the notice in message_id, its scope as text, its status as action --- */
        "  SELECT 4, sn.id, sn.channel_id, 0, sn.made_at_ms, CAST(sn.scope AS TEXT), sn.status "
        "    FROM summary_notices sn WHERE sn.user_id = ?1 "
        "  UNION ALL "
        /* --- my reminders that fired (REQ-283): the message, at the moment it
         * fired, by its author; gone with the reminder or the save --- */
        "  SELECT 5, s.message_id, m.channel_id, m.author_id, s.reminded_at_ms, "
        "         oc_excerpt(substr(COALESCE(m.body,''),1+COALESCE((SELECT ac.text_start FROM actions ac WHERE ac.message_id=m.id),0)),?2), EXISTS(SELECT 1 FROM actions ac WHERE ac.message_id=m.id) "
        "    FROM saved_items s JOIN messages m ON m.id = s.message_id "
        "   WHERE s.user_id = ?1 AND s.reminded_at_ms IS NOT NULL AND m.deleted_at_ms IS NULL "
        "     AND EXISTS(SELECT 1 FROM channel_members cm "
        "                 WHERE cm.channel_id = m.channel_id AND cm.user_id = ?1) "
        "  UNION ALL "
        /* --- reminders on my to-do items that fired (REQ-283): the item's id
         * and text, at the moment it fired; gone with the item --- */
        "  SELECT 6, t.id, 0, 0, t.reminded_at_ms, t.text, 0 "
        "    FROM todo_items t WHERE t.user_id = ?1 AND t.reminded_at_ms IS NOT NULL "
        /* A person I muted mentions, reacts and replies to nobody's feed of mine;
         * my own reminders stay, whoever wrote the message they are on. */
        /* What a block withheld from me -- a mention, a reply -- is not mine to see,
         * nor what is below my history floor; a to-do item is no message,
         * whatever its id. */
        ") act_all WHERE (kind IN (5, 6) OR actor_id NOT IN (SELECT mu.muted_id FROM muted_users mu WHERE mu.user_id = ?1)) "
        "  AND (kind = 6 OR (NOT EXISTS(SELECT 1 FROM withheld_messages wm "
        "                  WHERE wm.user_id = ?1 AND wm.message_id = act_all.message_id) "
        "  AND" OCD_SQL_ABOVE_FLOOR("?1", "act_all.message_id") ")) "
        "  ORDER BY at DESC LIMIT ?3;";

    sqlite3_prepare_v2(db, SQL, -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int(st, 2, (int)OCW_MAX_PREVIEW);
    sqlite3_bind_int(st, 3, (int)OCW_MAX_ACTIVITY);

    ocd_activity_row *arr = calloc(OCW_MAX_ACTIVITY, sizeof *arr);
    size_t n = 0;
    while (arr && n < OCW_MAX_ACTIVITY && sqlite3_step(st) == SQLITE_ROW) {
        arr[n].kind       = (uint8_t)sqlite3_column_int(st, 0);
        arr[n].message_id = (uint64_t)sqlite3_column_int64(st, 1);
        arr[n].channel_id = (uint64_t)sqlite3_column_int64(st, 2);
        arr[n].actor_id   = (uint64_t)sqlite3_column_int64(st, 3);
        arr[n].at         = (uint64_t)sqlite3_column_int64(st, 4);
        const unsigned char *t = sqlite3_column_text(st, 5);
        arr[n].text = t ? strdup((const char *)t) : NULL;
        /* REQ-058's flag; a summary's status (OCW_ACT_SUMMARY). */
        arr[n].action = arr[n].kind == OCW_ACT_SUMMARY ? (uint8_t)sqlite3_column_int(st, 6)
                                                      : (uint8_t)(sqlite3_column_int(st, 6) != 0);
        n++;
    }
    sqlite3_finalize(st);
    r->alist = arr; r->n_alist = n;

    /* Stamp the watermark now that we have read it: opening the feed IS seeing
     * it. Nothing finer, by ARCH-95 — per-item read state is what a table would
     * be for, and there is no table. */
    sqlite3_prepare_v2(db, "UPDATE users SET activity_seen_ms=? WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_step(st); sqlite3_finalize(st);
    return r;
}

/* A channel's pinned messages, newest pin first (REQ-230). The body travels
 * with each row: a pin is usually old enough to be outside the client's loaded
 * history, so returning ids alone would make opening the list a fetch storm. */
ocd_dbres *ocd_dbw_process_list_pins(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;

    /* A channel's pins, to anyone who can read it. */
    if (!ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_PIN_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    r->type = OCD_RES_PINS;

    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT p.message_id, m.author_id, m.created_at_ms, "
        "       COALESCE(p.pinned_by,0), p.created_at_ms, substr(m.body,1+COALESCE((SELECT ac.text_start FROM actions ac WHERE ac.message_id=m.id),0)), "
        /* An attachment-only message has no body, so the list needs something
         * to show for it or the row renders blank. */
        "       (SELECT a.filename FROM attachments a WHERE a.message_id = m.id "
        "         ORDER BY a.id LIMIT 1), "
        /* An action travels as its action text, flagged (REQ-058). */
        "       EXISTS(SELECT 1 FROM actions ac WHERE ac.message_id=m.id) "
        "  FROM pins p JOIN messages m ON m.id = p.message_id "
        " WHERE p.channel_id=?1 AND m.deleted_at_ms IS NULL "
        /* Not a message a block withheld from the asker. */
        "   AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id=?3 AND wm.message_id=m.id)" " AND" OCD_SQL_ABOVE_FLOOR("?3", "m.id") " "
        " ORDER BY p.created_at_ms DESC LIMIT ?2;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)OCW_MAX_PINS);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);

    ocd_pin_row *arr = calloc(OCW_MAX_PINS, sizeof *arr);
    size_t n = 0;
    while (arr && n < OCW_MAX_PINS && sqlite3_step(st) == SQLITE_ROW) {
        arr[n].message_id    = (uint64_t)sqlite3_column_int64(st, 0);
        arr[n].author_id     = (uint64_t)sqlite3_column_int64(st, 1);
        arr[n].created_at_ms = (uint64_t)sqlite3_column_int64(st, 2);
        arr[n].pinned_by     = (uint64_t)sqlite3_column_int64(st, 3);
        arr[n].pinned_at     = (uint64_t)sqlite3_column_int64(st, 4);
        const unsigned char *b = sqlite3_column_text(st, 5);
        arr[n].body = b ? strdup((const char *)b) : NULL;
        const unsigned char *an = sqlite3_column_text(st, 6);
        arr[n].attach_name = an ? strdup((const char *)an) : NULL;
        arr[n].action = (uint8_t)(sqlite3_column_int(st, 7) != 0);
        n++;
    }
    sqlite3_finalize(st);
    r->plist = arr;
    r->n_plist = n;
    return r;
}

/* Every reaction on a message: (emoji, user_id) rows for inspection (REQ-071). */
ocd_dbres *ocd_dbw_process_list_reactions(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->message_id = j->message_id;

    uint64_t author = 0; int deleted = 0;
    if (!ocd_dbw_message_lookup(db, j->channel_id, j->message_id, &author, &deleted)) {
        r->type = OCD_RES_REACTION_ERR; r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r;
    }
    if (!ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_REACTION_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    r->type = OCD_RES_REACTIONS;

    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT emoji, user_id FROM reactions WHERE message_id=? ORDER BY emoji, user_id;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    size_t cap = 8, n = 0;
    ocd_reaction_row *arr = malloc(cap * sizeof *arr);
    while (arr && sqlite3_step(st) == SQLITE_ROW) {
        if (n == cap) { cap *= 2; ocd_reaction_row *g = realloc(arr, cap * sizeof *arr); if (!g) break; arr = g; }
        arr[n].emoji   = strdup((const char *)sqlite3_column_text(st, 0));
        arr[n].user_id = (uint64_t)sqlite3_column_int64(st, 1);
        n++;
    }
    sqlite3_finalize(st);
    r->rlist = arr;
    r->n_rlist = n;
    return r;
}

/* Who picked what on a poll (REQ-225), for a reader of the conversation. An
 * anonymous poll is refused HERE: the rows exist, one vote each needs them,
 * and this is the one place that could send them. */
ocd_dbres *ocd_dbw_process_list_poll_voters(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    r->message_id = j->message_id;
    r->type = OCD_RES_POLL_ERR;

    uint64_t author = 0; int deleted = 0;
    if (!ocd_dbw_message_lookup(db, j->channel_id, j->message_id, &author, &deleted) || deleted) {
        r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r;
    }
    if (!ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) { r->err_code = OCW_ERR_NOT_A_MEMBER; return r; }
    sqlite3_stmt *st = NULL;
    int found = 0, anon = 0;
    if (sqlite3_prepare_v2(db, "SELECT anonymous FROM polls WHERE message_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        if (sqlite3_step(st) == SQLITE_ROW) { found = 1; anon = sqlite3_column_int(st, 0); }
        sqlite3_finalize(st);
    }
    if (!found) { r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r; }
    if (anon) { r->err_code = OCW_ERR_FORBIDDEN; return r; }

    r->type = OCD_RES_POLL_VOTERS;
    if (sqlite3_prepare_v2(db, "SELECT idx, user_id FROM poll_votes WHERE message_id=?1 ORDER BY idx, user_id;",
                           -1, &st, NULL) != SQLITE_OK)
        return r;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    size_t cap = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (r->n_pvoters == cap) {
            size_t nc = cap ? cap * 2 : 16;
            ocw_poll_voter *g = realloc(r->pvoters, nc * sizeof *g);
            if (!g) break;
            r->pvoters = g; cap = nc;
        }
        r->pvoters[r->n_pvoters].option = (uint8_t)sqlite3_column_int(st, 0);
        r->pvoters[r->n_pvoters].user_id = (uint64_t)sqlite3_column_int64(st, 1);
        r->n_pvoters++;
    }
    sqlite3_finalize(st);
    return r;
}

/* The AI client a message was posted through (messages.via, AUTH.md §8.13):
 * heap, or NULL for a message that came through none. */
static char *message_via(sqlite3 *db, uint64_t message_id) {
    sqlite3_stmt *st = NULL;
    char *out = NULL;
    if (sqlite3_prepare_v2(db, "SELECT via FROM messages WHERE id=?1 AND via<>'';", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)message_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const char *v = (const char *)sqlite3_column_text(st, 0);
            if (v) out = strdup(v);
        }
    }
    sqlite3_finalize(st);
    return out;
}

/* The name and icon an app posted a message under (chat:write.customize),
 * heap, NULL each for none; `name` may be NULL when only the icon is wanted. */
static void message_face(sqlite3 *db, uint64_t message_id, char **name, char **icon) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT COALESCE(author_name,''), COALESCE(author_icon,'') FROM messages WHERE id=?1;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)message_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const char *n = (const char *)sqlite3_column_text(st, 0), *i = (const char *)sqlite3_column_text(st, 1);
            if (name && n && n[0]) *name = strdup(n);
            if (i && i[0]) *icon = strdup(i);
        }
    }
    sqlite3_finalize(st);
}

/* Return a thread's replies (REQ-060), oldest first. Errors are carried on the
 * OCD_RES_THREAD result via err_code (net thread emits an ERROR then). */
ocd_dbres *ocd_dbw_process_list_thread(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_THREAD;
    r->parent_id = j->parent_id;

    uint64_t pa = 0; int pd = 0;
    if (!ocd_dbw_message_lookup(db, j->channel_id, j->parent_id, &pa, &pd)) {
        r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r;
    }
    if (!ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    r->list_participant = thread_participant(db, j->user_id, j->parent_id);

    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT id, author_id, created_at_ms, body, kind, COALESCE(call_id,0) FROM messages "
        "WHERE parent_id=?1 "
        /* Not a reply a block withheld from this reader, as backfill leaves it out. */
        "  AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id=?3 AND wm.message_id=messages.id)" " AND" OCD_SQL_ABOVE_FLOOR("?3", "messages.id") " "
        "ORDER BY id LIMIT ?2;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->parent_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)BACKFILL_MAX);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
    size_t cap = 8, n = 0;
    ocd_replay_msg *arr = malloc(cap * sizeof *arr);
    while (arr && sqlite3_step(st) == SQLITE_ROW) {
        if (n == cap) { cap *= 2; ocd_replay_msg *g = realloc(arr, cap * sizeof *arr); if (!g) break; arr = g; }
        ocd_replay_msg *m = &arr[n];
        memset(m, 0, sizeof *m);
        m->message_id  = (uint64_t)sqlite3_column_int64(st, 0);
        m->channel_id  = j->channel_id;
        m->author_id   = (uint64_t)sqlite3_column_int64(st, 1);
        m->server_time = (uint64_t)sqlite3_column_int64(st, 2);
        m->kind        = (uint8_t)sqlite3_column_int(st, 4);      /* a call's card in a thread (REQ-304) */
        m->call_id     = (uint64_t)sqlite3_column_int64(st, 5);
        const void *b = sqlite3_column_blob(st, 3);
        int blen = sqlite3_column_bytes(st, 3);
        if (b && blen > 0) { m->body = malloc((size_t)blen); if (m->body) { memcpy(m->body, b, (size_t)blen); m->body_len = (size_t)blen; } }
        m->broadcast_stored = ocd_dbw_broadcast_stored(db, m->message_id);
        m->via = message_via(db, m->message_id);
        message_face(db, m->message_id, &m->author_name, &m->author_icon);
        m->blocks = ocd_dbw_message_blocks(db, m->message_id);
        ocd_dbw_load_message_attachments(db, m->message_id, m->attach, &m->n_attach);  /* REQ-140 */
        n++;
    }
    sqlite3_finalize(st);
    r->thread = arr;
    r->n_thread = n;
    r->truncated = (n >= BACKFILL_MAX);
    for (size_t i = 0; i < n; i++) ocd_dbw_append_action(db, r, arr[i].message_id, j->channel_id, 0);   /* REQ-058 */
    for (size_t i = 0; i < n; i++) ocd_dbw_append_poll(db, r, arr[i].message_id, j->channel_id, j->user_id);   /* REQ-225 */
    for (size_t i = 0; i < n; i++) ocd_dbw_append_todo(db, r, arr[i].message_id);
    return r;
}

/* Turn arbitrary user input into a safe FTS5 MATCH string: each whitespace-
 * separated token becomes a double-quoted phrase (internal quotes doubled per
 * FTS5), so query punctuation can never trip the FTS5 grammar. Tokens are
 * ANDed. A token that is a person's display name (case-insensitive) also
 * matches their id-form mentions, `<@U42>`, which FTS5 indexes as the token
 * `u42` (REQ-221): ("ada" OR "u42"). Returns the token count (0 = nothing to
 * search). */
int ocd_dbw_build_fts_query(sqlite3 *db, const char *in, size_t inlen, char *out, size_t outcap) {
    size_t o = 0; int tokens = 0; size_t i = 0;
    sqlite3_stmt *who = NULL;
    if (db) sqlite3_prepare_v2(db,
        "SELECT id FROM users WHERE is_system = 0 AND lower(display_name) = lower(?1) LIMIT 1;",
        -1, &who, NULL);
    while (i < inlen) {
        while (i < inlen && (in[i] == ' ' || in[i] == '\t' || in[i] == '\n' || in[i] == '\r')) i++;
        if (i >= inlen) break;
        size_t s = i;
        while (i < inlen && in[i] != ' ' && in[i] != '\t' && in[i] != '\n' && in[i] != '\r') i++;
        uint64_t uid = 0;
        if (who) {
            sqlite3_reset(who);
            sqlite3_bind_text(who, 1, in + s, (int)(i - s), SQLITE_STATIC);
            if (sqlite3_step(who) == SQLITE_ROW) uid = (uint64_t)sqlite3_column_int64(who, 0);
        }
        char idtok[32] = "";
        if (uid) snprintf(idtok, sizeof idtok, " OR \"u%llu\")", (unsigned long long)uid);
        /* The whole token, its quotes, the joiner and any id part, or none of it. */
        size_t need = (tokens ? 5 : 0) + (uid ? 1 : 0) + 2 + strlen(idtok) + 1;
        for (size_t q = s; q < i; q++) need += in[q] == '"' ? 2 : 1;
        if (o + need >= outcap) break;
        if (tokens) { memcpy(out + o, " AND ", 5); o += 5; }
        if (uid) out[o++] = '(';
        out[o++] = '"';
        for (size_t q = s; q < i; q++) {
            if (in[q] == '"') out[o++] = '"';
            out[o++] = in[q];
        }
        out[o++] = '"';
        memcpy(out + o, idtok, strlen(idtok));
        o += strlen(idtok);
        tokens++;
    }
    sqlite3_finalize(who);
    out[o < outcap ? o : outcap - 1] = '\0';
    return tokens;
}

/* Full-text search over message bodies (REQ-080). Scoped to the channels the
 * user can read (public or a member, REQ-031); tombstones are excluded. Results
 * are FTS5 snippets, bounded by SEARCH_MAX, in the order asked for: newest
 * first, oldest first, or by relevance (bm25, best first, ties by id). Each
 * pages by a keyset (protocol.h, ocw_search), never an offset. */
ocd_dbres *ocd_dbw_process_search(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_SEARCH;

    char fts[1024];
    int have_text = (j->body && j->body_len > 0 &&
                     ocd_dbw_build_fts_query(db, (const char *)j->body, j->body_len, fts, sizeof fts) != 0);
    /* filters alone are a valid search — "everything alice posted in #design"
     * needs no words. Only a query with NEITHER text nor filters is empty. */
    int have_filter = (j->sq_from && j->sq_from[0]) || (j->sq_in && j->sq_in[0]) ||
                      j->sq_has || j->sq_after || j->sq_before;
    if (!have_text && !have_filter) return r;

    uint16_t lim = j->search_limit;
    if (lim == 0 || lim > SEARCH_MAX) lim = SEARCH_MAX;
    /* Nothing ranks a filters-only search: relevance is newest first there. */
    int sort = j->search_sort;
    if (sort != OCW_SEARCH_OLDEST && sort != OCW_SEARCH_RELEVANCE) sort = OCW_SEARCH_NEWEST;
    if (sort == OCW_SEARCH_RELEVANCE && !have_text) sort = OCW_SEARCH_NEWEST;
    /* The rank as it is compared and sent: an integer, so the cursor a client
     * hands back matches the row it came from exactly. bm25 is lower for a
     * better match. */
    const char *rank_sql = sort == OCW_SEARCH_RELEVANCE
        ? "CAST(ROUND(bm25(messages_fts) * 1000000.0) AS INTEGER)" : "0";

    /* Built up rather than one literal, because the FTS join must DISAPPEAR when there
     * is no text: `messages_fts MATCH ''` matches nothing, so a filters-only search
     * would silently return zero rows. */
    char sql[3072];
    int k = snprintf(sql, sizeof sql,
        "SELECT m.id, m.channel_id, m.author_id, m.created_at_ms, %s, "
        "       (SELECT ac.text_start FROM actions ac WHERE ac.message_id=m.id), %s "
        "FROM %s messages m %s "
        "JOIN channels c ON c.id = m.channel_id "
        "WHERE m.deleted_at_ms IS NULL "
        /* A call event (REQ-304) is history, not something anyone said. */
        "  AND m.kind = 0 AND c.e2e = 0 "
        "  AND (c.is_public=1 OR EXISTS(SELECT 1 FROM channel_members cm "
        "       WHERE cm.channel_id=m.channel_id AND cm.user_id=?2)) "
        /* Not what a block withheld from the searcher: search is no way round it. */
        "  AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id=?2 AND wm.message_id=m.id)" " AND" OCD_SQL_ABOVE_FLOOR("?2", "m.id") " ",
        /* A snippet is a window on the body that could open or close inside
         * a spoiler (MARKDOWN.md §1d): a body with one is excerpted whole,
         * through the helper, instead. */
        have_text ? "CASE WHEN oc_has_spoiler(m.body) THEN oc_excerpt(m.body,160) "
                    "ELSE snippet(messages_fts, 0, '', '', ' ... ', 12) END"
                  : "oc_excerpt(CASE WHEN (SELECT e2e FROM channels WHERE id=m.channel_id)=1 THEN '' ELSE COALESCE(m.body,'') END,160)",
        rank_sql,
        have_text ? "messages_fts JOIN" : "",
        have_text ? "ON m.id = messages_fts.rowid" : "");
    if (have_text) k += snprintf(sql + k, sizeof sql - (size_t)k, " AND messages_fts MATCH ?1 ");
    /* Keyset cursor, which is stable while people keep posting — an OFFSET
     * would skip or repeat rows as the table grows underneath: the rows after
     * the last one shown, in this order. */
    if (j->message_id) {
        if (sort == OCW_SEARCH_NEWEST)
            k += snprintf(sql + k, sizeof sql - (size_t)k, " AND m.id < ?4 ");
        else if (sort == OCW_SEARCH_OLDEST)
            k += snprintf(sql + k, sizeof sql - (size_t)k, " AND m.id > ?4 ");
        else
            /* The cursor row's rank as it is NOW: a message posted since the
             * last page moves every bm25 score (the count, the lengths, the
             * IDF), so the rank the client was sent would no longer sit where
             * its row does. Recomputed, both sides are measured alike; the
             * client's copy stands in when the row no longer matches. */
            k += snprintf(sql + k, sizeof sql - (size_t)k,
                          " AND (%s > COALESCE((SELECT CAST(ROUND(bm25(messages_fts) * 1000000.0) AS INTEGER) "
                          "                    FROM messages_fts WHERE messages_fts MATCH ?1 AND rowid = ?4), ?9) "
                          "      OR (%s = COALESCE((SELECT CAST(ROUND(bm25(messages_fts) * 1000000.0) AS INTEGER) "
                          "                    FROM messages_fts WHERE messages_fts MATCH ?1 AND rowid = ?4), ?9) "
                          "          AND m.id > ?4)) ", rank_sql, rank_sql);
    }
    if (j->sq_from && j->sq_from[0])
        k += snprintf(sql + k, sizeof sql - (size_t)k,
                      " AND m.author_id IN (SELECT id FROM users WHERE "
                      "     LOWER(COALESCE(display_name,''))=LOWER(?5) OR "
                      "     LOWER(COALESCE(email,''))=LOWER(?5)) ");
    if (j->sq_in && j->sq_in[0])
        k += snprintf(sql + k, sizeof sql - (size_t)k,
                      " AND LOWER(COALESCE(c.name,''))=LOWER(?6) ");
    /* One conversation by id (REQ-080): a DM's too, which has no name for in:
     * to match. Inside the read rule above, so one the searcher cannot read
     * gives nothing, as any other unreadable message does. A scope alone is
     * not a search: it needs text or a filter, as before. */
    if (j->sq_channel)
        k += snprintf(sql + k, sizeof sql - (size_t)k, " AND m.channel_id = ?10 ");
    /* What the searcher leaves out (REQ-081), unless the search names the
     * conversation: `in:` it, or scoped to it, always searches it. */
    if (!(j->sq_in && j->sq_in[0]) && !j->sq_channel)
        k += snprintf(sql + k, sizeof sql - (size_t)k,
                      " AND m.channel_id NOT IN (SELECT se.channel_id FROM search_excluded se WHERE se.user_id=?2) ");
    if (j->sq_has & 0x01u)   /* file: any attachment */
        k += snprintf(sql + k, sizeof sql - (size_t)k,
                      " AND EXISTS(SELECT 1 FROM attachments a WHERE a.message_id=m.id) ");
    if (j->sq_has & 0x04u)   /* image */
        k += snprintf(sql + k, sizeof sql - (size_t)k,
                      " AND EXISTS(SELECT 1 FROM attachments a WHERE a.message_id=m.id "
                      "            AND a.mime LIKE 'image/%%') ");
    if (j->sq_has & 0x08u)   /* video: by type, so an uploaded .mp4 counts as well as a recorded message */
        k += snprintf(sql + k, sizeof sql - (size_t)k,
                      " AND EXISTS(SELECT 1 FROM attachments a WHERE a.message_id=m.id "
                      "            AND a.mime LIKE 'video/%%') ");
    /* Beyond attachments (REQ-081): a reaction, a pin, a thread, saved by me. */
    if (j->sq_has & 0x10u)   /* has:reaction */
        k += snprintf(sql + k, sizeof sql - (size_t)k,
                      " AND EXISTS(SELECT 1 FROM reactions rx WHERE rx.message_id=m.id) ");
    if (j->sq_has & 0x20u)   /* has:pin */
        k += snprintf(sql + k, sizeof sql - (size_t)k,
                      " AND EXISTS(SELECT 1 FROM pins pn WHERE pn.message_id=m.id) ");
    if (j->sq_has & 0x40u)   /* is:thread: a reply, or a root with a reply */
        k += snprintf(sql + k, sizeof sql - (size_t)k,
                      " AND (m.parent_id IS NOT NULL OR EXISTS(SELECT 1 FROM messages tr "
                      "      WHERE tr.parent_id=m.id AND tr.deleted_at_ms IS NULL)) ");
    if (j->sq_has & 0x80u)   /* is:saved, by the searcher */
        k += snprintf(sql + k, sizeof sql - (size_t)k,
                      " AND EXISTS(SELECT 1 FROM saved_items sv WHERE sv.message_id=m.id AND sv.user_id=?2) ");
    if (j->sq_has & 0x02u)   /* link: cheap and honest — a substring, not a parser */
        /* CAST, because a message body is stored as a BLOB (sqlite3_bind_blob in
         * ocd_dbw_process_send: the bytes are UTF-8 and we never let SQLite reinterpret
         * them). LIKE on a BLOB is false for every pattern, so `has:link` matched
         * NOTHING — silently, which is the worst way for a filter to be wrong.
         * Found by fixing the test that was supposed to cover this: it asserted
         * r->n_replay, a field search never fills, so every count was zero and
         * every assertion passed. */
        k += snprintf(sql + k, sizeof sql - (size_t)k,
                      " AND (CAST(m.body AS TEXT) LIKE '%%http://%%' OR "
                      "      CAST(m.body AS TEXT) LIKE '%%https://%%') ");
    if (j->sq_after)  k += snprintf(sql + k, sizeof sql - (size_t)k, " AND m.created_at_ms >= ?7 ");
    if (j->sq_before) k += snprintf(sql + k, sizeof sql - (size_t)k, " AND m.created_at_ms <= ?8 ");
    snprintf(sql + k, sizeof sql - (size_t)k, " ORDER BY %s LIMIT ?3;",
             sort == OCW_SEARCH_OLDEST ? "m.id ASC" : sort == OCW_SEARCH_RELEVANCE ? "7, m.id ASC" : "m.id DESC");

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        return r;   /* malformed FTS query -> empty results, never a fatal error */
    }
    if (have_text) sqlite3_bind_text(st, 1, fts, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)lim);
    if (j->message_id) sqlite3_bind_int64(st, 4, (sqlite3_int64)j->message_id);
    if (j->sq_from && j->sq_from[0]) sqlite3_bind_text(st, 5, j->sq_from, -1, SQLITE_STATIC);
    if (j->sq_in && j->sq_in[0])     sqlite3_bind_text(st, 6, j->sq_in, -1, SQLITE_STATIC);
    if (j->sq_after)  sqlite3_bind_int64(st, 7, (sqlite3_int64)j->sq_after);
    if (j->sq_before) sqlite3_bind_int64(st, 8, (sqlite3_int64)j->sq_before);
    if (j->message_id && sort == OCW_SEARCH_RELEVANCE)
        sqlite3_bind_int64(st, 9, (sqlite3_int64)j->search_cursor_rank);
    if (j->sq_channel) sqlite3_bind_int64(st, 10, (sqlite3_int64)j->sq_channel);

    size_t cap = 8, n = 0;
    ocd_replay_msg *arr = malloc(cap * sizeof *arr);
    while (arr && sqlite3_step(st) == SQLITE_ROW) {
        if (n == cap) { cap *= 2; ocd_replay_msg *g = realloc(arr, cap * sizeof *arr); if (!g) break; arr = g; }
        ocd_replay_msg *m = &arr[n];
        memset(m, 0, sizeof *m);
        m->message_id  = (uint64_t)sqlite3_column_int64(st, 0);
        m->channel_id  = (uint64_t)sqlite3_column_int64(st, 1);
        m->author_id   = (uint64_t)sqlite3_column_int64(st, 2);
        m->server_time = (uint64_t)sqlite3_column_int64(st, 3);
        m->rank        = (int64_t)sqlite3_column_int64(st, 6);
        const unsigned char *snip = sqlite3_column_text(st, 4);
        int slen = sqlite3_column_bytes(st, 4);
        /* An action's snippet is cut from its action text (REQ-058). A snippet
         * that starts where the body does still holds the "/me" and its spaces,
         * which are exactly text_start bytes; one cut from further in has none. */
        if (sqlite3_column_type(st, 5) != SQLITE_NULL) {
            int ts = sqlite3_column_int(st, 5);
            m->action = 1;
            if (snip && ts > 3 && slen > ts && memcmp(snip, "/me", 3) == 0) {
                int sp = 3;
                while (sp < ts && snip[sp] == ' ') sp++;
                if (sp == ts) { snip += ts; slen -= ts; }
            }
        }
        if (snip && slen > 0) { m->body = malloc((size_t)slen); if (m->body) { memcpy(m->body, snip, (size_t)slen); m->body_len = (size_t)slen; } }
        n++;
    }
    sqlite3_finalize(st);
    /* Snippets (REQ-226): a title or the first OCW_SNIPPET_INDEX_MAX bytes of
     * one find the message carrying it, read under the same gate. They join
     * the first page of a plain text search, newest first, after the message
     * hits and without repeating one; a filtered or later page is the
     * messages' alone, since those filters and cursors are the messages'. */
    if (arr && have_text && !have_filter && !j->sq_channel && !j->message_id && n < lim &&
        sqlite3_prepare_v2(db,
            "SELECT m.id, m.channel_id, m.author_id, m.created_at_ms, md.title, md.kind, "
            "       snippet(snippets_fts, 1, '', '', ' ... ', 10) "
            "  FROM snippets_fts s JOIN attachments a ON a.id = s.rowid "
            "  JOIN attachment_media md ON md.attachment_id = a.id "
            "  JOIN messages m ON m.id = a.message_id "
            "  JOIN channels c ON c.id = m.channel_id "
            " WHERE snippets_fts MATCH ?1 AND m.deleted_at_ms IS NULL AND a.reclaimed_at_ms = 0 "
            "   AND c.e2e = 0 "
            "   AND (c.is_public=1 OR EXISTS(SELECT 1 FROM channel_members cm "
            "        WHERE cm.channel_id=m.channel_id AND cm.user_id=?2)) "
            "   AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id=?2 AND wm.message_id=m.id)" " AND" OCD_SQL_ABOVE_FLOOR("?2", "m.id") " "
            "   AND m.channel_id NOT IN (SELECT se.channel_id FROM search_excluded se WHERE se.user_id=?2) "
            " ORDER BY m.id DESC LIMIT ?3;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, fts, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)lim);
        while (n < lim && sqlite3_step(st) == SQLITE_ROW) {
            uint64_t id = (uint64_t)sqlite3_column_int64(st, 0);
            int dup = 0;
            for (size_t q = 0; q < n && !dup; q++) dup = arr[q].message_id == id;
            if (dup) continue;
            if (n == cap) { cap *= 2; ocd_replay_msg *g = realloc(arr, cap * sizeof *arr); if (!g) break; arr = g; }
            ocd_replay_msg *m = &arr[n];
            memset(m, 0, sizeof *m);
            m->message_id  = id;
            m->channel_id  = (uint64_t)sqlite3_column_int64(st, 1);
            m->author_id   = (uint64_t)sqlite3_column_int64(st, 2);
            m->server_time = (uint64_t)sqlite3_column_int64(st, 3);
            const char *tt = (const char *)sqlite3_column_text(st, 4);
            char line[OCW_SNIPPET_TITLE_MAX + 16];
            /* A video message's words are its transcript's: the hit says so. */
            int video = sqlite3_column_int(st, 5) == OCW_MEDIA_VIDEO_MESSAGE;
            const char *sn = (const char *)sqlite3_column_text(st, 6);
            int ll = video ? snprintf(line, sizeof line, "Video message, in transcript: %.80s", sn ? sn : "")
                           : snprintf(line, sizeof line, "Snippet: %s", tt ? tt : "");
            if (ll > 0) {
                m->body = malloc((size_t)ll);
                if (m->body) { memcpy(m->body, line, (size_t)ll); m->body_len = (size_t)ll; }
            }
            n++;
        }
        sqlite3_finalize(st);
    }
    /* A call's transcript (CALLS.md §1): its lines are found by the call's
     * people, joining the first page of a plain text search as snippets do,
     * newest call first. A hit names the call and the line, which its page
     * opens at. */
    if (arr && have_text && !have_filter && !j->sq_channel && !j->message_id && n < lim &&
        sqlite3_prepare_v2(db,
            "SELECT l.id, t.call_id, COALESCE((SELECT ch.id FROM channels ch WHERE ch.call_id=t.call_id),0),"
            "       COALESCE(l.speaker,0), c.started_at_ms + l.start_ms,"
            "       snippet(call_transcripts_fts, 0, '', '', ' ... ', 12)"
            "  FROM call_transcripts_fts f JOIN call_transcript_lines l ON l.id = f.rowid"
            "  JOIN call_transcripts t ON t.id = l.transcript_id"
            "  JOIN calls c ON c.id = t.call_id"
            " WHERE call_transcripts_fts MATCH ?1"
            "   AND EXISTS(SELECT 1 FROM call_invitees i WHERE i.call_id=t.call_id AND i.user_id=?2)"
            " ORDER BY c.started_at_ms DESC, l.start_ms LIMIT ?3;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, fts, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)lim);
        while (n < lim && sqlite3_step(st) == SQLITE_ROW) {
            if (n == cap) { cap *= 2; ocd_replay_msg *g = realloc(arr, cap * sizeof *arr); if (!g) break; arr = g; }
            ocd_replay_msg *m = &arr[n];
            memset(m, 0, sizeof *m);
            m->call_line   = (uint64_t)sqlite3_column_int64(st, 0);
            m->call_id     = (uint64_t)sqlite3_column_int64(st, 1);
            m->channel_id  = (uint64_t)sqlite3_column_int64(st, 2);
            m->author_id   = (uint64_t)sqlite3_column_int64(st, 3);
            m->server_time = (uint64_t)sqlite3_column_int64(st, 4);
            const void *sn = sqlite3_column_text(st, 5);
            int sl = sqlite3_column_bytes(st, 5);
            if (sn && sl > 0 && (m->body = malloc((size_t)sl)) != NULL) { memcpy(m->body, sn, (size_t)sl); m->body_len = (size_t)sl; }
            n++;
        }
        sqlite3_finalize(st);
    }
    r->search = arr;
    r->n_search = n;
    r->truncated = (n >= lim);   /* filled the requested limit -> maybe more */
    for (size_t i = 0; i < n; i++) if (arr[i].message_id) ocd_dbw_append_todo(db, r, arr[i].message_id);   /* each list as it stands */
    return r;
}

/* Whether I share my read receipts (REQ-090), set or asked. Turning it on
 * starts from now: what I read before is never shown. */
ocd_dbres *ocd_dbw_process_read_receipts(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_READ_RECEIPTS;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    sqlite3_stmt *st = NULL;
    if (j->receipts_op != OCW_RECEIPTS_ASK) {
        sqlite3_prepare_v2(db,
            "UPDATE users SET share_receipts=?2, "
            "  receipts_since_ms = CASE WHEN ?2 = 1 AND share_receipts = 0 AND receipts_since_ms >= 0 "
            "                           THEN ?3 ELSE receipts_since_ms END WHERE id=?1;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int(st, 2, j->receipts_op ? 1 : 0);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    r->rc_asked = j->receipts_op == OCW_RECEIPTS_ASK;
    sqlite3_prepare_v2(db, "SELECT share_receipts FROM users WHERE id=?1;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    r->rc_share = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 1;
    sqlite3_finalize(st);
    return r;
}

/* Catch-up (OCW_MSG_MARK_ALL_READ, REQ-238): advance every one of this user's memberships
 * to that channel's newest message, in one transaction.
 *
 * The target is read from the DATABASE, not from the client: "everything" means
 * everything the daemon holds when the request arrives, so a message that landed
 * while the frame was in flight is included rather than left as a single stubborn
 * unread the user already tried to clear.
 *
 * Only channels that actually MOVE produce a result, for the reason the single
 * ack has: a replayed catch-up must not fan a cursor nobody advanced. The
 * results are chained and the whole chain is queued at once (push_result_done), so
 * sixty channels are one job and one wake rather than sixty of each. */
ocd_dbres *ocd_dbw_process_mark_all_read(sqlite3 *db, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    ocd_dbres *head = NULL, *tail = NULL;
    struct { uint64_t channel_id, message_id; } *adv = NULL;
    size_t cap = 0, n = 0;

    /* Every membership whose newest message is past this user's cursor, with the
     * id to advance to. One query: the loop that follows must not ask the
     * database a question per channel, which is the cost this op exists to
     * remove. A channel with no messages has no MAX and is skipped by the
     * comparison, not by a special case. */
    sqlite3_prepare_v2(db,
        "SELECT cm.channel_id, MAX(m.id) AS newest "
        "FROM channel_members cm "
        "JOIN messages m ON m.channel_id = cm.channel_id "
        "LEFT JOIN delivery_cursors dc "
        "  ON dc.channel_id = cm.channel_id AND dc.user_id = cm.user_id "
        "WHERE cm.user_id = ? "
        "GROUP BY cm.channel_id "
        "HAVING newest > COALESCE(dc.message_id, 0);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (n == cap) {
            size_t nc = cap ? cap * 2 : 16;
            void *g = realloc(adv, nc * sizeof *adv);
            if (!g) break;
            adv = g; cap = nc;
        }
        adv[n].channel_id = (uint64_t)sqlite3_column_int64(st, 0);
        adv[n].message_id = (uint64_t)sqlite3_column_int64(st, 1);
        n++;
    }
    sqlite3_finalize(st);
    if (!n) { free(adv); return NULL; }

    uint64_t now = dbw_now_ms();
    sqlite3_prepare_v2(db,
        "INSERT INTO delivery_cursors(user_id,channel_id,message_id,updated_at_ms) "
        "VALUES(?,?,?,?) ON CONFLICT(user_id,channel_id) DO UPDATE SET "
        "message_id=MAX(message_id,excluded.message_id), updated_at_ms=excluded.updated_at_ms;",
        -1, &st, NULL);
    for (size_t i = 0; i < n; i++) {
        sqlite3_reset(st);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)adv[i].channel_id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)adv[i].message_id);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)now);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);

    for (size_t i = 0; i < n; i++) {
        ocd_dbres *r = ocd_dbw_read_cursor_result(db, j->conn_id, j->user_id,
                                         adv[i].channel_id, adv[i].message_id);
        if (!r) continue;
        if (tail) tail->next = r; else head = r;
        tail = r;
    }
    free(adv);
    return head;
}

/* Replay messages newer than each cursor, for channels the user belongs to,
 * bounded by BACKFILL_MAX total (REQ-101, PROTOCOL.md §6). A request with no
 * cursors (count=0) sends every member channel its newest page, as a cursor of
 * 0 would; a non-empty list covers only the channels it names. */
static size_t search_rows(sqlite3 *db, uint64_t chan, uint64_t user, uint64_t before, uint64_t after, size_t lim,
                          ocd_replay_msg **arrp, size_t *np, size_t *capp);   /* below */

ocd_dbres *ocd_dbw_process_backfill(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_BACKFILL_OK;

    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT COALESCE(MAX(id),0) FROM messages;", -1, &st, NULL);
    if (sqlite3_step(st) == SQLITE_ROW) r->high_water = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);

    size_t cap = 16, n = 0;
    ocd_replay_msg *arr = malloc(cap * sizeof *arr);
    if (!arr) return r;

    /* Effective cursors: the client's explicit list (channels left out of it
     * are skipped), or — when it sent none — every member channel with a
     * cursor of 0, which the loop below turns into its newest page. */
    const ocd_bf_cursor *curs = j->cursors;
    size_t ncurs = j->n_cursors;
    ocd_bf_cursor *derived = NULL;
    if (ncurs == 0) {
        /* Every member channel, each with a cursor of 0 — "I hold no history".
         * The per-channel loop below turns that into the channel's newest page.
         *
         * These must NOT be seeded from delivery_cursors. A cursorless request
         * comes from a client that has nothing (ARCH-88), and resuming a
         * caught-up user from where they last read sends them nothing at all. */
        sqlite3_prepare_v2(db,
            "SELECT cm.channel_id, 0 FROM channel_members cm "
            "WHERE cm.user_id=? ORDER BY cm.channel_id;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        size_t dcap = 8, dn = 0;
        derived = malloc(dcap * sizeof *derived);
        while (derived && sqlite3_step(st) == SQLITE_ROW) {
            if (dn == dcap) { dcap *= 2; ocd_bf_cursor *g = realloc(derived, dcap * sizeof *derived); if (!g) break; derived = g; }
            derived[dn].channel_id = (uint64_t)sqlite3_column_int64(st, 0);
            derived[dn].after_message_id = (uint64_t)sqlite3_column_int64(st, 1);
            dn++;
        }
        sqlite3_finalize(st);
        curs = derived; ncurs = dn;
    }

    for (size_t ci = 0; ci < ncurs && n < BACKFILL_MAX; ci++) {
        uint64_t ch = curs[ci].channel_id;
        if (!ocd_dbw_channel_read_access(db, ch, j->user_id)) continue;
        if (ocd_dbw_search_channel(db, ch, NULL, 0, NULL, NULL)) {
            /* A search channel: what its query finds (SEARCH-CHANNELS.md) --
             * after the cursor, or its newest page for a client holding none. */
            uint64_t aft = curs[ci].after_message_id;
            if (aft) search_rows(db, ch, j->user_id, 0, aft, BACKFILL_MAX - n, &arr, &n, &cap);
            else search_rows(db, ch, j->user_id, (uint64_t)INT64_MAX, 0,
                             BACKFILL_TAIL < BACKFILL_MAX - n ? BACKFILL_TAIL : BACKFILL_MAX - n, &arr, &n, &cap);
            continue;
        }

        /* A cursor of 0 means "I hold no history" — a client that keeps no local
         * state (ARCH-88). Such a client wants the channel's NEWEST page, so
         * replay the tail: the last BACKFILL_TAIL top-level messages.
         *
         * It must NOT resume from the user's stored read cursor. That cursor is
         * where they last read TO, so a caught-up user would be sent nothing at
         * all and would stare at an empty channel on every launch — which is
         * exactly what a cacheless client did before this. The read cursor still
         * matters, but for placing the unread divider (REQ-236), not for choosing
         * which messages exist. A user who is far behind likewise gets the newest
         * page rather than the oldest unread one; older history is paged in by
         * scrolling back.
         *
         * A non-zero cursor keeps its literal meaning — "strictly after this" —
         * because a reconnecting client that still holds history wants only what
         * it missed, with no duplicate replay. */
        uint64_t after = curs[ci].after_message_id;
        if (after == 0) {
            sqlite3_stmt *cst = NULL;
            if (sqlite3_prepare_v2(db,
                    "SELECT COALESCE(MIN(id),0) FROM "
                    "  (SELECT id FROM messages WHERE channel_id=? AND (parent_id IS NULL OR also_channel=1) "
                    "   ORDER BY id DESC LIMIT ?);", -1, &cst, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(cst, 1, (sqlite3_int64)ch);
                sqlite3_bind_int64(cst, 2, (sqlite3_int64)BACKFILL_TAIL);
                if (sqlite3_step(cst) == SQLITE_ROW) {
                    uint64_t first = (uint64_t)sqlite3_column_int64(cst, 0);
                    if (first > 0) after = first - 1;   /* 0 stays 0: empty channel */
                }
                sqlite3_finalize(cst);
            }
        }

        /* Only top-level messages are replayed to the main scroll (REQ-060);
         * thread replies (parent_id set) are fetched per-thread via LIST_THREAD.
         * Each row also carries its thread reply count + latest-reply time so the
         * net thread can emit a THREAD_META for parents that have replies. */
        sqlite3_prepare_v2(db,
            "SELECT m.id, m.author_id, m.created_at_ms, m.body, "
            "  (SELECT COUNT(*) FROM messages c WHERE c.parent_id=m.id), "
            "  (SELECT COALESCE(MAX(c.created_at_ms),0) FROM messages c WHERE c.parent_id=m.id), "
            /* The display name to show: a webhook label overrides (REQ-170),
             * else the author's display_name (ARCH-74 client shows names). */
            "  COALESCE(NULLIF(m.author_name,''), u.display_name, ''), "
            /* Pin state travels with the message: a BROADCAST has no field for
             * it, so a reconnecting client would otherwise lose every pin. */
            "  COALESCE(p.pinned_by,0), COALESCE(p.created_at_ms,0), "
            /* And this user's saved-for-later state, for the same reason. LEFT
             * JOIN rather than EXISTS so the timestamp comes with it, and keyed on
             * the REQUESTING user because a saved item is private (REQ-231). */
            "  COALESCE(s.created_at_ms,0), m.kind, "
            /* And whether this user folded it away, for the same reason. */
            "  EXISTS(SELECT 1 FROM collapsed_messages cm WHERE cm.message_id = m.id AND cm.user_id = ?4), "
            /* A reply also posted to the channel is here with its thread (REQ-062). */
            "  COALESCE(m.parent_id,0) "
            "FROM messages m LEFT JOIN users u ON u.id = m.author_id "
            "                LEFT JOIN pins  p ON p.message_id = m.id "
            "                LEFT JOIN saved_items s ON s.message_id = m.id AND s.user_id = ?4 "
            /* Every marker numbered explicitly. An anonymous `?` takes the next
             * unused index, so introducing ?4 ABOVE these silently renumbered them
             * to 5, 6 and 7 — the binds still succeeded, the query saw NULLs, and
             * backfill returned nothing. 36 tests caught it; reading would not
             * have. */
            "WHERE m.channel_id=?1 AND m.id>?2 AND (m.parent_id IS NULL OR m.also_channel=1) "
            /* Not what was withheld from this reader by a block, ever. */
            "  AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id=?4 AND wm.message_id=m.id)" " AND" OCD_SQL_ABOVE_FLOOR("?4", "m.id") " "
            "ORDER BY m.id LIMIT ?3;", -1, &st, NULL);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)ch);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)after);   /* resolved above */
        sqlite3_bind_int64(st, 3, (sqlite3_int64)(BACKFILL_MAX - n));
        while (sqlite3_step(st) == SQLITE_ROW && n < BACKFILL_MAX) {
            if (n == cap) {
                cap *= 2;
                ocd_replay_msg *g = realloc(arr, cap * sizeof *arr);
                if (!g) break;
                arr = g;
            }
            ocd_replay_msg *m = &arr[n];
            memset(m, 0, sizeof *m);
            m->message_id  = (uint64_t)sqlite3_column_int64(st, 0);
            m->channel_id  = ch;
            m->author_id   = (uint64_t)sqlite3_column_int64(st, 1);
            m->server_time = (uint64_t)sqlite3_column_int64(st, 2);
            const void *b = sqlite3_column_blob(st, 3);
            int blen = sqlite3_column_bytes(st, 3);
            if (b && blen > 0) {
                m->body = malloc((size_t)blen);
                if (m->body) { memcpy(m->body, b, (size_t)blen); m->body_len = (size_t)blen; }
            }
            m->reply_count   = (uint32_t)sqlite3_column_int64(st, 4);
            m->last_reply_at = (uint64_t)sqlite3_column_int64(st, 5);
            const char *an = (const char *)sqlite3_column_text(st, 6);
            if (an && an[0]) m->author_name = strdup(an);   /* webhook display name (REQ-170) */
            m->pinned_by = (uint64_t)sqlite3_column_int64(st, 7);
            m->pinned_at = (uint64_t)sqlite3_column_int64(st, 8);
            m->saved_at  = (uint64_t)sqlite3_column_int64(st, 9);
            m->saved     = m->saved_at != 0;
            m->kind      = (uint8_t)sqlite3_column_int(st, 10);
            m->via       = message_via(db, m->message_id);
            message_face(db, m->message_id, NULL, &m->author_icon);
            m->blocks    = ocd_dbw_message_blocks(db, m->message_id);
            m->broadcast_stored = ocd_dbw_broadcast_stored(db, m->message_id);
            m->collapsed = (uint8_t)sqlite3_column_int(st, 11);
            m->parent_id = (uint64_t)sqlite3_column_int64(st, 12);
            /* Re-attach the message's linked attachments so a reconnecting client
             * sees them inline, not just live members (REQ-140). */
            ocd_dbw_load_message_attachments(db, m->message_id, m->attach, &m->n_attach);
            n++;
        }
        sqlite3_finalize(st);
    }
    free(derived);
    replay_edited(db, arr, n);
    r->replay = arr;
    r->n_replay = n;
    r->truncated = (n >= BACKFILL_MAX);   /* hit the per-response cap */

    /* Reactions and unfurls for the window just built. Both are shared with the
     * history page (§6.3), so the two replay paths cannot drift. */
    fill_replay_repliers(db, r);
    fill_replay_reactions(db, r, j->user_id);
    fill_replay_unfurls(db, r);
    fill_replay_forwards(db, r);
    fill_replay_actions(db, r);
    fill_replay_polls(db, r, j->user_id);   /* REQ-225 */
    fill_replay_reminders(db, r, j->user_id);   /* REQ-283 */
    fill_replay_todos(db, r);
    fill_replay_calls(db, r);
    return r;
}

/* Jump to a date: the first message at or after `find_at_ms` in a conversation's
 * main scroll, or in one thread of it; the last before it when none is later
 * (found_exact 0); none at all, message_id 0. Read under the gate history uses,
 * so it finds nothing a reader could not scroll to. */
ocd_dbres *ocd_dbw_process_find_at_time(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    uint8_t pub = 0;
    if (!ocd_dbw_channel_exists(db, j->channel_id, &pub)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r;
    }
    if (!ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    r->type = OCD_RES_FOUND_AT_TIME;
    r->channel_id = j->channel_id;
    r->parent_id = j->parent_id;
    /* A thread is its root and its replies: the root is where it begins. */
    static const char *const q[2][2] = {
        { "SELECT id, created_at_ms FROM messages WHERE channel_id=?1 AND parent_id IS NULL "
          "AND created_at_ms>=?2 ORDER BY created_at_ms, id LIMIT 1;",
          "SELECT id, created_at_ms FROM messages WHERE channel_id=?1 AND parent_id IS NULL "
          "AND created_at_ms<?2 ORDER BY created_at_ms DESC, id DESC LIMIT 1;" },
        { "SELECT id, created_at_ms FROM messages WHERE channel_id=?1 AND (id=?3 OR parent_id=?3) "
          "AND created_at_ms>=?2 ORDER BY created_at_ms, id LIMIT 1;",
          "SELECT id, created_at_ms FROM messages WHERE channel_id=?1 AND (id=?3 OR parent_id=?3) "
          "AND created_at_ms<?2 ORDER BY created_at_ms DESC, id DESC LIMIT 1;" },
    };
    int th = j->parent_id != 0;
    for (int k = 0; k < 2 && !r->message_id; k++) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, q[th][k], -1, &st, NULL) != SQLITE_OK) break;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->find_at_ms);
        if (th) sqlite3_bind_int64(st, 3, (sqlite3_int64)j->parent_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            r->message_id  = (uint64_t)sqlite3_column_int64(st, 0);
            r->server_time = (uint64_t)sqlite3_column_int64(st, 1);
            r->found_exact = (uint8_t)(k == 0);
        }
        sqlite3_finalize(st);
    }
    return r;
}

/* Page backwards through one channel (§6.3): the newest `search_limit`
 * top-level messages strictly older than `message_id`. Answers with the same
 * BACKFILL_OK shape as the forward replay, so the net thread needs no new
 * emit path and the client folds the rows in the same way.
 *
 * `truncated` here means "there is more above this page", which is what lets a
 * client stop asking at the top of the channel instead of retrying forever. */
ocd_dbres *ocd_dbw_process_history(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_BACKFILL_OK;
    r->channel_id = j->channel_id;
    /* A link names the channel a message was in when it was copied; a moved
     * message (REQ-053) is read where it is now, for a reader who may. */
    uint64_t chan = j->channel_id;
    if (j->hist_around && j->message_id) {
        sqlite3_stmt *ls = NULL;
        if (sqlite3_prepare_v2(db, "SELECT channel_id FROM messages WHERE id=?1;", -1, &ls, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(ls, 1, (sqlite3_int64)j->message_id);
            if (sqlite3_step(ls) == SQLITE_ROW) chan = (uint64_t)sqlite3_column_int64(ls, 0);
            sqlite3_finalize(ls);
        }
        if (chan != j->channel_id && ocd_dbw_channel_read_access(db, chan, j->user_id)) r->channel_id = chan;
        else chan = j->channel_id;
    }
    if (!ocd_dbw_channel_read_access(db, chan, j->user_id)) return r;
    /* A search channel's page is what its query matches (SEARCH-CHANNELS.md). */
    if (ocd_dbw_search_channel(db, chan, NULL, 0, NULL, NULL)) return ocd_dbw_search_channel_page(db, j, r);

    uint16_t lim = j->search_limit;
    if (lim == 0 || lim > BACKFILL_TAIL) lim = BACKFILL_TAIL;
    uint64_t before = j->message_id ? j->message_id : (uint64_t)INT64_MAX;
    /* `around` splits the budget either side of the target, so ?3 is half. */
    if (j->hist_around) { before = j->message_id; if (lim > 1) lim = (uint16_t)(lim / 2); }

    sqlite3_stmt *st = NULL;
    /* Two modes, one replay (ARCH-96). Both select the same columns and both end
     * ascending, which is the order a replay must arrive in for the client's
     * high-water dedup to behave — only the window differs:
     *
     *   page   — the newest `limit` messages OLDER than `before` (§6.3).
     *   around — half either side of an id, so a permalink lands mid-screen
     *            with context rather than pinned to an edge (REQ-232).
     *
     * The projection is spelled once and shared, because every field in it —
     * reply counts, the webhook author-name override, attachments loaded below —
     * has been a bug in the replay path at least once, and a second copy is a
     * second place to forget one. */
#define HIST_COLS \
    "  SELECT m.id AS id, m.author_id AS author_id, m.created_at_ms AS created_at_ms," \
    "         m.body AS body," \
    "         (SELECT COUNT(*) FROM messages c WHERE c.parent_id=m.id) AS reply_count," \
    "         (SELECT COALESCE(MAX(c.created_at_ms),0) FROM messages c WHERE c.parent_id=m.id) AS last_reply," \
    "         COALESCE(NULLIF(m.author_name,''), u.display_name, '') AS author_name," \
    /* Pin and saved state, exactly as the reconnect replay carries them: a
     * BROADCAST has no field for either, so a client that keeps nothing
     * (ARCH-88) loses both on any reload that is not a reconnect — which is
     * every scroll-back and every permalink. `saved` is keyed on the REQUESTING
     * user because it is private (REQ-231), where a pin belongs to the channel. */ \
    "         COALESCE(p.pinned_by,0) AS pinned_by," \
    "         COALESCE(p.created_at_ms,0) AS pinned_at," \
    "         COALESCE(s.created_at_ms,0) AS saved_at," \
    "         m.kind AS kind," \
    "         EXISTS(SELECT 1 FROM collapsed_messages cm WHERE cm.message_id = m.id AND cm.user_id = ?4) AS collapsed," \
    "         COALESCE(m.parent_id,0) AS parent_id" \
    "    FROM messages m LEFT JOIN users u ON u.id = m.author_id" \
    "                    LEFT JOIN pins p ON p.message_id = m.id" \
    "                    LEFT JOIN saved_items s ON s.message_id = m.id AND s.user_id = ?4"
    /* What a block withheld from this reader stays out of every page of it. */
#define HIST_NOT_WITHHELD \
    " AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id = ?4 AND wm.message_id = m.id)" " AND" OCD_SQL_ABOVE_FLOOR("?4", "m.id") ""

    const char *sql = j->hist_around
        ? "SELECT id, author_id, created_at_ms, body, reply_count, last_reply, author_name,"
          "       pinned_by, pinned_at, saved_at, kind, collapsed, parent_id FROM ("
          "  SELECT * FROM (" HIST_COLS
          "   WHERE m.channel_id=?1 AND (m.parent_id IS NULL OR m.also_channel=1) AND m.id<=?2" HIST_NOT_WITHHELD
          "   ORDER BY m.id DESC LIMIT ?3)"
          "  UNION ALL"
          "  SELECT * FROM (" HIST_COLS
          "   WHERE m.channel_id=?1 AND (m.parent_id IS NULL OR m.also_channel=1) AND m.id>?2" HIST_NOT_WITHHELD
          "   ORDER BY m.id ASC LIMIT ?3)"
          ") ORDER BY id;"
        : "SELECT id, author_id, created_at_ms, body, reply_count, last_reply, author_name,"
          "       pinned_by, pinned_at, saved_at, kind, collapsed, parent_id FROM ("
          HIST_COLS
          "   WHERE m.channel_id=?1 AND m.id<?2 AND (m.parent_id IS NULL OR m.also_channel=1)" HIST_NOT_WITHHELD
          "   ORDER BY m.id DESC LIMIT ?3"
          ") ORDER BY id;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
        return r;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)chan);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)before);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)lim);
    /* Numbered explicitly, like the backfill query: an anonymous marker takes
     * the next unused index, so adding one inside HIST_COLS would silently
     * renumber the three above and the query would see NULLs. */
    sqlite3_bind_int64(st, 4, (sqlite3_int64)j->user_id);

    size_t cap = 16, n = 0;
    ocd_replay_msg *arr = malloc(cap * sizeof *arr);
    while (arr && sqlite3_step(st) == SQLITE_ROW) {
        if (n == cap) {
            cap *= 2;
            ocd_replay_msg *g = realloc(arr, cap * sizeof *arr);
            if (!g) break;
            arr = g;
        }
        ocd_replay_msg *m = &arr[n];
        memset(m, 0, sizeof *m);
        m->message_id  = (uint64_t)sqlite3_column_int64(st, 0);
        m->channel_id  = chan;
        m->author_id   = (uint64_t)sqlite3_column_int64(st, 1);
        m->server_time = (uint64_t)sqlite3_column_int64(st, 2);
        const void *b = sqlite3_column_blob(st, 3);
        int blen = sqlite3_column_bytes(st, 3);
        if (b && blen > 0) {
            m->body = malloc((size_t)blen);
            if (m->body) { memcpy(m->body, b, (size_t)blen); m->body_len = (size_t)blen; }
        }
        m->reply_count   = (uint32_t)sqlite3_column_int64(st, 4);
        m->last_reply_at = (uint64_t)sqlite3_column_int64(st, 5);
        const char *an = (const char *)sqlite3_column_text(st, 6);
        if (an && an[0]) m->author_name = strdup(an);
        m->pinned_by = (uint64_t)sqlite3_column_int64(st, 7);
        m->pinned_at = (uint64_t)sqlite3_column_int64(st, 8);
        m->saved_at  = (uint64_t)sqlite3_column_int64(st, 9);
        m->saved     = m->saved_at != 0;
        m->kind      = (uint8_t)sqlite3_column_int(st, 10);
        m->via       = message_via(db, m->message_id);
        message_face(db, m->message_id, NULL, &m->author_icon);
        m->blocks    = ocd_dbw_message_blocks(db, m->message_id);
        m->broadcast_stored = ocd_dbw_broadcast_stored(db, m->message_id);
        m->collapsed = (uint8_t)sqlite3_column_int(st, 11);
        m->parent_id = (uint64_t)sqlite3_column_int64(st, 12);
        ocd_dbw_load_message_attachments(db, m->message_id, m->attach, &m->n_attach);
        n++;
    }
    sqlite3_finalize(st);
    replay_edited(db, arr, n);
    r->replay = arr;
    r->n_replay = n;

    /* Anything older still? Answered from the oldest row we just took. */
    if (n > 0) {
        sqlite3_stmt *mt = NULL;
        if (sqlite3_prepare_v2(db,
                "SELECT EXISTS(SELECT 1 FROM messages WHERE channel_id=?1 AND id<?2 "
                "AND (parent_id IS NULL OR also_channel=1));", -1, &mt, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(mt, 1, (sqlite3_int64)chan);
            sqlite3_bind_int64(mt, 2, (sqlite3_int64)arr[0].message_id);
            if (sqlite3_step(mt) == SQLITE_ROW)
                r->truncated = (uint8_t)sqlite3_column_int(mt, 0);
            sqlite3_finalize(mt);
        }
    }
    /* The same two fills the reconnect replay runs. Reactions were absent here
     * entirely, which is what made a scroll-back or a permalink render messages
     * permanently without them. */
    fill_replay_repliers(db, r);
    fill_replay_reactions(db, r, j->user_id);
    fill_replay_unfurls(db, r);
    fill_replay_forwards(db, r);
    fill_replay_actions(db, r);
    fill_replay_polls(db, r, j->user_id);   /* REQ-225 */
    fill_replay_reminders(db, r, j->user_id);   /* REQ-283 */
    fill_replay_todos(db, r);
    fill_replay_calls(db, r);
    return r;
}

/* A search channel's rows (SEARCH-CHANNELS.md): its own notices, and what its
 * query matches within its scope -- public channels, and for a personal one
 * what its creator may read -- never a deleted message, an encrypted DM's or
 * a call's chat's, each shown as the search channel's own, at the top level.
 * The newest `lim` older than `before` (a page), or when `after` is set those
 * newer than it, oldest first; appended ascending to *arr. How many. */
static size_t search_rows(sqlite3 *db, uint64_t chan, uint64_t user, uint64_t before, uint64_t after, size_t lim,
                          ocd_replay_msg **arrp, size_t *np, size_t *capp) {
    char q[OCW_SEARCH_QUERY_MAX + 1], fts[1024];
    int scope = 0;
    uint64_t creator = 0;
    if (!ocd_dbw_search_channel(db, chan, q, sizeof q, &scope, &creator)) return 0;
    if (ocd_dbw_build_fts_query(db, q, strlen(q), fts, sizeof fts) == 0) fts[0] = '\0';
#define SC_WHERE \
        "   WHERE m.deleted_at_ms IS NULL AND (" \
        "     m.channel_id=?1" \
        "     OR (?5<>'' AND m.id IN (SELECT rowid FROM messages_fts WHERE messages_fts MATCH ?5)" \
        "         AND m.channel_id IN (SELECT c.id FROM channels c WHERE c.e2e=0 AND c.call_id IS NULL AND (" \
        "             (c.kind='channel' AND c.is_public=1)" \
        "             OR (?6=1 AND c.kind IN ('channel','dm') AND EXISTS(" \
        "                 SELECT 1 FROM channel_members cm WHERE cm.channel_id=c.id AND cm.user_id=?7))))))" \
        HIST_NOT_WITHHELD
    static const char PAGE[] =
        "SELECT id, author_id, created_at_ms, body, author_name, kind, collapsed FROM ("
        HIST_COLS SC_WHERE " AND m.id<?2 ORDER BY m.id DESC LIMIT ?3) ORDER BY id;";
    static const char AFTER[] =
        "SELECT id, author_id, created_at_ms, body, author_name, kind, collapsed FROM ("
        HIST_COLS SC_WHERE " AND m.id>?2 ORDER BY m.id ASC LIMIT ?3) ORDER BY id;";
#undef SC_WHERE
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, after ? AFTER : PAGE, -1, &st, NULL) != SQLITE_OK) return 0;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)chan);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)(after ? after : before));
    sqlite3_bind_int64(st, 3, (sqlite3_int64)lim);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)user);
    sqlite3_bind_text(st, 5, fts, -1, SQLITE_STATIC);
    sqlite3_bind_int(st, 6, scope);
    sqlite3_bind_int64(st, 7, (sqlite3_int64)creator);
    size_t got = 0;
    while (*arrp && sqlite3_step(st) == SQLITE_ROW) {
        if (*np == *capp) {
            size_t nc = *capp ? *capp * 2 : 16;
            ocd_replay_msg *g = realloc(*arrp, nc * sizeof *g);
            if (!g) break;
            *arrp = g; *capp = nc;
        }
        ocd_replay_msg *m = &(*arrp)[*np];
        memset(m, 0, sizeof *m);
        m->message_id  = (uint64_t)sqlite3_column_int64(st, 0);
        m->channel_id  = chan;                 /* shown as the search channel's own */
        m->author_id   = (uint64_t)sqlite3_column_int64(st, 1);
        m->server_time = (uint64_t)sqlite3_column_int64(st, 2);
        const void *b = sqlite3_column_blob(st, 3);
        int blen = sqlite3_column_bytes(st, 3);
        if (b && blen > 0) {
            m->body = malloc((size_t)blen);
            if (m->body) { memcpy(m->body, b, (size_t)blen); m->body_len = (size_t)blen; }
        }
        const char *an = (const char *)sqlite3_column_text(st, 4);
        if (an && an[0]) m->author_name = strdup(an);
        m->kind      = (uint8_t)sqlite3_column_int(st, 5);
        m->collapsed = (uint8_t)sqlite3_column_int(st, 6);
        m->via       = message_via(db, m->message_id);
        message_face(db, m->message_id, NULL, &m->author_icon);
        m->blocks    = ocd_dbw_message_blocks(db, m->message_id);
        m->broadcast_stored = ocd_dbw_broadcast_stored(db, m->message_id);
        ocd_dbw_load_message_attachments(db, m->message_id, m->attach, &m->n_attach);
        (*np)++;
        got++;
    }
    sqlite3_finalize(st);
    return got;
}

ocd_dbres *ocd_dbw_search_channel_page(sqlite3 *db, const ocd_job *j, ocd_dbres *r) {
    uint16_t lim = j->search_limit;
    if (lim == 0 || lim > BACKFILL_TAIL) lim = BACKFILL_TAIL;
    uint64_t before = j->message_id && !j->hist_around ? j->message_id : (uint64_t)INT64_MAX;
    size_t n = 0, cap = 16;
    ocd_replay_msg *arr = malloc(cap * sizeof *arr);
    search_rows(db, j->channel_id, j->user_id, before, 0, lim, &arr, &n, &cap);
    r->replay = arr;
    r->n_replay = n;
    r->truncated = (uint8_t)(n >= lim);
    return r;
}

/* Fill one summary row from a stepped statement whose columns are, in order:
 * root_id, channel_id, root_author, root_at, last_reply_at, replies, unread,
 * following, preview. */
void ocd_dbw_thread_row_from(sqlite3_stmt *st, ocd_thread_row *t) {
    t->root_id      = (uint64_t)sqlite3_column_int64(st, 0);
    t->channel_id   = (uint64_t)sqlite3_column_int64(st, 1);
    t->root_author  = (uint64_t)sqlite3_column_int64(st, 2);
    t->root_at      = (uint64_t)sqlite3_column_int64(st, 3);
    t->last_reply_at= (uint64_t)sqlite3_column_int64(st, 4);
    t->reply_count  = (uint32_t)sqlite3_column_int(st, 5);
    t->unread       = (uint32_t)sqlite3_column_int(st, 6);
    t->following    = (uint8_t)sqlite3_column_int(st, 7);
    const unsigned char *p = sqlite3_column_text(st, 8);
    t->preview      = strdup(p ? (const char *)p : "");
    t->action       = (uint8_t)(sqlite3_column_int(st, 9) != 0);
}

/* The one query the product did not have: every thread I am in, across every
 * channel, newest activity first.
 *
 * Membership of the channel is checked first, as everywhere else — a thread in a
 * conversation I have left is not mine to see. Participation is derived, and an
 * explicit unfollow wins over it, which is what "turn off replies" means. A root
 * with no replies is not a thread yet, so it is excluded rather than listed as an
 * empty one. */
ocd_dbres *ocd_dbw_process_list_threads(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_THREAD_LIST;
    r->user_id = j->user_id;
    static const char *SQL =
        "SELECT r.id, r.channel_id, r.author_id, r.created_at_ms, "
        "       (SELECT MAX(x.created_at_ms) FROM messages x "
        "         WHERE x.parent_id = r.id AND x.deleted_at_ms IS NULL) AS last_at, "
        /* Every reply, a deleted one too: it keeps its place in the thread
         * as a placeholder, and the count under the message (THREAD_META,
         * thread_stats) counts it, so this view says the same number. */
        "       (SELECT COUNT(*) FROM messages x "
        "         WHERE x.parent_id = r.id) AS replies, "
        /* A muted person's replies are no badge (REQ-284), nor what a block
         * withheld from me, as in the channel's unread; the same tests in
         * ocd_dbw_build_thread_one below. */
        "       (SELECT COUNT(*) FROM messages x "
        "         WHERE x.parent_id = r.id AND x.deleted_at_ms IS NULL "
        "           AND x.author_id <> ?1 "
        "           AND NOT EXISTS(SELECT 1 FROM muted_users mu WHERE mu.user_id = ?1 AND mu.muted_id = x.author_id) "
        "           AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id = ?1 AND wm.message_id = x.id)" " AND" OCD_SQL_ABOVE_FLOOR("?1", "x.id") " "
        "           AND x.id > COALESCE((SELECT tr.last_read_reply_id FROM thread_reads tr "
        "                                 WHERE tr.user_id = ?1 AND tr.root_id = r.id), 0)) AS unread, "
        "       COALESCE((SELECT tf.state FROM thread_follows tf "
        "                  WHERE tf.user_id = ?1 AND tf.root_id = r.id), 1) AS following, "
        /* An action root previews as its action text, flagged (REQ-058). */
        "       oc_excerpt(substr(CASE WHEN (SELECT e2e FROM channels WHERE id=r.channel_id)=1 THEN '' ELSE COALESCE(r.body,'') END,1+COALESCE((SELECT ac.text_start FROM actions ac WHERE ac.message_id=r.id),0)),?2), EXISTS(SELECT 1 FROM actions ac WHERE ac.message_id=r.id) "
        "  FROM messages r "
        "  JOIN channel_members cm ON cm.channel_id = r.channel_id AND cm.user_id = ?1 "
        " WHERE r.parent_id IS NULL AND r.deleted_at_ms IS NULL "
        /* In it, one way or another — and not if I said otherwise, which
         * outranks having replied. The same predicate the push audience and
         * THREAD_REPLY's per-recipient byte ask (ARCH-104). */
        "   AND " OCD_THREAD_PARTICIPANT_SQL("?1", "r.id") " "
        "   AND EXISTS(SELECT 1 FROM messages z WHERE z.parent_id = r.id "
        "               AND z.deleted_at_ms IS NULL) "
        "   AND (?4 = 0 OR unread > 0) "
        " ORDER BY last_at DESC, r.id DESC LIMIT ?3;";
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, SQL, -1, &st, NULL) != SQLITE_OK) return r;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int  (st, 2, (int)OCW_MAX_PREVIEW);
    sqlite3_bind_int  (st, 3, (int)OCW_MAX_THREADS);
    sqlite3_bind_int  (st, 4, (int)j->thread_filter);
    ocd_thread_row *arr = calloc(OCW_MAX_THREADS, sizeof *arr);
    size_t n = 0;
    while (arr && n < OCW_MAX_THREADS && sqlite3_step(st) == SQLITE_ROW)
        ocd_dbw_thread_row_from(st, &arr[n++]);
    sqlite3_finalize(st);
    r->threads = arr; r->n_threads = n;
    return r;
}

/* Mark a thread's replies read. `message_id` 0 means all of them, which is what
 * opening a thread means; the cursor only ever advances, like REQ-090's. */
ocd_dbres *ocd_dbw_process_mark_thread_read(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    uint64_t up_to = j->message_id;
    if (!up_to) {
        sqlite3_stmt *q = NULL;
        sqlite3_prepare_v2(db,
            "SELECT COALESCE(MAX(id),0) FROM messages WHERE parent_id=?;", -1, &q, NULL);
        sqlite3_bind_int64(q, 1, (sqlite3_int64)j->parent_id);
        if (sqlite3_step(q) == SQLITE_ROW) up_to = (uint64_t)sqlite3_column_int64(q, 0);
        sqlite3_finalize(q);
    }
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT INTO thread_reads(user_id, root_id, last_read_reply_id, updated_ms) "
        "VALUES(?1,?2,?3,?4) ON CONFLICT(user_id, root_id) DO UPDATE SET "
        "last_read_reply_id=MAX(last_read_reply_id, excluded.last_read_reply_id), "
        "updated_ms=excluded.updated_ms;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->parent_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)up_to);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
    sqlite3_step(st);
    sqlite3_finalize(st);
    ocd_dbw_build_thread_one(db, j->user_id, j->parent_id, r);
    return r;
}
