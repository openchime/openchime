/* The database writer (dbwriter.h): notifications -- preferences, keywords,
 * mutes and snoozes, the schedule, priorities, following threads, and device
 * tokens (REQ-130/131, REQ-136). */

#include "ocd/dbwriter.priv.h"

static void build_notify_prefs(sqlite3 *db, uint64_t user_id, ocd_dbres *r);
static void fill_alert_prefs(sqlite3 *db, uint64_t uid, ocd_dbres *r);

/* Timed mutes come to their end (REQ-137): on the reminder tick, every mute
 * whose instant has passed is cleared (muted = 0, muted_until_ms = 0), so every
 * reader of `muted` stays as it was, and each person whose mute it was gets
 * their NOTIFY_PREFS, to all their connections. A batch of people at a time;
 * the rest on the next tick. Nothing due: one result for nobody. */
ocd_dbres *ocd_dbw_process_expire_mutes(sqlite3 *db, const ocd_job *j) {
    (void)j;
    uint64_t now = dbw_now_ms();
    uint64_t users[64]; size_t nu = 0;
    sqlite3_stmt *st = NULL;
    sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
    if (sqlite3_prepare_v2(db,
            "SELECT DISTINCT user_id FROM notification_prefs "
            " WHERE muted = 1 AND muted_until_ms > 0 AND muted_until_ms <= ?1 LIMIT 64;",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)now);
        while (nu < 64 && sqlite3_step(st) == SQLITE_ROW) users[nu++] = (uint64_t)sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    for (size_t i = 0; i < nu; i++) {
        if (sqlite3_prepare_v2(db,
                "UPDATE notification_prefs SET muted = 0, muted_until_ms = 0 "
                " WHERE user_id = ?1 AND muted_until_ms > 0 AND muted_until_ms <= ?2;",
                -1, &st, NULL) != SQLITE_OK) break;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)users[i]);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)now);
        sqlite3_step(st); sqlite3_finalize(st);
    }
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    ocd_dbres *head = NULL, **tail = &head;
    for (size_t i = 0; i < nu; i++) {
        ocd_dbres *r = calloc(1, sizeof *r);
        if (!r) break;
        build_notify_prefs(db, users[i], r);
        *tail = r; tail = &r->next;
    }
    if (!head) {                                /* nothing due: a benign no-op */
        head = calloc(1, sizeof *head);
        if (head) head->type = OCD_RES_NOTIFY_PREFS;   /* user_id 0: sent to nobody */
    }
    return head;
}

ocd_dbres *ocd_dbw_process_list_notify_prefs(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    build_notify_prefs(db, j->user_id, r);
    return r;
}

/* Load the user's DND window + per-channel levels into `r` as a NOTIFY_PREFS
 * snapshot. Shared by set (returns a fresh snapshot to sync all devices) and
 * list. */
