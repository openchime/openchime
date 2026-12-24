/* The database writer (dbwriter.h): storage maintenance (REQ-213/215/217,
 * ARCH-78). */

#include "ocd/dbwriter.priv.h"

/* Encrypted DMs a day after they closed go, every row of them. */
#define E2E_KEEP_MS (24ull * 60 * 60 * 1000)

/* Remove a channel and every row about it: those naming it (channel_id), and
 * those naming one of its messages (message_id), whatever table they are in --
 * found from the schema, so a table added later is not missed. */
/* Tables naming a channel or a message, at most: well above the schema's
 * count, which a table past it would leave unpurged and its delete refused. */
#define PURGE_TABLES_MAX 160
static void purge_channel(sqlite3 *db, uint64_t cid) {
    sqlite3_stmt *t = NULL;
    static char names[PURGE_TABLES_MAX][64];
    int is_msg[PURGE_TABLES_MAX]; int n = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT m.name, p.name FROM sqlite_master m JOIN pragma_table_info(m.name) p "
            " WHERE m.type='table' AND m.name NOT IN ('messages','channels') AND m.name NOT LIKE 'messages_fts%' "
            "   AND p.name IN ('channel_id','message_id');", -1, &t, NULL) == SQLITE_OK) {
        while (sqlite3_step(t) == SQLITE_ROW && n < PURGE_TABLES_MAX) {
            snprintf(names[n], sizeof names[n], "%s", (const char *)sqlite3_column_text(t, 0));
            is_msg[n] = strcmp((const char *)sqlite3_column_text(t, 1), "message_id") == 0;
            n++;
        }
    }
    sqlite3_finalize(t);
    for (int i = 0; i < n; i++) {
        char sql[256];
        if (is_msg[i])
            snprintf(sql, sizeof sql, "DELETE FROM \"%.63s\" WHERE message_id IN (SELECT id FROM messages WHERE channel_id=?1);", names[i]);
        else
            snprintf(sql, sizeof sql, "DELETE FROM \"%.63s\" WHERE channel_id=?1;", names[i]);
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
    }
    const char *last[] = { "DELETE FROM messages WHERE channel_id=?1;", "DELETE FROM channels WHERE id=?1;" };
    for (int i = 0; i < 2; i++) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, last[i], -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
    }
}

static void purge_closed_e2e(sqlite3 *db, uint64_t now) {
    uint64_t ids[256]; int n = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT id FROM channels WHERE e2e=1 AND archived_at_ms IS NOT NULL AND archived_at_ms < ?1 LIMIT 256;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)(now > E2E_KEEP_MS ? now - E2E_KEEP_MS : 0));
        while (sqlite3_step(st) == SQLITE_ROW && n < 256) ids[n++] = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    if (!n) return;
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    for (int i = 0; i < n; i++) purge_channel(db, ids[i]);
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
}

/* Age out audit entries, PER FAMILY (REQ-251b). A single global cap would let an
 * attacker who can generate failed logins flood the table and push older
 * administrative entries past the limit — the audit trail becomes a way to erase
 * evidence. Each family is pruned against its own age budget instead, so
 * security noise can only evict security noise. */
static void prune_audit(sqlite3 *db, uint64_t max_age_ms) {
    uint64_t now = dbw_now_ms();
    /* The MCP access family has its own age, whatever the others' (REQ-325). */
    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, "DELETE FROM audit_log WHERE family=?1 AND at_ms < ?2;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int(st, 1, OCD_AUDIT_MCP);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)(now > OCD_AUDIT_MCP_KEEP_MS ? now - OCD_AUDIT_MCP_KEEP_MS : 0));
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
    }
    if (!max_age_ms) return;
    uint64_t cutoff = (now > max_age_ms) ? now - max_age_ms : 0;
    static const int FAMILIES[] = { OCD_AUDIT_ADMIN, OCD_AUDIT_ACCOUNT,
                                    OCD_AUDIT_SECURITY, OCD_AUDIT_MODERATION };
    for (size_t i = 0; i < sizeof FAMILIES / sizeof FAMILIES[0]; i++) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db,
                "DELETE FROM audit_log WHERE family=?1 AND at_ms < ?2;",
                -1, &st, NULL) != SQLITE_OK) continue;
        sqlite3_bind_int(st, 1, FAMILIES[i]);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)cutoff);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
}

/* Append one row to the reclaim list, tombstoning it in the same step. Returns 1
 * if it was added. The row is marked reclaimed here, on the writer, while the
 * BYTES are deleted later by the transfer pool — so a crash between the two
 * leaves an orphaned blob (which the next orphan sweep collects) rather than a
 * live row pointing at bytes that are gone. That asymmetry is deliberate:
 * dangling metadata is a visible bug, a stray blob is merely wasted space. */
int ocd_dbw_legal_hold;

