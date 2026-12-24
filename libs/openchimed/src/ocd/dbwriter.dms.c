/* The database writer (dbwriter.h): direct messages -- opening one, a group DM or
 * an end-to-end DM, closing it, blocks and DM privacy. */

#include "ocd/dbwriter.priv.h"

static ocd_dbres *process_open_e2e_dm(sqlite3 *db, const ocd_job *j);

/* --- Blocks and DM privacy ---------------------------------------------------
 * A block is its blocker's alone. The blocked person cannot start a direct
 * conversation with the blocker, and what they still send into one the two share
 * is kept for its other members but withheld from the blocker: a row in
 * withheld_messages per message, so lifting the block brings none of it back.
 * DM privacy 'nobody' refuses every new direct conversation naming that person.
 * Both refusals are the same OCW_ERR_DM_REFUSED, which says neither. Channels are
 * untouched: there, muting a person is the tool. */
int ocd_dbw_is_blocked(sqlite3 *db, uint64_t blocker, uint64_t who) {
    sqlite3_stmt *st = NULL;
    int found = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM blocks WHERE user_id=?1 AND blocked_id=?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)blocker);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)who);
        found = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return found;
}

static int dm_closed(sqlite3 *db, uint64_t uid) {
    sqlite3_stmt *st = NULL;
    int closed = 0;
    if (sqlite3_prepare_v2(db, "SELECT dm_privacy='nobody' FROM users WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        closed = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    return closed;
}

/* Whom `uid` blocks and their DM privacy, as BLOCKS carries them. */
void ocd_dbw_fill_blocks(sqlite3 *db, uint64_t uid, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    r->bl_ids = calloc(OCW_MAX_BLOCKS, sizeof *r->bl_ids);
    if (!r->bl_ids) return;
    sqlite3_prepare_v2(db, "SELECT blocked_id FROM blocks WHERE user_id=?1 ORDER BY blocked_id;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    while (r->bl_n < OCW_MAX_BLOCKS && sqlite3_step(st) == SQLITE_ROW)
        r->bl_ids[r->bl_n++] = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    r->bl_privacy = dm_closed(db, uid) ? OCW_DM_PRIVACY_NOBODY : OCW_DM_PRIVACY_ANYONE;
    r->bl_have = 1;
}

/* Block or unblock one person (SET_BLOCK), audited in the moderation family.
 * Yourself, nobody, the workspace's own sender or no one at all is ignored. */
ocd_dbres *ocd_dbw_process_set_block(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_BLOCKS;
    r->user_id = j->user_id;
    uint64_t who = j->target_user_id;
    if (who && who != j->user_id) {
        sqlite3_stmt *st = NULL;
        if (j->block_on)
            sqlite3_prepare_v2(db,
                "INSERT OR IGNORE INTO blocks(user_id, blocked_id, created_at_ms) "
                "SELECT ?1, ?2, ?3 WHERE EXISTS(SELECT 1 FROM users WHERE id=?2 AND is_system=0) "
                /* At most what BLOCKS carries: past it, a block was kept here
                 * and missing from the list every device was told. */
                "  AND (SELECT COUNT(*) FROM blocks WHERE user_id=?1) < ?4;", -1, &st, NULL);
        else
            sqlite3_prepare_v2(db, "DELETE FROM blocks WHERE user_id=?1 AND blocked_id=?2;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)who);
        if (j->block_on) { sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms()); sqlite3_bind_int(st, 4, (int)OCW_MAX_BLOCKS); }
        int changed = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
        sqlite3_finalize(st);
        if (changed)
            ocd_dbw_audit_actor(db, OCD_AUDIT_MODERATION, j->block_on ? "block.place" : "block.lift",
                        j->user_id, who, NULL, 1, NULL);
    }
    ocd_dbw_fill_blocks(db, j->user_id, r);
    return r;
}

ocd_dbres *ocd_dbw_process_set_dm_privacy(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_BLOCKS;
    r->user_id = j->user_id;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE users SET dm_privacy=?2 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_text(st, 2, j->dm_privacy == OCW_DM_PRIVACY_NOBODY ? "nobody" : "anyone", -1, SQLITE_STATIC);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    ocd_dbw_fill_blocks(db, j->user_id, r);
    return r;
}

/* Every block in the workspace, for an owner or admin (LIST_BLOCKS), newest
 * first. Authorized on the CURRENT role. */
ocd_dbres *ocd_dbw_process_list_blocks(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_BLOCK_LIST;
    uint8_t role = OCW_ROLE_MEMBER;
    if (!ocd_dbw_user_role(db, j->user_id, &role) || !ocd_role_can_manage_members(role)) {
        r->type = OCD_RES_BLOCK_LIST_ERR;
        r->err_code = OCW_ERR_FORBIDDEN;
        return r;
    }
    r->blk_entries = calloc(OCW_BLOCK_LIST_MAX, sizeof *r->blk_entries);
    if (!r->blk_entries) { r->type = OCD_RES_BLOCK_LIST_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT user_id, blocked_id, created_at_ms FROM blocks ORDER BY created_at_ms DESC LIMIT ?1;",
                       -1, &st, NULL);
    sqlite3_bind_int(st, 1, (int)OCW_BLOCK_LIST_MAX);
    while (r->n_blk < OCW_BLOCK_LIST_MAX && sqlite3_step(st) == SQLITE_ROW) {
        ocw_block_entry *e = &r->blk_entries[r->n_blk++];
        e->blocker_id = (uint64_t)sqlite3_column_int64(st, 0);
        e->blocked_id = (uint64_t)sqlite3_column_int64(st, 1);
        e->since_ms   = (uint64_t)sqlite3_column_int64(st, 2);
    }
    sqlite3_finalize(st);
    return r;
}

/* Open (or get) the DM between the caller and target (REQ-050). A DM is a
 * kind='dm' channel with exactly its participants — two for a normal DM, or one
 * for a **self-DM** (target == self: a personal "notes to self" space, REQ-055).
 * Idempotent — an existing DM is returned rather than a duplicate created.
 * Replies CHANNEL_INFO (kind=DM), pushed to the peer (not for a self-DM).
 * Messaging/backfill/search then work through the normal membership path. */
/* Who may be in a DM: a person, or an app's bot (docs/details/APPS.md §4),
 * which opens one through the HTTP API and is written to in one. */
static int dm_party(sqlite3 *db, uint64_t uid) {
    return ocd_dbw_user_kind_is(db, uid, "human") || ocd_dbw_user_kind_is(db, uid, "bot");
}

/* Opened again by someone who had closed it: open for them. 1 when it was closed. */
static int reopen_for(sqlite3 *db, uint64_t cid, uint64_t uid) {
    sqlite3_stmt *st = NULL;
    int was = 0;
    if (sqlite3_prepare_v2(db, "UPDATE channel_members SET closed=0 WHERE channel_id=?1 AND user_id=?2 AND closed=1;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)uid);
        was = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) > 0;
    }
    sqlite3_finalize(st);
    return was;
}

ocd_dbres *ocd_dbw_process_open_dm(sqlite3 *db, const ocd_job *j) {
    if (j->e2e) return process_open_e2e_dm(db, j);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    uint64_t self = j->user_id, other = j->target_user_id;
    if (other == 0) {   /* no such user */
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    int self_dm = (other == self);
    uint8_t trole = OCW_ROLE_MEMBER;
    if (!self_dm && !ocd_dbw_user_role(db, other, &trole)) {   /* unknown target: no disclosure */
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    /* A visitor is nobody's DM, and opens none (SCHEMA.md §3bj): answered as an
     * unknown target is, so nothing says a visitor is there. */
    if (!dm_party(db, self) || !dm_party(db, other)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    /* Blocked by them: no conversation, new or old, is opened, and the answer
     * says no more than a closed door does. */
    if (!self_dm && ocd_dbw_is_blocked(db, other, self)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_DM_REFUSED; return r;
    }

    /* A DM's IDENTITY is its participant set, stored as `dm_key` under a unique
     * index (migration 0019) — not its membership rows, which anything that
     * removes a user could delete out from under us, stranding the channel and
     * letting the next OPEN_DM create a duplicate. One indexed probe. */
    char key[48];
    if (self_dm) snprintf(key, sizeof key, "%llu", (unsigned long long)self);
    else snprintf(key, sizeof key, "%llu,%llu",
                  (unsigned long long)(self < other ? self : other),
                  (unsigned long long)(self < other ? other : self));

    uint64_t cid = 0;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT id FROM channels WHERE kind='dm' AND dm_key=?1;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW) cid = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);

    /* Membership may have been damaged by an older build; re-assert it so the
     * conversation stays reachable rather than silently empty. */
    if (cid != 0) {
        ocd_dbw_add_membership(db, cid, self);
        if (!self_dm) ocd_dbw_add_membership(db, cid, other);
    }

    /* A removed member's DM is still there and is found above; a new one with
     * them is refused, as an unknown user is. */
    if (cid == 0 && !self_dm && ocd_dbw_user_disabled(db, other)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    /* Taking no new direct conversations: refused, the same way; one that
     * already exists stands. */
    if (cid == 0 && !self_dm && dm_closed(db, other)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_DM_REFUSED; return r;
    }

    if (cid == 0) {
        sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
        sqlite3_prepare_v2(db,
            "INSERT INTO channels(kind,name,is_public,created_at_ms,dm_key) "
            "VALUES('dm',NULL,0,?1,?2);", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
        sqlite3_bind_text(st, 2, key, -1, SQLITE_TRANSIENT);
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) {
            sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
            r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
        }
        cid = (uint64_t)sqlite3_last_insert_rowid(db);
        ocd_dbw_add_membership(db, cid, self);
        if (!self_dm) ocd_dbw_add_membership(db, cid, other);
        sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    }

    r->conv_reopened = (uint8_t)reopen_for(db, cid, self);   /* opened again: not closed any more */
    r->user_id = self;
    r->type = OCD_RES_CHANNEL_INFO;
    ocd_dbw_load_channel_info(db, cid, self, r);
    r->ch_peer = other;                      /* the DM's other participant (self for a self-DM) */
    r->push_user_id = self_dm ? 0 : other;   /* no peer to push a self-DM to */
    return r;
}

/* An encrypted DM's channel (PRIVATE-DM.md): a DM like any other, marked
 * `e2e`, made new for each conversation -- its `dm_key` carries the time and a
 * counter, so it never meets the pair's ordinary DM or an earlier encrypted one
 * under the unique index. Answered as CHANNEL_INFO with `pdm_open` set, and
 * channel_id 0 when it could not be made; the net loop goes on with the
 * invitation, and pushes it to nobody until it is accepted. */
static ocd_dbres *process_open_e2e_dm(sqlite3 *db, const ocd_job *j) {
    static uint64_t seq;
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_CHANNEL_INFO;
    r->pdm_open = 1;
    r->ch_peer = j->target_user_id;
    uint64_t self = j->user_id, other = j->target_user_id;
    uint8_t trole = OCW_ROLE_MEMBER;
    if (!other || other == self || !ocd_dbw_user_role(db, other, &trole) || ocd_dbw_user_disabled(db, other) ||
        ocd_dbw_user_not_person(db, self) || ocd_dbw_user_not_person(db, other)) return r;
    /* Always a new conversation: refused, as plainly as any other, to someone
     * the peer blocks or when the peer takes no new ones. */
    if (ocd_dbw_is_blocked(db, other, self) || dm_closed(db, other)) return r;
    char key[96];
    snprintf(key, sizeof key, "e:%llu,%llu:%llu.%llu",
             (unsigned long long)(self < other ? self : other), (unsigned long long)(self < other ? other : self),
             (unsigned long long)dbw_now_ms(), (unsigned long long)++seq);
    sqlite3_stmt *st = NULL;
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    sqlite3_prepare_v2(db,
        "INSERT INTO channels(kind,name,is_public,created_at_ms,dm_key,e2e) VALUES('dm',NULL,0,?1,?2,1);",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
    sqlite3_bind_text(st, 2, key, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL); return r; }
    uint64_t cid = (uint64_t)sqlite3_last_insert_rowid(db);
    ocd_dbw_add_membership(db, cid, self);
    ocd_dbw_add_membership(db, cid, other);
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    ocd_dbw_load_channel_info(db, cid, self, r);
    r->ch_peer = other;
    return r;
}

/* An encrypted DM ended: closed, as an archived channel is, so nothing more is
 * posted to it; the maintenance pass removes it a day later. */
ocd_dbres *ocd_dbw_process_e2e_close(sqlite3 *db, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE channels SET archived_at_ms=?1 WHERE id=?2 AND e2e=1 AND archived_at_ms IS NULL;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    return NULL;
}

/* A GROUP DM (REQ-056).
 *
 * Deliberately NOT a new `channels.kind`. A group DM is a DM with more than two
 * participants, and the identity of a DM is already its participant set — the
 * `dm_key` under a unique index (migration 0019). So the same key with three or
 * more ids in it IS the group, which means: no migration, no second code path for
 * membership or read access, and no way for a 1:1 and a group to disagree about
 * what a DM is. The client tells them apart by the participant count, which it can
 * see from the roster it already fetches.
 *
 * Reopening the same set returns the same conversation, exactly like OPEN_DM — a
 * group DM you cannot get back to is a lost conversation. */
ocd_dbres *ocd_dbw_process_open_group_dm(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;

    /* The participant set: the caller plus the named others, deduplicated. Sorted,
     * because the key must not depend on the order the client listed them in. */
    uint64_t ids[OCW_MAX_GROUP_DM + 1];
    int n = 0;
    /* A visitor opens no DM (SCHEMA.md §3bj). */
    if (ocd_dbw_user_is_visitor(db, j->user_id)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    ids[n++] = j->user_id;
    for (uint16_t i = 0; i < j->n_group_uids && n <= (int)OCW_MAX_GROUP_DM; i++) {
        uint64_t u = j->group_uids[i];
        if (!u) continue;
        int dup = 0;
        for (int k = 0; k < n; k++) if (ids[k] == u) dup = 1;
        if (dup) continue;
        uint8_t role = OCW_ROLE_MEMBER;
        /* An unknown or disabled user, or a visitor, is refused without saying
         * which — the same no-disclosure rule OPEN_DM follows. */
        if (!ocd_dbw_user_role(db, u, &role) || ocd_dbw_user_disabled(db, u) || !dm_party(db, u)) {
            r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
        }
        /* Anyone named who blocks the caller: refused, as a 1:1 is. */
        if (ocd_dbw_is_blocked(db, u, j->user_id)) {
            r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_DM_REFUSED; return r;
        }
        ids[n++] = u;
    }
    /* Three is the floor: two participants is a 1:1 DM and must reuse that path, or
     * the same pair would end up with two conversations. */
    if (n < 3) { r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_MALFORMED_FRAME; return r; }
    for (int a = 0; a < n; a++)
        for (int b = a + 1; b < n; b++)
            if (ids[b] < ids[a]) { uint64_t t = ids[a]; ids[a] = ids[b]; ids[b] = t; }

    char key[24 * (OCW_MAX_GROUP_DM + 1)];
    size_t at = 0;
    for (int i = 0; i < n; i++)
        at += (size_t)snprintf(key + at, sizeof key - at, "%s%llu", i ? "," : "",
                               (unsigned long long)ids[i]);

    uint64_t cid = 0;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT id FROM channels WHERE kind='dm' AND dm_key=?1;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW) cid = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);

    /* A new one naming anyone who takes no new direct conversations is refused. */
    if (cid == 0)
        for (int i = 0; i < n; i++)
            if (ids[i] != j->user_id && dm_closed(db, ids[i])) {
                r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_DM_REFUSED; return r;
            }
    if (cid == 0) {
        sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
        sqlite3_prepare_v2(db,
            "INSERT INTO channels(kind,name,is_public,created_at_ms,dm_key) "
            "VALUES('dm',NULL,0,?1,?2);", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
        sqlite3_bind_text(st, 2, key, -1, SQLITE_TRANSIENT);
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) {
            sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
            r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
        }
        cid = (uint64_t)sqlite3_last_insert_rowid(db);
        for (int i = 0; i < n; i++) ocd_dbw_add_membership(db, cid, ids[i]);
        sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    } else {
        /* Re-assert membership, as OPEN_DM does: anything that removed a user must
         * not leave a group conversation unreachable for them. */
        for (int i = 0; i < n; i++) ocd_dbw_add_membership(db, cid, ids[i]);
    }

    r->conv_reopened = (uint8_t)reopen_for(db, cid, j->user_id);
    r->user_id = j->user_id;
    r->type = OCD_RES_CHANNEL_INFO;
    ocd_dbw_load_channel_info(db, cid, j->user_id, r);
    /* peer 0 marks it as a group rather than a 1:1 — there is no single other
     * person to name, and the client titles it from the roster. */
    r->ch_peer = 0;
    /* Fan the new conversation out to the other participants through the members
     * list the CHANNEL_INFO broadcast already uses, so it appears in their sidebar
     * now rather than at their next refresh. push_user_id carries one user and a
     * group has several. */
    r->ch_fanout = 1;
    r->members = malloc((size_t)n * sizeof *r->members);
    if (r->members) {
        r->n_members = 0;
        for (int i = 0; i < n; i++) r->members[r->n_members++] = ids[i];
    }
    return r;
}

/* People added to a DM, in place (PROTOCOL.md §5.16g): the conversation keeps
 * its id and its history, and its participant set -- its `dm_key` -- grows.
 * Refused for an encrypted DM, for someone not in it, past the cap, and when
 * the new set already has a conversation of its own (DM_EXISTS, naming it, for
 * the client to open instead). "From now", the new people's history floor is
 * the newest message there was, so they read only what comes after. */
ocd_dbres *ocd_dbw_process_add_to_dm(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_CHANNEL_ERR;
    r->channel_id = j->channel_id;
    if (ocd_dbw_user_is_visitor(db, j->user_id)) { r->err_code = OCW_ERR_FORBIDDEN; return r; }
    sqlite3_stmt *st = NULL;
    int is_dm = 0, e2e = 0;
    sqlite3_prepare_v2(db, "SELECT kind='dm', e2e FROM channels WHERE id=?1;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    if (sqlite3_step(st) == SQLITE_ROW) { is_dm = sqlite3_column_int(st, 0); e2e = sqlite3_column_int(st, 1); }
    sqlite3_finalize(st);
    if (!is_dm) { r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r; }
    if (e2e) { r->err_code = OCW_ERR_FORBIDDEN; return r; }         /* its keys are two devices' */
    /* Who is in it now. */
    uint64_t ids[OCW_MAX_GROUP_DM + 1];
    int n = 0, me = 0;
    sqlite3_prepare_v2(db, "SELECT user_id FROM channel_members WHERE channel_id=?1 ORDER BY user_id;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    while (sqlite3_step(st) == SQLITE_ROW) {
        uint64_t u = (uint64_t)sqlite3_column_int64(st, 0);
        if (u == j->user_id) me = 1;
        if (n < (int)OCW_MAX_GROUP_DM + 1) ids[n++] = u;
        else { n++; }
    }
    sqlite3_finalize(st);
    if (!me) { r->err_code = OCW_ERR_NOT_A_MEMBER; return r; }
    uint64_t added[OCW_MAX_GROUP_DM];
    int na = 0;
    for (uint16_t i = 0; i < j->n_group_uids && i < OCW_MAX_GROUP_DM; i++) {
        uint64_t u = j->group_uids[i];
        if (!u) continue;
        int dup = 0;
        for (int k = 0; k < n && k < (int)OCW_MAX_GROUP_DM + 1; k++) if (ids[k] == u) dup = 1;
        if (dup) continue;
        uint8_t role = OCW_ROLE_MEMBER;
        if (!ocd_dbw_user_role(db, u, &role) || ocd_dbw_user_disabled(db, u) || ocd_dbw_user_not_person(db, u)) {
            r->err_code = OCW_ERR_FORBIDDEN; return r;          /* unknown or not a person: as OPEN_GROUP_DM says */
        }
        if (ocd_dbw_is_blocked(db, u, j->user_id) || dm_closed(db, u)) { r->err_code = OCW_ERR_DM_REFUSED; return r; }
        if (n >= (int)OCW_MAX_GROUP_DM + 1) { r->err_code = OCW_ERR_MALFORMED_FRAME; return r; }   /* the cap */
        ids[n++] = u;
        added[na++] = u;
    }
    if (!na) {   /* nobody new: nothing changes, and the conversation is said as it is */
        r->type = OCD_RES_CHANNEL_INFO;
        ocd_dbw_load_channel_info(db, j->channel_id, j->user_id, r);
        return r;
    }
    for (int a = 0; a < n; a++)
        for (int b = a + 1; b < n; b++)
            if (ids[b] < ids[a]) { uint64_t t = ids[a]; ids[a] = ids[b]; ids[b] = t; }
    char key[24 * (OCW_MAX_GROUP_DM + 1)];
    size_t at = 0;
    for (int i = 0; i < n; i++)
        at += (size_t)snprintf(key + at, sizeof key - at, "%s%llu", i ? "," : "", (unsigned long long)ids[i]);
    /* Those people already have a conversation: that one, not a second. */
    uint64_t other = 0;
    sqlite3_prepare_v2(db, "SELECT id FROM channels WHERE kind='dm' AND dm_key=?1 AND id<>?2;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
    if (sqlite3_step(st) == SQLITE_ROW) other = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    if (other) { r->err_code = OCW_ERR_DM_EXISTS; r->channel_id = other; return r; }

    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    uint64_t floor = 0;
    if (j->dm_history == OCW_DM_HISTORY_FROM_NOW) {
        sqlite3_prepare_v2(db, "SELECT COALESCE(MAX(id), 0) FROM messages WHERE channel_id=?1;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
        if (sqlite3_step(st) == SQLITE_ROW) floor = (uint64_t)sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    int ok = 1;
    for (int i = 0; i < na; i++) {
        ocd_dbw_add_membership(db, j->channel_id, added[i]);
        sqlite3_prepare_v2(db, "UPDATE channel_members SET history_from_id=?3 WHERE channel_id=?1 AND user_id=?2;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)added[i]);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)floor);
        ok &= sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
    }
    sqlite3_prepare_v2(db, "UPDATE channels SET dm_key=?2 WHERE id=?1;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    sqlite3_bind_text(st, 2, key, -1, SQLITE_TRANSIENT);
    ok &= sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) { sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL); r->err_code = OCW_ERR_INTERNAL; return r; }
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    /* Said in it, after the floor, so the new people read it too. */
    {
        char who[256] = "";
        size_t wl = 0;
        for (int i = 0; i < na; i++) {
            char *nm = ocd_dbw_audit_name_of(db, added[i]);
            wl += (size_t)snprintf(who + wl, sizeof who - wl, "%s@%s",
                                   i == 0 ? "" : i == na - 1 ? " and " : ", ", nm ? nm : "someone");
            free(nm);
            if (wl >= sizeof who) break;
        }
        char *by = ocd_dbw_audit_name_of(db, j->user_id);
        ocd_dbw_notice_channel(db, j->channel_id, "@%s added %s%s", by ? by : "someone", who,
                               j->dm_history == OCW_DM_HISTORY_FROM_NOW ? ", from now on." : ".");
        free(by);
    }
    r->type = OCD_RES_CHANNEL_INFO;
    r->channel_id = j->channel_id;
    ocd_dbw_load_channel_info(db, j->channel_id, j->user_id, r);
    r->ch_peer = 0;                       /* a group now: titled from its roster */
    r->ch_fanout = 1;                     /* to everyone in it, the new people among them */
    r->members = malloc((size_t)n * sizeof *r->members);
    if (r->members) { r->n_members = 0; for (int i = 0; i < n; i++) r->members[r->n_members++] = ids[i]; }
    return r;
}

/* Not a person: a visitor, an agent or a bot. None of them is in a DM, a
 * group DM or a user group. */
int ocd_dbw_user_not_person(sqlite3 *db, uint64_t uid) { return !ocd_dbw_user_kind_is(db, uid, "human"); }

/* ---- A DM turned into a private channel (REQ-400) ----------------------
 *
 * Any participant proposes a name; everyone in the conversation agrees, the
 * proposer by proposing; one decline, or the proposer's withdrawal, ends it.
 * Each step is said in the conversation, whatever the workspace's notices are
 * set to: they are its own record. The answer is the state as it now is, for
 * every member; with the channel's state when it has just been converted. */

static void dmc_clear(sqlite3 *db, uint64_t cid) {
    sqlite3_stmt *st = NULL;
    const char *q[2] = { "DELETE FROM dm_conversion_votes WHERE channel_id=?1;", "DELETE FROM dm_conversions WHERE channel_id=?1;" };
    for (int i = 0; i < 2; i++) {
        if (sqlite3_prepare_v2(db, q[i], -1, &st, NULL) == SQLITE_OK) { sqlite3_bind_int64(st, 1, (sqlite3_int64)cid); sqlite3_step(st); }
        sqlite3_finalize(st);
    }
}

/* The proposal waiting in `cid` onto `d`: 1 when there is one. */
static int dmc_load(sqlite3 *db, uint64_t cid, struct ocd_dmconv *d) {
    sqlite3_stmt *st = NULL;
    int found = 0;
    memset(d, 0, sizeof *d);
    d->channel_id = cid;
    if (sqlite3_prepare_v2(db, "SELECT proposed_by, name FROM dm_conversions WHERE channel_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
        if (sqlite3_step(st) == SQLITE_ROW) {
            d->proposer = (uint64_t)sqlite3_column_int64(st, 0);
            d->name = strdup((const char *)sqlite3_column_text(st, 1));
            found = 1;
        }
    }
    sqlite3_finalize(st);
    if (!found) return 0;
    if (sqlite3_prepare_v2(db, "SELECT user_id FROM dm_conversion_votes WHERE channel_id=?1 ORDER BY agreed_at_ms, user_id;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
        while (sqlite3_step(st) == SQLITE_ROW && d->n < 9) d->agreed[d->n++] = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return 1;
}

static int dmc_count(sqlite3 *db, const char *sql, uint64_t cid) {
    sqlite3_stmt *st = NULL;
    int n = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
        if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    return n;
}

static int dmc_name_taken(sqlite3 *db, const char *name) {
    sqlite3_stmt *st = NULL;
    int taken = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM channels WHERE kind='channel' AND lower(name)=lower(?1);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        taken = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return taken;
}

static void dmc_vote(sqlite3 *db, uint64_t cid, uint64_t uid) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO dm_conversion_votes(channel_id, user_id, agreed_at_ms) VALUES(?1, ?2, ?3);",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)uid);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

static void dmc_say(sqlite3 *db, uint64_t cid, uint64_t uid, const char *what) {
    char *who = ocd_dbw_audit_name_of(db, uid);
    ocd_dbw_notice_channel(db, cid, "@%s %s", who ? who : "someone", what);
    free(who);
}

/* Everyone agreed: a private channel now, in one step, keeping all it holds. */
static int dmc_convert(sqlite3 *db, uint64_t cid, const struct ocd_dmconv *d) {
    sqlite3_exec(db, "SAVEPOINT dmconv;", NULL, NULL, NULL);
    sqlite3_stmt *st = NULL;
    int ok = sqlite3_prepare_v2(db, "UPDATE channels SET kind='channel', name=?2, is_public=0, dm_key=NULL, created_by=?3 "
                                    "WHERE id=?1 AND kind='dm';", -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
        sqlite3_bind_text (st, 2, d->name, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)d->proposer);
        ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
    }
    sqlite3_finalize(st);
    if (ok && sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO channel_managers(channel_id, user_id, granted_by, granted_at_ms) "
                                     "VALUES(?1, ?2, ?2, ?3);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)d->proposer);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    if (ok) dmc_clear(db, cid);
    sqlite3_exec(db, ok ? "RELEASE dmconv;" : "ROLLBACK TO dmconv; RELEASE dmconv;", NULL, NULL, NULL);
    return ok;
}

ocd_dbres *ocd_dbw_process_dm_conversion(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    r->type = OCD_RES_CHANNEL_ERR;
    uint64_t cid = j->channel_id, me = j->user_id;
    if (!ocd_dbw_channel_exists(db, cid, NULL) || !ocd_dbw_is_member(db, cid, me)) { r->err_code = OCW_ERR_NOT_A_MEMBER; return r; }
    if (ocd_dbw_named_channel_exists(db, cid, NULL)) { r->err_code = OCW_ERR_INVALID_CHANNEL; return r; }   /* a channel already */
    if (ocd_dbw_channel_is_e2e(db, cid)) { r->err_code = OCW_ERR_FORBIDDEN; return r; }
    int members = dmc_count(db, "SELECT COUNT(*) FROM channel_members WHERE channel_id=?1;", cid);
    struct ocd_dmconv d;
    int waiting = dmc_load(db, cid, &d);
    if (j->type == OCD_JOB_DMCONV_PROPOSE) {
        size_t nlen = j->ch_name ? strlen(j->ch_name) : 0;
        if (members < 2) { free(d.name); r->err_code = OCW_ERR_INVALID_CHANNEL; return r; }   /* a DM with oneself */
        if (waiting) { free(d.name); r->err_code = OCW_ERR_FORBIDDEN; return r; }            /* one at a time */
        if (nlen == 0 || nlen > OCW_MAX_CHANNEL_NAME) { r->err_code = OCW_ERR_INVALID_CHANNEL; return r; }
        if (dmc_name_taken(db, j->ch_name)) { r->err_code = OCW_ERR_CHANNEL_EXISTS; return r; }
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, "INSERT INTO dm_conversions(channel_id, proposed_by, name, created_at_ms) VALUES(?1, ?2, ?3, ?4);",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)me);
            sqlite3_bind_text (st, 3, j->ch_name, -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        dmc_vote(db, cid, me);
        char what[OCW_MAX_CHANNEL_NAME + 48];
        snprintf(what, sizeof what, "proposed turning this into #%s", j->ch_name);
        dmc_say(db, cid, me, what);
    } else if (j->type == OCD_JOB_DMCONV_WITHDRAW) {
        if (!waiting) { r->err_code = OCW_ERR_INVALID_CHANNEL; return r; }
        if (d.proposer != me) { free(d.name); r->err_code = OCW_ERR_FORBIDDEN; return r; }
        free(d.name);
        dmc_clear(db, cid);
        dmc_say(db, cid, me, "withdrew the proposal");
    } else {
        if (!waiting) { r->err_code = OCW_ERR_INVALID_CHANNEL; return r; }
        if (!j->dmc_agree) {
            free(d.name);
            dmc_clear(db, cid);
            dmc_say(db, cid, me, "declined, so the proposal is withdrawn");
        } else {
            dmc_vote(db, cid, me);
            dmc_say(db, cid, me, "agreed");
            int agreed = dmc_count(db, "SELECT COUNT(*) FROM dm_conversion_votes v JOIN channel_members m "
                                       "ON m.channel_id=v.channel_id AND m.user_id=v.user_id WHERE v.channel_id=?1;", cid);
            if (agreed >= members) {
                /* Everyone: made a channel now, unless its name was taken meanwhile. */
                if (dmc_name_taken(db, d.name)) {
                    dmc_clear(db, cid);
                    char what[OCW_MAX_CHANNEL_NAME + 64];
                    snprintf(what, sizeof what, "#%s is taken now, so the proposal is withdrawn.", d.name);
                    ocd_dbw_notice_channel(db, cid, "%s", what);
                } else if (dmc_convert(db, cid, &d)) {
                    ocd_dbw_notice_channel(db, cid, "This conversation is now #%s.", d.name);
                    r->dmc_converted = 1;
                }
            }
            free(d.name);
        }
    }
    r->type = OCD_RES_DMCONV;
    dmc_load(db, cid, &r->dmc);
    r->dmc.channel_id = cid;
    if (r->dmc_converted) {
        ocd_dbw_load_channel_info(db, cid, me, r);
        r->ch_fanout = 1;
    }
    ocd_dbw_load_members(db, cid, r);
    return r;
}

/* Out of a group message (REQ-056): three or more people, not encrypted. The
 * people left are its people now, so its key is theirs; when they have another
 * conversation already, that one keeps the key and this one is left without, so
 * opening those people again opens the other, and this keeps what was said in
 * it. A proposal to make it a channel waiting on everyone goes with them. */
int ocd_dbw_leave_group_dm(sqlite3 *db, const ocd_job *j, ocd_dbres *r) {
    uint64_t cid = j->channel_id, left[OCW_MAX_GROUP_DM + 1];
    sqlite3_stmt *st = NULL;
    int n = 0, me = 0;
    if (sqlite3_prepare_v2(db, "SELECT m.user_id FROM channel_members m JOIN channels c ON c.id=m.channel_id "
                               "WHERE m.channel_id=?1 AND c.kind='dm' AND c.e2e=0 ORDER BY m.user_id;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
        while (sqlite3_step(st) == SQLITE_ROW) {
            uint64_t u = (uint64_t)sqlite3_column_int64(st, 0);
            if (u == j->user_id) me = 1;
            else if (n < (int)OCW_MAX_GROUP_DM + 1) left[n++] = u;
        }
    }
    sqlite3_finalize(st);
    if (!me || n < 2) return 0;                       /* two people's is closed, not left */
    char key[24 * (OCW_MAX_GROUP_DM + 1)];
    size_t at = 0;
    for (int i = 0; i < n; i++)
        at += (size_t)snprintf(key + at, sizeof key - at, "%s%llu", i ? "," : "", (unsigned long long)left[i]);
    sqlite3_exec(db, "SAVEPOINT leave_dm;", NULL, NULL, NULL);
    ocd_dbw_membership_sync(db, cid, j->user_id, 0);
    int ok = sqlite3_prepare_v2(db, "UPDATE channels SET dm_key=CASE WHEN EXISTS(SELECT 1 FROM channels o WHERE o.kind='dm' "
                                    "AND o.dm_key=?2 AND o.id<>?1) THEN NULL ELSE ?2 END WHERE id=?1;", -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
        sqlite3_bind_text(st, 2, key, -1, SQLITE_TRANSIENT);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    ok = ok && !ocd_dbw_is_member(db, cid, j->user_id);
    struct ocd_dmconv d;
    int waiting = ok && dmc_load(db, cid, &d);
    if (waiting) { free(d.name); dmc_clear(db, cid); }
    sqlite3_exec(db, ok ? "RELEASE leave_dm;" : "ROLLBACK TO leave_dm; RELEASE leave_dm;", NULL, NULL, NULL);
    if (!ok) { r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_INTERNAL; r->channel_id = cid; return 1; }
    dmc_say(db, cid, j->user_id, waiting ? "left, so the proposal to make this a channel is withdrawn." : "left.");
    r->type = OCD_RES_CHANNEL_INFO;
    r->channel_id = cid;
    ocd_dbw_load_channel_info(db, cid, j->user_id, r);               /* ch_joined now 0 */
    r->ch_fanout = 1;
    ocd_dbw_load_members(db, cid, r);
    if (waiting) {                                                   /* and that nothing is proposed now */
        r->type = OCD_RES_DMCONV;
        r->dmc.channel_id = cid;
        r->dmc_converted = 1;
    }
    return 1;
}

void ocd_dbw_dmconv_pending(sqlite3 *db, uint64_t user_id, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    size_t cap = 0;
    if (sqlite3_prepare_v2(db, "SELECT d.channel_id FROM dm_conversions d JOIN channel_members m "
                               "ON m.channel_id=d.channel_id AND m.user_id=?1;", -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); return; }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)user_id);
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (r->n_dmc_pending == cap) {
            size_t nc = cap ? cap * 2 : 4;
            struct ocd_dmconv *g = realloc(r->dmc_pending, nc * sizeof *g);
            if (!g) break;
            r->dmc_pending = g; cap = nc;
        }
        uint64_t cid = (uint64_t)sqlite3_column_int64(st, 0);
        if (dmc_load(db, cid, &r->dmc_pending[r->n_dmc_pending])) r->n_dmc_pending++;
    }
    sqlite3_finalize(st);
}