static void build_notify_prefs(sqlite3 *db, uint64_t user_id, ocd_dbres *r) {
    r->type = OCD_RES_NOTIFY_PREFS;
    r->user_id = user_id;
    /* Every other piece of notification state rides the same answer — each in
     * its own frame, because NOTIFY_PREFS ends in a repeated list and anything
     * added to its fixed part shifts every entry after the first. One request,
     * so a client never has to assemble its settings from four round trips or
     * decide what to show while half of them are outstanding. */
    r->snooze_until_ms = ocd_dbw_snooze_until(db, user_id);       /* REQ-278 */
    ocd_dbw_fill_schedule(db, user_id, r);                        /* REQ-136 */
    fill_alert_prefs(db, user_id, r);                     /* REQ-135 */
    ocd_dbw_email_prefs(db, user_id, &r->email_prefs);    /* REQ-367 */
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT notify_default FROM users WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)user_id);
    if (sqlite3_step(st) == SQLITE_ROW)
        r->np_default = (uint8_t)sqlite3_column_int(st, 0);          /* REQ-134 */
    sqlite3_finalize(st);

    sqlite3_prepare_v2(db,
        "SELECT channel_id, level, muted, follow_threads, muted_until_ms FROM notification_prefs WHERE user_id=? "
        "ORDER BY channel_id LIMIT ?;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)user_id);
    sqlite3_bind_int(st, 2, (int)OCW_MAX_NOTIFY_PREFS);
    size_t cap = 8;
    r->nprefs = malloc(cap * sizeof *r->nprefs);
    while (r->nprefs && sqlite3_step(st) == SQLITE_ROW && r->n_nprefs < OCW_MAX_NOTIFY_PREFS) {
        if (r->n_nprefs == cap) { cap *= 2; ocd_notify_pref_row *g = realloc(r->nprefs, cap * sizeof *g); if (!g) break; r->nprefs = g; }
        r->nprefs[r->n_nprefs].channel_id = (uint64_t)sqlite3_column_int64(st, 0);
        r->nprefs[r->n_nprefs].level = (uint8_t)sqlite3_column_int(st, 1);
        r->nprefs[r->n_nprefs].muted = (uint8_t)sqlite3_column_int(st, 2);
        r->nprefs[r->n_nprefs].follow_threads = (uint8_t)sqlite3_column_int(st, 3);
        /* A timed mute whose instant has passed is no mute, even before the
         * sweep has cleared it (REQ-137), as a passed pause is none. */
        uint64_t until = (uint64_t)sqlite3_column_int64(st, 4);
        if (until && until <= dbw_now_ms()) { r->nprefs[r->n_nprefs].muted = 0; until = 0; }
        r->nprefs[r->n_nprefs].muted_until_ms = r->nprefs[r->n_nprefs].muted ? until : 0;
        r->n_nprefs++;
    }
    sqlite3_finalize(st);
}

/* Set a channel's notification level for the caller (REQ-130). The channel must
 * be one the caller can read. Returns a fresh snapshot (net thread syncs it to
 * the user's other devices). Write. */
ocd_dbres *ocd_dbw_process_set_notify_pref(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    if (j->notify_level > OCW_NOTIFY_NONE || !ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_NOTIFY_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; r->user_id = j->user_id; return r;
    }
    sqlite3_stmt *st = NULL;
    /* UPSERT on the level ALONE, not INSERT OR REPLACE: replacing the row would
     * reset `muted` to its default every time somebody changed the level, silently
     * un-muting a conversation as a side effect of an unrelated setting. */
    sqlite3_prepare_v2(db,
        "INSERT INTO notification_prefs(user_id, channel_id, level) VALUES(?1, ?2, ?3) "
        "ON CONFLICT(user_id, channel_id) DO UPDATE SET level=excluded.level;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int  (st, 3, (int)j->notify_level);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { r->type = OCD_RES_NOTIFY_ERR; r->err_code = OCW_ERR_INTERNAL; r->user_id = j->user_id; return r; }
    build_notify_prefs(db, j->user_id, r);
    return r;
}

/* The global notification default (REQ-134): the level for a channel with no
 * per-channel row. Answers with the whole prefs snapshot, so a client's view of "what
 * happens by default" cannot drift from the server's. */
ocd_dbres *ocd_dbw_process_set_notify_default(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    if (j->notify_level > OCW_NOTIFY_NONE) {
        r->type = OCD_RES_NOTIFY_ERR; r->err_code = OCW_ERR_MALFORMED_FRAME; r->user_id = j->user_id; return r;
    }
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "UPDATE users SET notify_default=? WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int(st, 1, (int)j->notify_level);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
    r->type = OCD_RES_NOTIFY_PREFS;
    r->user_id = j->user_id;
    build_notify_prefs(db, j->user_id, r);
    return r;
}

/* Mute a conversation (REQ-137). Distinct from level=none: this one also
 * de-emphasises the row and suppresses its badge, which the client does from the
 * flag. Same upsert discipline as the level above — touch one column. */
ocd_dbres *ocd_dbw_process_set_mute(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    if (!ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_NOTIFY_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; r->user_id = j->user_id; return r;
    }
    /* For a set time (REQ-137): the minutes from now, cut to a week as the
     * pause's are, resolved to an instant once, here; 0 is a mute with no end.
     * Unmuting clears both. */
    int muted = j->hook_disabled ? 1 : 0;                 /* reused: the mute flag */
    uint32_t mins = j->snooze_minutes > 7u * 24u * 60u ? 7u * 24u * 60u : j->snooze_minutes;
    uint64_t until = (muted && mins) ? dbw_now_ms() + (uint64_t)mins * 60000ull : 0;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT INTO notification_prefs(user_id, channel_id, level, muted, muted_until_ms) "
        "VALUES(?1, ?2, 0, ?3, ?4) "
        "ON CONFLICT(user_id, channel_id) DO UPDATE SET muted=excluded.muted, "
        "muted_until_ms=excluded.muted_until_ms;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int  (st, 3, muted);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)until);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { r->type = OCD_RES_NOTIFY_ERR; r->err_code = OCW_ERR_INTERNAL;
                             r->user_id = j->user_id; return r; }
    r->type = OCD_RES_NOTIFY_PREFS;
    r->user_id = j->user_id;
    build_notify_prefs(db, j->user_id, r);
    return r;
}