void ocd_dbw_hold_original(sqlite3 *db, uint64_t mid, const char *action, uint64_t by, uint64_t at) {
    if (!ocd_dbw_legal_hold) return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO held_originals(original_id, channel_id, author_id, body, attachments, created_at_ms,"
            "                           edited_at_ms, action, by_user, at_ms)"
            " SELECT m.id, m.channel_id, m.author_id, m.body,"
            "        (SELECT group_concat(a.id, ',') FROM (SELECT id FROM attachments WHERE message_id = m.id ORDER BY id) a),"
            "        m.created_at_ms, m.edited_at_ms, ?2, ?3, ?4"
            "   FROM messages m WHERE m.id = ?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        sqlite3_bind_text(st, 2, action, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)by);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)at);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

int ocd_dbw_reclaim_add(sqlite3 *db, ocd_dbres *r, size_t cap,
                       uint64_t aid, const char *key, uint64_t now, int reason) {
    /* A legal hold (REQ-252) keeps every file: by age, under pressure, expired,
     * or its call deleted. The orphan-blob sweep is not this: an orphan blob has
     * no row to keep. */
    if (ocd_dbw_legal_hold) return 0;
    if (r->n_reclaim >= cap) return 0;
    char *dup = key ? strdup(key) : NULL;
    if (!dup) return 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "UPDATE attachments SET reclaimed_at_ms=?1, reclaim_reason=?3 "
            "WHERE id=?2 AND reclaimed_at_ms=0;",
            -1, &st, NULL) != SQLITE_OK) { free(dup); return 0; }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)now);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)aid);
    sqlite3_bind_int(st, 3, reason);
    int done = (sqlite3_step(st) == SQLITE_DONE) && sqlite3_changes(db) > 0;
    sqlite3_finalize(st);
    if (!done) { free(dup); return 0; }          /* someone else got there first */
    /* A snippet whose bytes go is no longer anything to find (REQ-226). */
    if (sqlite3_prepare_v2(db, "DELETE FROM snippets_fts WHERE rowid=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)aid);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    r->reclaim[r->n_reclaim].storage_key = dup;
    r->reclaim[r->n_reclaim].attachment_id = aid;
    r->n_reclaim++;
    return 1;
}

/* A video just reclaimed takes its poster with it, for the same reason and in
 * the same pass (REQ-164). A full batch leaves the poster for the orphan tier
 * of the next pass, which collects it because its video is no longer live. */
static void reclaim_poster_of(sqlite3 *db, ocd_dbres *r, size_t cap, uint64_t video_id,
                              uint64_t now, int reason) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT a.id, a.storage_key FROM attachment_media m "
            "  JOIN attachments a ON a.id = m.poster_id OR a.id = m.transcript_id "
            " WHERE m.attachment_id=?1 AND a.reclaimed_at_ms = 0;", -1, &st, NULL) != SQLITE_OK) return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)video_id);
    while (sqlite3_step(st) == SQLITE_ROW)   /* its poster, and its transcript */
        ocd_dbw_reclaim_add(db, r, cap, (uint64_t)sqlite3_column_int64(st, 0),
                    (const char *)sqlite3_column_text(st, 1), now, reason);
    sqlite3_finalize(st);
}

/* Calls' recordings kept their days (OPENCHIME_CALL_RECORDING_DAYS, CALLS.md
 * §8): one whose call ended longer ago goes -- its bytes as any file reclaimed,
 * the message that carried it showing it gone, and its row. Sixteen a pass.
 * (The space cap is kept at the start: at it, no recording starts.) */
static void prune_recordings(sqlite3 *db, ocd_dbres *r, size_t cap, uint64_t now, uint32_t days) {
    if (ocd_dbw_legal_hold) return;                 /* a legal hold keeps them (REQ-252) */
    uint64_t keep = (uint64_t)days * 24ull * 60 * 60 * 1000;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT r.id, a.id, a.storage_key FROM call_recordings r"
            "  JOIN calls c ON c.id = r.call_id JOIN attachments a ON a.id = r.attachment_id"
            " WHERE r.state = 'ready' AND c.ended_at_ms IS NOT NULL AND c.ended_at_ms < ?1 ORDER BY r.id LIMIT 16;",
            -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); return; }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)(now > keep ? now - keep : 0));
    uint64_t gone[16]; int ng = 0;
    while (ng < 16 && r->n_reclaim < cap && sqlite3_step(st) == SQLITE_ROW) {
        ocd_dbw_reclaim_add(db, r, cap, (uint64_t)sqlite3_column_int64(st, 1), (const char *)sqlite3_column_text(st, 2), now,
                    OCD_RECLAIM_EXPIRED);
        gone[ng++] = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    for (int i = 0; i < ng; i++) {
        sqlite3_int64 v[1] = { (sqlite3_int64)gone[i] };
        ocd_dbw_call_exec(db, "DELETE FROM call_recordings WHERE id=?1;", 1, v, 0, NULL);
    }
}

/* Message retention (REQ-250). Run a statement over the set in temp.aged_ids. */
static void aged_exec(sqlite3 *db, const char *sql) {
    sqlite3_exec(db, sql, NULL, NULL, NULL);
}

/* Every table that names a message by `message_id` -- found from the schema, as
 * purge_channel does, so a table added later is not missed -- loses the rows
 * naming the messages in temp.aged_ids. Attachments are not among them: they
 * are detached, not deleted, so the orphan sweep reclaims their bytes. */
static void aged_delete_named(sqlite3 *db) {
    sqlite3_stmt *t = NULL;
    static char names[PURGE_TABLES_MAX][64]; int n = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT m.name FROM sqlite_master m JOIN pragma_table_info(m.name) p "
            " WHERE m.type='table' AND m.name NOT IN ('messages','attachments') "
            "   AND m.name NOT LIKE 'messages_fts%' AND m.name NOT LIKE 'sqlite_%' "
            "   AND p.name = 'message_id';", -1, &t, NULL) == SQLITE_OK) {
        while (sqlite3_step(t) == SQLITE_ROW && n < PURGE_TABLES_MAX)
            snprintf(names[n++], sizeof names[0], "%s", (const char *)sqlite3_column_text(t, 0));
    }
    sqlite3_finalize(t);
    for (int i = 0; i < n; i++) {
        char sql[192];
        snprintf(sql, sizeof sql, "DELETE FROM \"%.63s\" WHERE message_id IN (SELECT id FROM temp.aged_ids);", names[i]);
        aged_exec(db, sql);
    }
}

/* Remove by age every message older than `keep_ms`, a thread only whole: a
 * top-level message goes with all its replies once it and its newest reply are
 * both past the age, and not before. At most `batch` threads a pass, so a long
 * backlog clears over several. With each message go its search entries (the
 * delete trigger), every row naming it, every summary built on it and every
 * read-aloud rendering it was spoken under; its attachments are detached for
 * the orphan sweep. A forward of it elsewhere keeps its excerpt: that belongs
 * to the forward, which ages out by its own time. */
static void purge_aged(sqlite3 *db, ocd_dbres *r, size_t cap, uint64_t now, uint64_t keep_ms, uint32_t batch) {
    if (!keep_ms || ocd_dbw_legal_hold) return;     /* a legal hold suspends retention (REQ-252) */
    const uint64_t cutoff = now > keep_ms ? now - keep_ms : 0;
    /* What a hold kept goes by its message's own age, as the message would have. */
    {
        sqlite3_stmt *hs = NULL;
        if (sqlite3_prepare_v2(db, "DELETE FROM held_originals WHERE created_at_ms < ?1;", -1, &hs, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(hs, 1, (sqlite3_int64)cutoff);
            sqlite3_step(hs);
        }
        sqlite3_finalize(hs);
    }
    uint64_t roots[256]; int nr = 0;
    if (batch == 0 || batch > 256) batch = 256;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT m.id FROM messages m WHERE m.parent_id IS NULL AND m.created_at_ms < ?1"
            "   AND NOT EXISTS (SELECT 1 FROM messages x WHERE x.parent_id = m.id AND x.created_at_ms >= ?1)"
            " ORDER BY m.id LIMIT ?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cutoff);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)batch);
        while (sqlite3_step(st) == SQLITE_ROW && nr < 256) roots[nr++] = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    if (!nr) return;

    aged_exec(db, "CREATE TEMP TABLE IF NOT EXISTS aged_ids(id INTEGER PRIMARY KEY);");
    aged_exec(db, "DELETE FROM temp.aged_ids;");
    /* A thread whose renderings would not fit what is left of this pass's
     * reclaim list waits for the next pass, rather than leaving bytes behind. */
    for (int i = 0; i < nr; i++) {
        int64_t renders = 0;
        if (sqlite3_prepare_v2(db,
                "SELECT COUNT(*) FROM rendered_audio a WHERE a.handle IN"
                " (SELECT u.handle FROM rendered_audio_uses u JOIN messages m ON m.id = u.message_id"
                "   WHERE m.id = ?1 OR m.parent_id = ?1);", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)roots[i]);
            if (sqlite3_step(st) == SQLITE_ROW) renders = sqlite3_column_int64(st, 0);
        }
        sqlite3_finalize(st);
        if (r->n_reclaim + (size_t)renders > cap) break;
        if (sqlite3_prepare_v2(db,
                "INSERT OR IGNORE INTO temp.aged_ids(id) SELECT id FROM messages WHERE id = ?1 OR parent_id = ?1;",
                -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)roots[i]);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        /* Its renderings: the rows go now and their bytes with this pass. */
        if (sqlite3_prepare_v2(db,
                "DELETE FROM rendered_audio WHERE handle IN"
                " (SELECT u.handle FROM rendered_audio_uses u JOIN messages m ON m.id = u.message_id"
                "   WHERE m.id = ?1 OR m.parent_id = ?1) RETURNING blob_key;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)roots[i]);
            while (sqlite3_step(st) == SQLITE_ROW && r->n_reclaim < cap) {
                const char *key = (const char *)sqlite3_column_text(st, 0);
                char *dup = key ? strdup(key) : NULL;
                if (!dup) continue;
                r->reclaim[r->n_reclaim].storage_key = dup;
                r->reclaim[r->n_reclaim].attachment_id = 0;
                r->n_reclaim++;
                r->maint_renders++;
            }
        }
        sqlite3_finalize(st);
    }

    /* Summaries first, while the messages they were built on can still be read. */
    if (sqlite3_prepare_v2(db, "SELECT id FROM temp.aged_ids ORDER BY id;", -1, &st, NULL) == SQLITE_OK)
        while (sqlite3_step(st) == SQLITE_ROW) ocd_dbw_sum_purge_msg(db, (uint64_t)sqlite3_column_int64(st, 0));
    sqlite3_finalize(st);

    aged_exec(db, "DELETE FROM snippets_fts WHERE rowid IN"
                  " (SELECT id FROM attachments WHERE message_id IN (SELECT id FROM temp.aged_ids));");
    aged_exec(db, "UPDATE attachments SET message_id = NULL WHERE message_id IN (SELECT id FROM temp.aged_ids);");
    aged_delete_named(db);
    aged_exec(db, "DELETE FROM thread_follows WHERE root_id IN (SELECT id FROM temp.aged_ids);");
    aged_exec(db, "DELETE FROM thread_reads WHERE root_id IN (SELECT id FROM temp.aged_ids);");
    /* Replies before their roots: a reply names its root. */
    aged_exec(db, "DELETE FROM messages WHERE parent_id IS NOT NULL AND id IN (SELECT id FROM temp.aged_ids);");
    aged_exec(db, "DELETE FROM messages WHERE id IN (SELECT id FROM temp.aged_ids);");
    aged_exec(db, "DELETE FROM temp.aged_ids;");
}

/* Count of one statement bound to one id. */
static int64_t aged_count(sqlite3 *db, const char *sql, uint64_t id) {
    sqlite3_stmt *st = NULL;
    int64_t n = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return n;
}

/* Run one statement bound to one id, queueing each blob key it RETURNs for
 * reclaim as the daemon's own work (no attachment row behind it). */
static void aged_reclaim_keys(sqlite3 *db, ocd_dbres *r, size_t cap, const char *sql, uint64_t id) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        while (sqlite3_step(st) == SQLITE_ROW && r->n_reclaim < cap) {
            const char *key = (const char *)sqlite3_column_text(st, 0);
            char *dup = key ? strdup(key) : NULL;
            if (!dup) continue;
            r->reclaim[r->n_reclaim].storage_key = dup;
            r->reclaim[r->n_reclaim].attachment_id = 0;
            r->n_reclaim++;
        }
    }
    sqlite3_finalize(st);
}