/* Follow every thread in a conversation, or stop (REQ-282). The same upsert
 * discipline as mute's: one column touched, the level and mute left as they
 * were. Answers with the whole snapshot, which the net thread sends to each of
 * the user's connections. */
ocd_dbres *ocd_dbw_process_set_channel_thread_follow(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    if (!ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_NOTIFY_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; r->user_id = j->user_id; return r;
    }
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT INTO notification_prefs(user_id, channel_id, level, follow_threads) "
        "VALUES(?1, ?2, (SELECT notify_default FROM users WHERE id=?1), ?3) "
        "ON CONFLICT(user_id, channel_id) DO UPDATE SET follow_threads=excluded.follow_threads;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int  (st, 3, j->follow_on ? 1 : 0);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { r->type = OCD_RES_NOTIFY_ERR; r->err_code = OCW_ERR_INTERNAL;
                             r->user_id = j->user_id; return r; }
    build_notify_prefs(db, j->user_id, r);
    return r;
}

/* Pause notifications until an instant (REQ-278). The wire carries
 * MINUTES FROM NOW, as Slack's `dnd.setSnooze` does — every preset is a duration
 * and only the client knows the timezone that turns "until tomorrow" into a
 * moment — so the instant is resolved here, once. 0 minutes ends the pause:
 * ending early is "until now", not a second op. Write. */
ocd_dbres *ocd_dbw_process_set_snooze(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_SNOOZE;
    r->user_id = j->user_id;
    /* Capped so a bad client cannot silence somebody for a decade by arithmetic;
     * a week is already far past any preset the requirement names. */
    uint32_t mins = j->snooze_minutes > 7u * 24u * 60u ? 7u * 24u * 60u : j->snooze_minutes;
    uint64_t until = mins ? dbw_now_ms() + (uint64_t)mins * 60000ull : 0;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "UPDATE users SET dnd_until_ms=?1 WHERE id=?2;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)until);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
    r->snooze_until_ms = until;
    return r;
}

/* One thread's summary, for the ack of a follow or a read mark: the client folds
 * the row that changed rather than re-listing everything, which is the shape
 * DRAFT already uses and the reason a list op is not needed here. */
void ocd_dbw_build_thread_one(sqlite3 *db, uint64_t uid, uint64_t root_id, ocd_dbres *r) {
    r->type = OCD_RES_THREAD_ONE;
    r->user_id = uid;
    static const char *SQL =
        "SELECT r.id, r.channel_id, r.author_id, r.created_at_ms, "
        "       COALESCE((SELECT MAX(x.created_at_ms) FROM messages x "
        "         WHERE x.parent_id = r.id AND x.deleted_at_ms IS NULL),0), "
        /* Every reply, a deleted one too, as the THREADS list and THREAD_META count. */
        "       (SELECT COUNT(*) FROM messages x "
        "         WHERE x.parent_id = r.id), "
        "       (SELECT COUNT(*) FROM messages x "
        "         WHERE x.parent_id = r.id AND x.deleted_at_ms IS NULL "
        "           AND x.author_id <> ?1 "
        "           AND NOT EXISTS(SELECT 1 FROM muted_users mu WHERE mu.user_id = ?1 AND mu.muted_id = x.author_id) "
        "           AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id = ?1 AND wm.message_id = x.id)" " AND" OCD_SQL_ABOVE_FLOOR("?1", "x.id") " "
        "           AND x.id > COALESCE((SELECT tr.last_read_reply_id FROM thread_reads tr "
        "                                 WHERE tr.user_id = ?1 AND tr.root_id = r.id), 0)), "
        "       COALESCE((SELECT tf.state FROM thread_follows tf "
        "                  WHERE tf.user_id = ?1 AND tf.root_id = r.id), 1), "
        /* An action root previews as its action text, flagged (REQ-058). */
        "       oc_excerpt(substr(CASE WHEN (SELECT e2e FROM channels WHERE id=r.channel_id)=1 THEN '' ELSE COALESCE(r.body,'') END,1+COALESCE((SELECT ac.text_start FROM actions ac WHERE ac.message_id=r.id),0)),?2), EXISTS(SELECT 1 FROM actions ac WHERE ac.message_id=r.id) "
        "  FROM messages r WHERE r.id = ?3;";
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, SQL, -1, &st, NULL) != SQLITE_OK) return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    sqlite3_bind_int  (st, 2, (int)OCW_MAX_PREVIEW);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)root_id);
    if (sqlite3_step(st) == SQLITE_ROW) {
        r->threads = calloc(1, sizeof *r->threads);
        if (r->threads) { ocd_dbw_thread_row_from(st, &r->threads[0]); r->n_threads = 1; }
    }
    sqlite3_finalize(st);
}

ocd_dbres *ocd_dbw_process_set_thread_follow(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    if (!ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; r->user_id = j->user_id;
        return r;
    }
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT INTO thread_follows(user_id, root_id, channel_id, state, updated_ms) "
        "VALUES(?1,?2,?3,?4,?5) ON CONFLICT(user_id, root_id) DO UPDATE SET "
        "state=excluded.state, updated_ms=excluded.updated_ms;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->parent_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int  (st, 4, j->follow_on ? 1 : 0);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)dbw_now_ms());
    sqlite3_step(st);
    sqlite3_finalize(st);
    ocd_dbw_build_thread_one(db, j->user_id, j->parent_id, r);
    return r;
}

/* Set the caller's do-not-disturb window (REQ-131). Write.
 *
 * Set the schedule (REQ-136). Replaces what was there — including the
 * per-weekday rows, which are deleted before the new ones land, because a
 * schedule is one fact and a merge would leave a day nobody can see set. */