static void aged_exec_id(sqlite3 *db, const char *sql, uint64_t id) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

/* Remove by age every call that ended longer ago than `keep_ms` (REQ-250): its
 * people, invitations, timeline, recordings, transcripts and its chat, whose
 * files -- the recording among them -- their previews and exported copies, and every
 * read-aloud rendering of its messages are reclaimed. The message a call left
 * in the conversation it was started from is a message, and ages by its own
 * time; until then it stays, naming no call. A call not yet ended never goes.
 * At most `batch` calls a pass, and a call whose bytes would not fit what is
 * left of this pass's reclaim list waits for the next. */
static void purge_aged_calls(sqlite3 *db, ocd_dbres *r, size_t cap, uint64_t now, uint64_t keep_ms, uint32_t batch) {
    if (!keep_ms || ocd_dbw_legal_hold) return;     /* a legal hold suspends retention (REQ-252) */
    const uint64_t cutoff = now > keep_ms ? now - keep_ms : 0;
    uint64_t calls[256]; int nc = 0;
    if (batch == 0 || batch > 256) batch = 256;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT id FROM calls WHERE ended_at_ms IS NOT NULL AND ended_at_ms < ?1 ORDER BY id LIMIT ?2;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cutoff);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)batch);
        while (sqlite3_step(st) == SQLITE_ROW && nc < 256) calls[nc++] = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    for (int i = 0; i < nc; i++) {
        const uint64_t call = calls[i];
        /* What its chat's bytes need of the reclaim list: every file not yet
         * reclaimed, every exported copy of one, every rendering of a message. */
        int64_t need =
            aged_count(db, "SELECT COUNT(*) FROM attachments a JOIN channels c ON c.id = a.channel_id"
                           " WHERE c.call_id = ?1 AND a.reclaimed_at_ms = 0;", call) +
            aged_count(db, "SELECT COUNT(*) FROM exported_video e JOIN attachments a ON a.id = e.attachment_id"
                           " JOIN channels c ON c.id = a.channel_id WHERE c.call_id = ?1;", call) +
            aged_count(db, "SELECT COUNT(*) FROM attachment_previews p JOIN attachments a ON a.id = p.attachment_id"
                           " JOIN channels c ON c.id = a.channel_id WHERE c.call_id = ?1;", call) +
            aged_count(db, "SELECT COUNT(*) FROM rendered_audio WHERE handle IN (SELECT u.handle FROM rendered_audio_uses u"
                           " JOIN messages m ON m.id = u.message_id JOIN channels c ON c.id = m.channel_id WHERE c.call_id = ?1);", call);
        if (r->n_reclaim + (size_t)need > cap) break;

        /* The chat's files, the recording among them: tombstoned and queued. */
        if (sqlite3_prepare_v2(db, "SELECT a.id, a.storage_key FROM attachments a JOIN channels c ON c.id = a.channel_id"
                                   " WHERE c.call_id = ?1 AND a.reclaimed_at_ms = 0;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)call);
            while (sqlite3_step(st) == SQLITE_ROW)
                ocd_dbw_reclaim_add(db, r, cap, (uint64_t)sqlite3_column_int64(st, 0), (const char *)sqlite3_column_text(st, 1),
                            now, OCD_RECLAIM_EXPIRED);
        }
        sqlite3_finalize(st);
        aged_reclaim_keys(db, r, cap,
            "DELETE FROM exported_video WHERE attachment_id IN (SELECT a.id FROM attachments a"
            " JOIN channels c ON c.id = a.channel_id WHERE c.call_id = ?1) RETURNING blob_key;", call);
        aged_reclaim_keys(db, r, cap,
            "DELETE FROM attachment_previews WHERE attachment_id IN (SELECT a.id FROM attachments a"
            " JOIN channels c ON c.id = a.channel_id WHERE c.call_id = ?1) RETURNING storage_key;", call);
        aged_reclaim_keys(db, r, cap,
            "DELETE FROM rendered_audio WHERE handle IN (SELECT u.handle FROM rendered_audio_uses u"
            " JOIN messages m ON m.id = u.message_id JOIN channels c ON c.id = m.channel_id WHERE c.call_id = ?1)"
            " RETURNING blob_key;", call);

        /* The call's own rows, then its chat and the chat's files, then the call. */
        aged_exec_id(db, "UPDATE messages SET call_id = NULL WHERE call_id = ?1 AND channel_id NOT IN"
                         " (SELECT id FROM channels WHERE call_id = ?1);", call);
        aged_exec_id(db, "DELETE FROM call_recordings WHERE call_id = ?1;", call);
        aged_exec_id(db, "DELETE FROM call_transcript_lines WHERE transcript_id IN"
                         " (SELECT id FROM call_transcripts WHERE call_id = ?1);", call);
        aged_exec_id(db, "DELETE FROM call_transcripts WHERE call_id = ?1;", call);
        aged_exec_id(db, "DELETE FROM call_events WHERE call_id = ?1;", call);
        aged_exec_id(db, "DELETE FROM call_invitees WHERE call_id = ?1;", call);
        aged_exec_id(db, "DELETE FROM call_participants WHERE call_id = ?1;", call);
        aged_exec_id(db, "DELETE FROM snippets_fts WHERE rowid IN (SELECT a.id FROM attachments a"
                         " JOIN channels c ON c.id = a.channel_id WHERE c.call_id = ?1);", call);
        aged_exec_id(db, "DELETE FROM attachment_media WHERE attachment_id IN (SELECT a.id FROM attachments a"
                         " JOIN channels c ON c.id = a.channel_id WHERE c.call_id = ?1) OR poster_id IN"
                         " (SELECT a.id FROM attachments a JOIN channels c ON c.id = a.channel_id WHERE c.call_id = ?1)"
                         " OR transcript_id IN"
                         " (SELECT a.id FROM attachments a JOIN channels c ON c.id = a.channel_id WHERE c.call_id = ?1);", call);
        uint64_t chats[8]; int nch = 0;
        if (sqlite3_prepare_v2(db, "SELECT id FROM channels WHERE call_id = ?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)call);
            while (sqlite3_step(st) == SQLITE_ROW && nch < 8) chats[nch++] = (uint64_t)sqlite3_column_int64(st, 0);
        }
        sqlite3_finalize(st);
        for (int k = 0; k < nch; k++) {
            /* The files go first, by message and by channel, so purge_channel
             * meets no row naming them. */
            aged_exec_id(db, "UPDATE attachments SET message_id = NULL WHERE channel_id = ?1;", chats[k]);
            aged_exec_id(db, "DELETE FROM attachments WHERE channel_id = ?1;", chats[k]);
            purge_channel(db, chats[k]);
        }
        aged_exec_id(db, "DELETE FROM calls WHERE id = ?1;", call);
    }
}

/* Run one maintenance pass. Three tiers in order, stopping at the batch cap so a
 * badly over-limit box recovers across several passes instead of stalling the
 * daemon in one long sweep (REQ-212/218). */
ocd_dbres *ocd_dbw_process_storage_maint(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_STORAGE_MAINT;
    r->conn_id = j->conn_id;

    size_t cap = j->maint_batch ? j->maint_batch : 64;
    r->reclaim = calloc(cap, sizeof *r->reclaim);
    if (!r->reclaim) { free(r); return NULL; }

    uint64_t now = dbw_now_ms();
    sqlite3_stmt *st = NULL;

    /* Age out the audit log alongside the blobs (REQ-251a), per family. */
    prune_audit(db, j->audit_max_age_ms);
    ocd_dbw_email_prune(db);
    /* Encrypted DMs closed a day ago (PRIVATE-DM.md). */
    purge_closed_e2e(db, now);
    /* Summary notices a day after they were seen; unseen ones stay. */
    if (sqlite3_prepare_v2(db, "DELETE FROM summary_notices WHERE seen_at_ms IS NOT NULL AND seen_at_ms < ?1;", -1,
                           &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)(now > OCD_SUM_NOTICE_KEEP_MS ? now - OCD_SUM_NOTICE_KEEP_MS : 0));
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    st = NULL;
    /* Calls' recordings kept their days (OPENCHIME_CALL_RECORDING_DAYS, CALLS.md
     * §8): one older, from its call's end, goes -- its bytes and its row; the
     * message that carried it shows it gone, as any file reclaimed. */
    if (j->maint_rec_days) prune_recordings(db, r, cap, now, j->maint_rec_days);
    if (j->maint_widget_days) ocd_dbw_widget_idle(db, r, now, j->maint_widget_days, j->maint_batch ? j->maint_batch : 64);
    /* Message retention (REQ-250): messages, and calls, past the age go, in one
     * transaction, a bounded batch a pass. */
    if (j->maint_retention_days) {
        const uint64_t keep = (uint64_t)j->maint_retention_days * 24ull * 60 * 60 * 1000;
        const uint32_t batch = j->maint_batch ? j->maint_batch : 64;
        sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
        purge_aged(db, r, cap, now, keep, batch);
        purge_aged_calls(db, r, cap, now, keep, batch);
        sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    }

    /* Tier 0 (ARCH-111): read-aloud renderings, before anything a user uploaded.
     * A rendering is the daemon's own work and can be made again from the message
     * it speaks, so under pressure it is the cheapest thing in the store to lose:
     * the cost is one re-render, and nothing is shown in its place. Least recently
     * listened to first, and no tombstone — unlike an attachment (ARCH-77), there
     * is nothing for a reader to be told about. */
    if (j->maint_evict && r->n_reclaim < cap) {
        st = NULL;
        if (sqlite3_prepare_v2(db,
                "SELECT handle, model_version, blob_key FROM rendered_audio"
                " ORDER BY last_used_ms ASC LIMIT ?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)(cap - r->n_reclaim));
            while (sqlite3_step(st) == SQLITE_ROW && r->n_reclaim < cap) {
                const void *handle = sqlite3_column_blob(st, 0);
                int handle_len = sqlite3_column_bytes(st, 0);
                const unsigned char *ver = sqlite3_column_text(st, 1);
                const char *key = (const char *)sqlite3_column_text(st, 2);
                char *dup = key ? strdup(key) : NULL;
                if (!dup) continue;
                sqlite3_stmt *del = NULL;
                int gone = 0;
                if (sqlite3_prepare_v2(db,
                        "DELETE FROM rendered_audio WHERE handle = ?1 AND model_version = ?2;",
                        -1, &del, NULL) == SQLITE_OK) {
                    sqlite3_bind_blob(del, 1, handle, handle_len, SQLITE_TRANSIENT);
                    sqlite3_bind_text(del, 2, ver ? (const char *)ver : "", -1, SQLITE_TRANSIENT);
                    gone = sqlite3_step(del) == SQLITE_DONE && sqlite3_changes(db) > 0;
                    sqlite3_finalize(del);
                }
                if (!gone) { free(dup); continue; }
                /* attachment_id 0: this is not an attachment, and the net thread
                 * needs only the key to delete the bytes. */
                r->reclaim[r->n_reclaim].storage_key = dup;
                r->reclaim[r->n_reclaim].attachment_id = 0;
                r->n_reclaim++;
                r->maint_renders++;
            }
            sqlite3_finalize(st);
        }
    }

    /* Exported copies (ARCH-135) go with their video: every pass, pressure or
     * not, a copy whose video has been reclaimed is deleted. Then, under
     * pressure, they are reclaimed with the read-aloud renderings above, least
     * recently used first: a copy is the daemon's own work and is made again
     * from its video, so it is as cheap to lose. No tombstone either. */
    for (int under_pressure = 0; under_pressure < 2 && r->n_reclaim < cap; under_pressure++) {
        if (under_pressure && !j->maint_evict) break;
        st = NULL;
        if (sqlite3_prepare_v2(db, under_pressure
                ? "SELECT attachment_id, version, blob_key FROM exported_video"
                  " ORDER BY last_used_ms ASC LIMIT ?1;"
                : "SELECT e.attachment_id, e.version, e.blob_key FROM exported_video e"
                  "  JOIN attachments a ON a.id = e.attachment_id"
                  " WHERE a.reclaimed_at_ms != 0 LIMIT ?1;", -1, &st, NULL) != SQLITE_OK) {
            sqlite3_finalize(st);
            continue;
        }
        sqlite3_bind_int64(st, 1, (sqlite3_int64)(cap - r->n_reclaim));
        while (sqlite3_step(st) == SQLITE_ROW && r->n_reclaim < cap) {
            sqlite3_int64 att = sqlite3_column_int64(st, 0);
            const unsigned char *ver = sqlite3_column_text(st, 1);
            const char *key = (const char *)sqlite3_column_text(st, 2);
            char *dup = key ? strdup(key) : NULL;
            if (!dup) continue;
            sqlite3_stmt *del = NULL;
            int gone = 0;
            if (sqlite3_prepare_v2(db, "DELETE FROM exported_video WHERE attachment_id = ?1 AND version = ?2;",
                                   -1, &del, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(del, 1, att);
                sqlite3_bind_text(del, 2, ver ? (const char *)ver : "", -1, SQLITE_TRANSIENT);
                gone = sqlite3_step(del) == SQLITE_DONE && sqlite3_changes(db) > 0;
                sqlite3_finalize(del);
            }
            if (!gone) { free(dup); continue; }
            r->reclaim[r->n_reclaim].storage_key = dup;     /* not an attachment: the key alone */
            r->reclaim[r->n_reclaim].attachment_id = 0;
            r->n_reclaim++;
            r->maint_renders++;
        }
        sqlite3_finalize(st);
    }

    /* Image previews (ARCH-137) are derived data too, and go the same way as
     * the exported copies: every pass, pressure or not, a preview whose
     * attachment's bytes are gone (reclaimed, or the row itself deleted) goes
     * with them; and under pressure, least recently served first, before any
     * attachment tier below. No tombstone: a client that finds a rung missing
     * shows the original. */
    for (int under_pressure = 0; under_pressure < 2 && r->n_reclaim < cap; under_pressure++) {
        if (under_pressure && !j->maint_evict) break;
        st = NULL;
        if (sqlite3_prepare_v2(db, under_pressure
                ? "SELECT attachment_id, rung, storage_key FROM attachment_previews"
                  " ORDER BY last_used_ms ASC LIMIT ?1;"
                : "SELECT p.attachment_id, p.rung, p.storage_key FROM attachment_previews p"
                  "  LEFT JOIN attachments a ON a.id = p.attachment_id"
                  " WHERE a.id IS NULL OR a.reclaimed_at_ms != 0 LIMIT ?1;", -1, &st, NULL) != SQLITE_OK) {
            sqlite3_finalize(st);
            continue;
        }
        sqlite3_bind_int64(st, 1, (sqlite3_int64)(cap - r->n_reclaim));
        while (sqlite3_step(st) == SQLITE_ROW && r->n_reclaim < cap) {
            sqlite3_int64 att = sqlite3_column_int64(st, 0);
            int rung = sqlite3_column_int(st, 1);
            const char *key = (const char *)sqlite3_column_text(st, 2);
            char *dup = key ? strdup(key) : NULL;
            if (!dup) continue;
            sqlite3_stmt *del = NULL;
            int gone = 0;
            if (sqlite3_prepare_v2(db, "DELETE FROM attachment_previews WHERE attachment_id = ?1 AND rung = ?2;",
                                   -1, &del, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(del, 1, att);
                sqlite3_bind_int(del, 2, rung);
                gone = sqlite3_step(del) == SQLITE_DONE && sqlite3_changes(db) > 0;
                sqlite3_finalize(del);
            }
            if (!gone) { free(dup); continue; }
            r->reclaim[r->n_reclaim].storage_key = dup;     /* not an attachment: the key alone */
            r->reclaim[r->n_reclaim].attachment_id = 0;
            r->n_reclaim++;
            r->maint_previews++;
        }
        sqlite3_finalize(st);
    }

    /* Tier 1 (REQ-213): orphans — uploaded but never referenced by a message,
     * and old enough that an in-flight upload cannot be caught by mistake. This
     * is the sweep migration 0009's index was created for, and it is pure
     * garbage collection: nobody was ever promised these bytes. */
    if (sqlite3_prepare_v2(db,
            "SELECT id, storage_key FROM attachments "
            "WHERE message_id IS NULL AND reclaimed_at_ms = 0 AND created_at_ms < ?1 "
            /* An AVATAR is an attachment no message references, so it looks
             * exactly like an orphan to this sweep — and would have been collected an
             * hour after being set, leaving every profile picture in the workspace
             * silently blank. The other two tiers below need the same exclusion for
             * the same reason: an avatar is in use even though nothing points at it
             * from `messages`. */
            "  AND id NOT IN (SELECT avatar_attachment_id FROM users "
            "                  WHERE avatar_attachment_id IS NOT NULL) "
            "  AND id NOT IN (SELECT attachment_id FROM custom_emoji) "
            /* A deleted message's file, kept to be restored for
             * OPENCHIME_FILE_RECOVERY_DAYS after it was detached (REQ-052). */
            "  AND NOT (detached_at_ms > 0 AND detached_at_ms >= ?3) "
            /* A video message's POSTER is the same case again, with a lifetime
             * that ends: it is in use for exactly as long as its video is linked
             * and not reclaimed. Once the video goes — deleted with its message,
             * never sent, or reclaimed by the tiers below — the poster is an
             * orphan like any other and this tier collects it. */
            "  AND id NOT IN (SELECT m.poster_id FROM attachment_media m "
            "                   JOIN attachments v ON v.id = m.attachment_id "
            "                  WHERE m.poster_id IS NOT NULL "
            "                    AND (v.message_id IS NOT NULL "
            /* ...or kept to be restored, with its video (REQ-052) */
            "                         OR (v.detached_at_ms > 0 AND v.detached_at_ms >= ?3)) "
            "                    AND v.reclaimed_at_ms = 0) "
            /* A transcript, the same: in use while its video is. */
            "  AND id NOT IN (SELECT m.transcript_id FROM attachment_media m "
            "                   JOIN attachments v ON v.id = m.attachment_id "
            "                  WHERE m.transcript_id IS NOT NULL "
            "                    AND (v.message_id IS NOT NULL "
            "                         OR (v.detached_at_ms > 0 AND v.detached_at_ms >= ?3)) "
            "                    AND v.reclaimed_at_ms = 0) "
            "ORDER BY created_at_ms ASC LIMIT ?2;", -1, &st, NULL) == SQLITE_OK) {
        uint64_t cutoff = (now > j->maint_grace_ms) ? now - j->maint_grace_ms : 0;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cutoff);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)cap);
        {
            uint64_t keep = (uint64_t)ocd_config_get()->file_recovery_days * 86400000ull;
            sqlite3_bind_int64(st, 3, (sqlite3_int64)(keep ? (now > keep ? now - keep : 0) : now + 1));
        }
        while (sqlite3_step(st) == SQLITE_ROW && r->n_reclaim < cap) {
            if (ocd_dbw_reclaim_add(db, r, cap, (uint64_t)sqlite3_column_int64(st, 0),
                            (const char *)sqlite3_column_text(st, 1), now, OCD_RECLAIM_ORPHAN))
                r->maint_orphans++;
        }
        sqlite3_finalize(st);
    }

    /* Tier 2a (REQ-217): past the configured maximum age. A standing policy, not
     * a response to pressure — it runs whether or not the disk is tight. */
    if (j->maint_max_age_ms && r->n_reclaim < cap) {
        st = NULL;
        if (sqlite3_prepare_v2(db,
                "SELECT id, storage_key FROM attachments "
                "WHERE reclaimed_at_ms = 0 AND created_at_ms < ?1 "
                "  AND id NOT IN (SELECT avatar_attachment_id FROM users "
                "                  WHERE avatar_attachment_id IS NOT NULL) "
                /* A custom emoji is in use for the same non-obvious reason an avatar
                 * is: no message references it, so it looks like an orphan. */
                "  AND id NOT IN (SELECT attachment_id FROM custom_emoji) "
                /* Posters are never chosen on their own account: one goes with
                 * its video (reclaim_poster_of), so a video is never left
                 * showing a blank still. */
                "  AND id NOT IN (SELECT poster_id FROM attachment_media WHERE poster_id IS NOT NULL) "
                "  AND id NOT IN (SELECT transcript_id FROM attachment_media WHERE transcript_id IS NOT NULL) "
                "ORDER BY created_at_ms ASC LIMIT ?2;", -1, &st, NULL) == SQLITE_OK) {
            uint64_t cutoff = (now > j->maint_max_age_ms) ? now - j->maint_max_age_ms : 0;
            sqlite3_bind_int64(st, 1, (sqlite3_int64)cutoff);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)(cap - r->n_reclaim));
            while (sqlite3_step(st) == SQLITE_ROW && r->n_reclaim < cap) {
                if (ocd_dbw_reclaim_add(db, r, cap, (uint64_t)sqlite3_column_int64(st, 0),
                                (const char *)sqlite3_column_text(st, 1), now, OCD_RECLAIM_EXPIRED)) {
                    r->maint_expired++;
                    reclaim_poster_of(db, r, cap, (uint64_t)sqlite3_column_int64(st, 0), now, OCD_RECLAIM_EXPIRED);
                }
            }
            sqlite3_finalize(st);
        }
    }

    /* Tier 2b (REQ-215): under pressure, evict the oldest attachments regardless
     * of age — the destructive tier, and the only one that removes something a
     * user can still see. The caller sets maint_evict only when free space is
     * actually below the pressure watermark and the operator has not disabled
     * it. The grace window protects a file shared into a live conversation from
     * vanishing mid-discussion. */
    if (j->maint_evict && r->n_reclaim < cap) {
        st = NULL;
        if (sqlite3_prepare_v2(db,
                "SELECT id, storage_key FROM attachments "
                "WHERE reclaimed_at_ms = 0 AND created_at_ms < ?1 "
                "  AND id NOT IN (SELECT avatar_attachment_id FROM users "
                "                  WHERE avatar_attachment_id IS NOT NULL) "
                /* A custom emoji is in use for the same non-obvious reason an avatar
                 * is: no message references it, so it looks like an orphan. */
                "  AND id NOT IN (SELECT attachment_id FROM custom_emoji) "
                /* Posters are never chosen on their own account: one goes with
                 * its video (reclaim_poster_of), so a video is never left
                 * showing a blank still. */
                "  AND id NOT IN (SELECT poster_id FROM attachment_media WHERE poster_id IS NOT NULL) "
                "  AND id NOT IN (SELECT transcript_id FROM attachment_media WHERE transcript_id IS NOT NULL) "
                "ORDER BY created_at_ms ASC LIMIT ?2;", -1, &st, NULL) == SQLITE_OK) {
            uint64_t cutoff = (now > j->maint_grace_ms) ? now - j->maint_grace_ms : 0;
            sqlite3_bind_int64(st, 1, (sqlite3_int64)cutoff);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)(cap - r->n_reclaim));
            while (sqlite3_step(st) == SQLITE_ROW && r->n_reclaim < cap) {
                if (ocd_dbw_reclaim_add(db, r, cap, (uint64_t)sqlite3_column_int64(st, 0),
                                (const char *)sqlite3_column_text(st, 1), now, OCD_RECLAIM_EVICTED)) {
                    r->maint_evicted++;
                    reclaim_poster_of(db, r, cap, (uint64_t)sqlite3_column_int64(st, 0), now, OCD_RECLAIM_EVICTED);
                }
            }
            sqlite3_finalize(st);
        }
    }
    return r;
}