ocd_dbres *ocd_dbw_process_set_schedule(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    sqlite3_stmt *st = NULL;
    /* OCW_DND_FROM_DEFAULT alone: drop my own and follow the workspace's
     * default again. Anything else is my own, which wins from now on. */
    int to_default = j->sched_mode == OCW_DND_FROM_DEFAULT;
    sqlite3_prepare_v2(db,
        "UPDATE users SET dnd_mode=?1, tz_offset_min=?2, allow_start_min=?3, "
        "                 allow_end_min=?4, dnd_own=?6 WHERE id=?5;", -1, &st, NULL);
    sqlite3_bind_int  (st, 6, to_default ? 0 : 1);
    sqlite3_bind_int  (st, 1, j->sched_mode > OCW_DND_CUSTOM ? 0 : (int)j->sched_mode);
    sqlite3_bind_int  (st, 2, (int)j->sched_tz_offset_min);
    sqlite3_bind_int  (st, 3, (int)j->sched_start_min);
    sqlite3_bind_int  (st, 4, (int)j->sched_end_min);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)j->user_id);
    sqlite3_step(st);
    sqlite3_finalize(st);

    sqlite3_prepare_v2(db, "DELETE FROM notify_schedule WHERE user_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_step(st);
    sqlite3_finalize(st);

    for (uint8_t i = 0; !to_default && i < j->n_sched_days && j->sched_days; i++) {
        const ocw_schedule_day *d = &j->sched_days[i];
        if (d->weekday > 6) continue;              /* a day that does not exist */
        sqlite3_prepare_v2(db,
            "INSERT INTO notify_schedule(user_id,weekday,enabled,start_min,end_min) "
            "VALUES(?1,?2,?3,?4,?5);", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int  (st, 2, (int)d->weekday);
        sqlite3_bind_int  (st, 3, d->enabled ? 1 : 0);
        sqlite3_bind_int  (st, 4, (int)d->start_min);
        sqlite3_bind_int  (st, 5, (int)d->end_min);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    ocd_dbw_build_schedule(db, j->user_id, r);
    return r;
}

/* The people `uid` has muted, as MUTED_USERS carries them: read with the alert
 * preferences, so a sign-in tells the client both lists about WHO at once. */
static void fill_muted_users(sqlite3 *db, uint64_t uid, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    r->mu_ids = calloc(OCW_MAX_MUTED_USERS, sizeof *r->mu_ids);
    if (!r->mu_ids) return;
    sqlite3_prepare_v2(db, "SELECT muted_id FROM muted_users WHERE user_id=? ORDER BY muted_id;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    while (r->mu_n < OCW_MAX_MUTED_USERS && sqlite3_step(st) == SQLITE_ROW)
        r->mu_ids[r->mu_n++] = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    r->mu_have = 1;
}

/* The conversations `uid` leaves out of their search (REQ-081), as
 * SEARCH_EXCLUDED carries them: read with the alert preferences at sign-in, as
 * the muted people are. */
static void fill_search_excluded(sqlite3 *db, uint64_t uid, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    r->se_ids = calloc(OCW_MAX_SEARCH_EXCLUDED, sizeof *r->se_ids);
    if (!r->se_ids) return;
    sqlite3_prepare_v2(db, "SELECT channel_id FROM search_excluded WHERE user_id=? ORDER BY channel_id;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    while (r->se_n < OCW_MAX_SEARCH_EXCLUDED && sqlite3_step(st) == SQLITE_ROW)
        r->se_ids[r->se_n++] = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    r->se_have = 1;
}

/* Leave a conversation out of the asker's search, or put it back
 * (SET_SEARCH_EXCLUDE): one they can read, at most OCW_MAX_SEARCH_EXCLUDED.
 * Anything else changes nothing. Answered with the whole list, to every
 * connection of theirs. */
ocd_dbres *ocd_dbw_process_set_search_exclude(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_SEARCH_EXCLUDED;
    r->user_id = j->user_id;
    sqlite3_stmt *st = NULL;
    if (j->mute_on && j->channel_id && ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        sqlite3_prepare_v2(db,
            "INSERT OR IGNORE INTO search_excluded(user_id, channel_id, created_at_ms) "
            "SELECT ?1, ?2, ?3 WHERE (SELECT COUNT(*) FROM search_excluded WHERE user_id=?1) < ?4;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
        sqlite3_bind_int(st, 4, (int)OCW_MAX_SEARCH_EXCLUDED);
        sqlite3_step(st);
        sqlite3_finalize(st);
    } else if (!j->mute_on && j->channel_id) {
        sqlite3_prepare_v2(db, "DELETE FROM search_excluded WHERE user_id=?1 AND channel_id=?2;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    fill_search_excluded(db, j->user_id, r);
    return r;
}

/* Mute or unmute one person, for the asker alone (SET_USER_MUTE). Muting
 * yourself, the workspace's own sender or nobody is refused by doing nothing;
 * the muted person is told nothing. Answered with the whole list, to every
 * connection of the asker. */
ocd_dbres *ocd_dbw_process_set_user_mute(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_MUTED_USERS;
    r->user_id = j->user_id;
    uint64_t who = j->target_user_id;
    if (who && who != j->user_id) {
        sqlite3_stmt *st = NULL;
        if (j->mute_on)
            sqlite3_prepare_v2(db,
                "INSERT OR IGNORE INTO muted_users(user_id, muted_id, created_at_ms) "
                "SELECT ?1, ?2, ?3 WHERE EXISTS(SELECT 1 FROM users WHERE id=?2 AND is_system=0) "
                /* At most what MUTED_USERS carries: past it, a person was muted
                 * here and missing from the list every device was told. */
                "  AND (SELECT COUNT(*) FROM muted_users WHERE user_id=?1) < ?4;",
                -1, &st, NULL);
        else
            sqlite3_prepare_v2(db, "DELETE FROM muted_users WHERE user_id=?1 AND muted_id=?2;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)who);
        if (j->mute_on) { sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms()); sqlite3_bind_int(st, 4, (int)OCW_MAX_MUTED_USERS); }
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    fill_muted_users(db, j->user_id, r);
    return r;
}

/* My keywords and my priority people (REQ-135). Read together because they are
 * one idea in the product — "what reaches me regardless of level" — and a client
 * that showed one without the other would be showing half a setting. */
static void fill_alert_prefs(sqlite3 *db, uint64_t uid, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    r->al_terms = calloc(OCW_MAX_KEYWORDS, sizeof *r->al_terms);
    sqlite3_prepare_v2(db, "SELECT term FROM notify_keywords WHERE user_id=? ORDER BY term;",
                       -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    while (r->al_terms && r->al_n_terms < OCW_MAX_KEYWORDS && sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *t = sqlite3_column_text(st, 0);
        r->al_terms[r->al_n_terms++] = strdup(t ? (const char *)t : "");
    }
    sqlite3_finalize(st);
    r->al_people = calloc(OCW_MAX_PRIORITY, sizeof *r->al_people);
    sqlite3_prepare_v2(db, "SELECT person_id FROM priority_people WHERE user_id=? ORDER BY person_id;",
                       -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    while (r->al_people && r->al_n_people < OCW_MAX_PRIORITY && sqlite3_step(st) == SQLITE_ROW)
        r->al_people[r->al_n_people++] = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    fill_muted_users(db, uid, r);
    fill_search_excluded(db, uid, r);   /* the conversations left out of their search */
    ocd_dbw_fill_blocks(db, uid, r);   /* whom I block, and who may start a DM with me */
}

static void build_alert_prefs(sqlite3 *db, uint64_t uid, ocd_dbres *r) {
    r->type = OCD_RES_ALERT_PREFS;
    r->user_id = uid;
    fill_alert_prefs(db, uid, r);
}

ocd_dbres *ocd_dbw_process_set_keywords(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "DELETE FROM notify_keywords WHERE user_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
    for (uint8_t i = 0; i < j->n_kw_terms && j->kw_terms; i++) {
        const char *t = j->kw_terms[i];
        if (!t || !*t) continue;
        /* Stored lowercased, because matching is case-insensitive (REQ-135) and
         * folding once on write beats folding on every message. */
        char low[OCW_KEYWORD_MAX];
        size_t n = 0;
        for (; t[n] && n + 1 < sizeof low; n++) low[n] = (char)tolower((unsigned char)t[n]);
        low[n] = '\0';
        if (!n) continue;
        sqlite3_prepare_v2(db,
            "INSERT OR IGNORE INTO notify_keywords(user_id, term) VALUES(?1, ?2);",
            -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_text (st, 2, low, -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    build_alert_prefs(db, j->user_id, r);
    return r;
}

ocd_dbres *ocd_dbw_process_set_priority(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "DELETE FROM priority_people WHERE user_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
    for (uint8_t i = 0; i < j->n_pri_people && j->pri_people; i++) {
        uint64_t pid = j->pri_people[i];
        /* Yourself is not a priority person: your own messages never notify you,
         * so the row would be a setting that can never fire. */
        if (!pid || pid == j->user_id) continue;
        sqlite3_prepare_v2(db,
            "INSERT OR IGNORE INTO priority_people(user_id, person_id) "
            "SELECT ?1, ?2 WHERE EXISTS(SELECT 1 FROM users WHERE id=?2);", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)pid);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    build_alert_prefs(db, j->user_id, r);
    return r;
}

/* Register a push device token (ARCH-85). Upsert on (user, token): re-registering
 * the same token just refreshes last_seen + platform. Write. */
ocd_dbres *ocd_dbw_process_register_device_token(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    const char *platform = j->device_platform == OCW_PUSH_FCM ? "fcm" : "apns";
    if (j->device_platform > OCW_PUSH_FCM || !j->device_token ||
        !ocw_device_token_ok((const uint8_t *)j->device_token, strlen(j->device_token))) {
        r->type = OCD_RES_DEVICE_TOKEN_ERR; r->err_code = OCW_ERR_INVALID_DEVICE_TOKEN; return r;
    }
    uint64_t now = dbw_now_ms();
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT INTO device_tokens(user_id, platform, token, created_at_ms, last_seen_ms) "
        "VALUES(?,?,?,?,?) "
        "ON CONFLICT(user_id, token) DO UPDATE SET platform=excluded.platform, "
        "last_seen_ms=excluded.last_seen_ms;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_text (st, 2, platform, -1, SQLITE_STATIC);
    sqlite3_bind_text (st, 3, j->device_token, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)now);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)now);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    r->type = (rc == SQLITE_DONE) ? OCD_RES_DEVICE_TOKEN_OK : OCD_RES_DEVICE_TOKEN_ERR;
    if (rc != SQLITE_DONE) r->err_code = OCW_ERR_INTERNAL;
    return r;
}

/* Drop the caller's registration of a token (logout / token rotation). Write. */
ocd_dbres *ocd_dbw_process_unregister_device_token(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    if (!j->device_token || !*j->device_token) {
        r->type = OCD_RES_DEVICE_TOKEN_ERR; r->err_code = OCW_ERR_INVALID_DEVICE_TOKEN; return r;
    }
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "DELETE FROM device_tokens WHERE user_id=? AND token=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_text (st, 2, j->device_token, -1, SQLITE_TRANSIENT);
    sqlite3_step(st);
    sqlite3_finalize(st);
    r->type = OCD_RES_DEVICE_TOKEN_OK;
    return r;
}

/* Prune a token central reported stale — across all users (a device token is
 * globally unique to a device). Fire-and-forget: no result. Write. */
ocd_dbres *ocd_dbw_process_prune_device_token(sqlite3 *db, const ocd_job *j) {
    if (j->device_token && *j->device_token) {
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db, "DELETE FROM device_tokens WHERE token=?;", -1, &st, NULL);
        sqlite3_bind_text(st, 1, j->device_token, -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    return NULL;   /* push_result_done queues nothing for NULL */
}

/* Close a DM or group DM for the caller alone, or open it again: it leaves
 * their sidebar until a message comes or they open it. Not a channel (leave or
 * archive it), not an end-to-end DM, and only one they are in. */
ocd_dbres *ocd_dbw_process_set_closed(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    r->channel_id = j->channel_id;
    r->type = OCD_RES_CHANNEL_ERR;
    if (!ocd_dbw_channel_exists(db, j->channel_id, NULL) || !ocd_dbw_is_member(db, j->channel_id, j->user_id)) {
        r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    if (ocd_dbw_named_channel_exists(db, j->channel_id, NULL)) { r->err_code = OCW_ERR_INVALID_CHANNEL; return r; }
    if (ocd_dbw_channel_is_e2e(db, j->channel_id)) { r->err_code = OCW_ERR_FORBIDDEN; return r; }
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "UPDATE channel_members SET closed=?3 WHERE channel_id=?1 AND user_id=?2;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_bind_int  (st, 3, j->conv_close ? 1 : 0);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { r->err_code = OCW_ERR_INTERNAL; return r; }
    r->type = OCD_RES_CONV_CLOSED;
    r->conv_close = j->conv_close ? 1 : 0;
    return r;
}

void ocd_dbw_reopen_closed(sqlite3 *db, uint64_t channel_id) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE channel_members SET closed=0 WHERE channel_id=?1 AND closed=1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}
