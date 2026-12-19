/* The database writer (dbwriter.h): channels -- creating, changing and removing
 * them, joining and leaving, their managers and groups, and the read cursor. */

#include "ocd/dbwriter.priv.h"
#include "oct/url.h"

/* Does a *named channel* (kind='channel', not a DM) exist? The channel-
 * management ops (join/leave/invite/remove) operate only on named channels;
 * DMs are managed only via OPEN_DM. Fills *is_public. */
int ocd_dbw_named_channel_exists(sqlite3 *db, uint64_t channel_id, uint8_t *is_public) {
    sqlite3_stmt *st = NULL;
    int found = 0;
    sqlite3_prepare_v2(db,
        "SELECT is_public FROM channels WHERE id=? AND kind='channel';", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    if (sqlite3_step(st) == SQLITE_ROW) {
        if (is_public) *is_public = (uint8_t)(sqlite3_column_int(st, 0) != 0);
        found = 1;
    }
    sqlite3_finalize(st);
    return found;
}

/* A channel's description, for whoever may READ the channel (REQ-034): any
 * tenant user for a public one -- whose topic the channel directory already
 * shows them -- and members only for a private one.
 *
 * "No such channel" and "a private channel you are not in" get the SAME answer,
 * because ocd_dbw_channel_read_access cannot tell them apart and must not: a different
 * error for the second would say the channel exists. */
ocd_dbres *ocd_dbw_process_get_channel_description(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    if (!ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r;
    }
    r->type = OCD_RES_CHANNEL_DESCRIPTION;

    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT description FROM channels WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL) {
        const unsigned char *d = sqlite3_column_text(st, 0);
        size_t n = (size_t)sqlite3_column_bytes(st, 0);
        if (n > OCW_MAX_DESCRIPTION) n = OCW_MAX_DESCRIPTION;   /* never more than the cap */
        if (d && n) {
            r->body = malloc(n);
            if (r->body) { memcpy(r->body, d, n); r->body_len = n; }
        }
    }
    sqlite3_finalize(st);
    return r;
}

/* One channel's CHANNEL_INFO, read for the asker alone (GET_CHANNEL_INFO): who
 * made it and manages it with the rest. Refused as the description is to
 * someone who may not read the channel. */
ocd_dbres *ocd_dbw_process_get_channel_info(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    if (!ocd_dbw_channel_read_access(db, j->channel_id, j->user_id) ||
        !ocd_dbw_load_channel_info(db, j->channel_id, j->user_id, r)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r;
    }
    r->type = OCD_RES_CHANNEL_INFO;
    r->ch_reply_only = 1;
    return r;
}

/* Is `user_id` in a group that `channel_id` has? */
int ocd_dbw_member_via_group(sqlite3 *db, uint64_t channel_id, uint64_t user_id) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT 1 FROM channel_groups cg JOIN user_group_members gm ON gm.group_id = cg.group_id "
        "WHERE cg.channel_id = ?1 AND gm.user_id = ?2 LIMIT 1;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)user_id);
    int via = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return via;
}

/* In the channel only through a group: a row, not added directly, which a
 * group the channel has accounts for. What leave and remove refuse (REQ-309). */
static int member_only_via_group(sqlite3 *db, uint64_t channel_id, uint64_t user_id) {
    sqlite3_stmt *st = NULL;
    int only = 0;
    sqlite3_prepare_v2(db, "SELECT direct FROM channel_members WHERE channel_id=? AND user_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)user_id);
    if (sqlite3_step(st) == SQLITE_ROW) only = sqlite3_column_int(st, 0) == 0;
    sqlite3_finalize(st);
    return only && ocd_dbw_member_via_group(db, channel_id, user_id);
}

/* Public channel `channel_id` made by `uid`: channel_created, to whoever
 * takes it, whatever their channels. */
static void owh_channel_created(sqlite3 *db, uint64_t channel_id, uint64_t uid, const char *name, size_t nlen, uint64_t created) {
    size_t n = 0;
    uint64_t *ids = ocd_dbw_owh_wanted(db, 0, "channel_created", &n);
    if (!n) { free(ids); return; }
    owh_sb b = { 0 };
    char ets[32];
    ocd_dbw_owh_event_ts(ets);
    ocd_dbw_sb_fmt(&b, "{\"type\":\"channel_created\",\"channel\":{\"id\":\"C%llu\",\"is_channel\":true,\"name\":",
                   (unsigned long long)channel_id);
    ocd_dbw_sb_json(&b, name, nlen);
    ocd_dbw_sb_str(&b, ",\"name_normalized\":");
    ocd_dbw_sb_json(&b, name, nlen);
    ocd_dbw_sb_fmt(&b, ",\"created\":%llu,\"creator\":\"U%llu\",\"is_shared\":false,\"is_org_shared\":false},"
                   "\"event_ts\":\"%s\"}", (unsigned long long)(created / 1000u), (unsigned long long)uid, ets);
    if (!b.bad) ocd_dbw_owh_queue(db, ids, n, b.p);
    free(b.p);
    free(ids);
}

/* `channel_id` renamed (`what` channel_rename), archived or unarchived, by `uid`. */
static void owh_channel(sqlite3 *db, uint64_t channel_id, uint64_t uid, const char *what) {
    size_t n = 0;
    uint64_t *ids = ocd_dbw_owh_wanted(db, channel_id, what, &n);
    if (!n) { free(ids); return; }
    owh_sb b = { 0 };
    if (strcmp(what, "channel_rename") == 0) {
        sqlite3_stmt *st = NULL;
        char *name = NULL;
        uint64_t created = 0;
        if (sqlite3_prepare_v2(db, "SELECT COALESCE(name,''), created_at_ms FROM channels WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
            if (sqlite3_step(st) == SQLITE_ROW) {
                name = strdup((const char *)sqlite3_column_text(st, 0));
                created = (uint64_t)sqlite3_column_int64(st, 1);
            }
        }
        sqlite3_finalize(st);
        ocd_dbw_sb_fmt(&b, "{\"type\":\"channel_rename\",\"channel\":{\"id\":\"C%llu\",\"name\":", (unsigned long long)channel_id);
        ocd_dbw_sb_jstr(&b, name);
        ocd_dbw_sb_fmt(&b, ",\"created\":%llu}}", (unsigned long long)(created / 1000u));
        free(name);
    } else {
        ocd_dbw_sb_fmt(&b, "{\"type\":\"%s\",\"channel\":\"C%llu\",\"user\":\"U%llu\"}", what,
               (unsigned long long)channel_id, (unsigned long long)uid);
    }
    if (!b.bad) ocd_dbw_owh_queue(db, ids, n, b.p);
    free(b.p);
    free(ids);
}

/* `uid` set `channel_id`'s topic or purpose (`field`) to `v` (`vlen` bytes;
 * none: cleared): the message Slack posts for it, channel_topic or
 * channel_purpose, with the new text in `field`. */
static void owh_said(sqlite3 *db, uint64_t channel_id, uint64_t uid, const char *field, const char *v, size_t vlen) {
    owh_sb text = { 0 }, extra = { 0 };
    char sub[24];
    snprintf(sub, sizeof sub, "channel_%s", field);
    if (vlen) {
        ocd_dbw_sb_fmt(&text, "<@U%llu> set the channel %s: ", (unsigned long long)uid, field);
        ocd_dbw_sb_add(&text, v, vlen);
    } else ocd_dbw_sb_fmt(&text, "<@U%llu> cleared the channel %s", (unsigned long long)uid, field);
    ocd_dbw_sb_fmt(&extra, ",\"%s\":", field);
    ocd_dbw_sb_json(&extra, vlen ? v : "", vlen);
    if (!text.bad && !extra.bad) ocd_dbw_owh_subtype(db, channel_id, uid, sub, text.p, extra.p);
    free(text.p);
    free(extra.p);
}

/* `uid` renamed `channel_id` from `old` to `name`: channel_name. */
static void owh_renamed(sqlite3 *db, uint64_t channel_id, uint64_t uid, const char *old, const char *name, size_t nlen) {
    owh_sb text = { 0 }, extra = { 0 };
    ocd_dbw_sb_fmt(&text, "<@U%llu> has renamed the channel from \"%s\" to \"", (unsigned long long)uid, old ? old : "");
    ocd_dbw_sb_add(&text, name, nlen);
    ocd_dbw_sb_str(&text, "\"");
    ocd_dbw_sb_str(&extra, ",\"old_name\":");
    ocd_dbw_sb_jstr(&extra, old);
    ocd_dbw_sb_str(&extra, ",\"name\":");
    ocd_dbw_sb_json(&extra, name, nlen);
    if (!text.bad && !extra.bad) ocd_dbw_owh_subtype(db, channel_id, uid, "channel_name", text.p, extra.p);
    free(text.p);
    free(extra.p);
}

/* A channel's groups, in the order they were added. */
uint16_t ocd_dbw_channel_group_ids(sqlite3 *db, uint64_t channel_id, uint64_t *out, uint16_t cap) {
    sqlite3_stmt *st = NULL;
    uint16_t n = 0;
    sqlite3_prepare_v2(db, "SELECT group_id FROM channel_groups WHERE channel_id=? "
                           "ORDER BY added_at_ms, group_id;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    while (sqlite3_step(st) == SQLITE_ROW && n < cap) out[n++] = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return n;
}

/* Give a channel a group, or take it away (REQ-309): any member of the channel
 * may, as any member may invite a person. Answered as an INVITE is -- the
 * channel's state to the actor -- with who gained or lost it by the change. */

ocd_dbres *ocd_dbw_process_channel_group(sqlite3 *db, const ocd_job *j, int add) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    if (!ocd_dbw_named_channel_exists(db, j->channel_id, NULL)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r;
    }
    if (!ocd_dbw_is_member(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    if (!ocd_dbw_group_exists(db, j->group_id)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_UNKNOWN_GROUP; return r;
    }
    uint64_t have[OCW_MAX_CHANNEL_GROUPS];
    uint16_t nh = ocd_dbw_channel_group_ids(db, j->channel_id, have, OCW_MAX_CHANNEL_GROUPS);
    int already = 0;
    for (uint16_t i = 0; i < nh; i++) if (have[i] == j->group_id) already = 1;
    if (add && !already && nh >= OCW_MAX_CHANNEL_GROUPS) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_INVALID_GROUP; return r;
    }
    size_t nu = 0;
    uint64_t *users = ocd_dbw_ids_of(db, "SELECT user_id FROM user_group_members WHERE group_id=?1;", j->group_id, &nu);
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    sqlite3_stmt *st = NULL;
    if (add) {
        sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO channel_groups(channel_id,group_id,added_by,added_at_ms) "
                               "VALUES(?,?,?,?);", -1, &st, NULL);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
    } else {
        sqlite3_prepare_v2(db, "DELETE FROM channel_groups WHERE channel_id=? AND group_id=?;", -1, &st, NULL);
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->group_id);
    sqlite3_step(st);
    int changed = sqlite3_changes(db) > 0;
    sqlite3_finalize(st);
    if (changed) {
        ocd_dbw_note_change(db, r, j->channel_id, 0, 0);
        r->mchan[r->n_mchan - 1].groups_changed = 1;
        /* Told, always, as one added alone is: someone put them in the
         * channel, through a group of theirs. */
        char *who = NULL, *ch = NULL, *handle = NULL;
        if (add) {
            who = ocd_dbw_audit_name_of(db, j->user_id);
            sqlite3_stmt *q = NULL;
            sqlite3_prepare_v2(db, "SELECT (SELECT name FROM channels WHERE id=?1), "
                                   "(SELECT handle FROM user_groups WHERE id=?2);", -1, &q, NULL);
            sqlite3_bind_int64(q, 1, (sqlite3_int64)j->channel_id);
            sqlite3_bind_int64(q, 2, (sqlite3_int64)j->group_id);
            if (sqlite3_step(q) == SQLITE_ROW) {
                if (sqlite3_column_text(q, 0)) ch = strdup((const char *)sqlite3_column_text(q, 0));
                if (sqlite3_column_text(q, 1)) handle = strdup((const char *)sqlite3_column_text(q, 1));
            }
            sqlite3_finalize(q);
        }
        for (size_t u = 0; u < nu; u++) {
            int d = ocd_dbw_membership_sync(db, j->channel_id, users[u], -1);
            if (d) ocd_dbw_note_change(db, r, j->channel_id, users[u], d > 0);
            if (d > 0 && users[u] != j->user_id)
                ocd_dbw_notice_person(db, users[u], "@%s added you to #%s, through the group @%s.",
                              who ? who : "someone", ch ? ch : "a channel", handle ? handle : "group");
        }
        free(who); free(ch); free(handle);
    }
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    free(users);
    if (changed)
        ocd_dbw_audit_actor_in(db, OCD_AUDIT_ADMIN, add ? "channel.group.add" : "channel.group.remove", j->user_id,
                       j->channel_id, 0, NULL, 1, NULL);
    r->type = OCD_RES_CHANNEL_INFO;
    ocd_dbw_load_channel_info(db, j->channel_id, j->user_id, r);
    ocd_dbw_fill_briefs(db, r);
    return r;
}

/* Fill a result's ch_* fields from the channel row + the actor's membership.
 * Returns 1 if the channel exists (result is a valid CHANNEL_INFO), 0 if not. */
int ocd_dbw_load_channel_info(sqlite3 *db, uint64_t channel_id, uint64_t actor, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    int found = 0;
    sqlite3_prepare_v2(db,
        "SELECT kind, name, is_public, created_at_ms, topic, archived_at_ms, e2e, COALESCE(created_by,0), post_policy, call_policy, hidden_tabs "
        "  FROM channels WHERE id=?;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *kn = sqlite3_column_text(st, 0);
        const unsigned char *nm = sqlite3_column_text(st, 1);
        r->ch_kind       = ocd_dbw_kind_code((const char *)kn);
        r->ch_name       = strdup(nm ? (const char *)nm : "");
        r->ch_is_public  = (uint8_t)(sqlite3_column_int(st, 2) != 0);
        r->ch_created_at = (uint64_t)sqlite3_column_int64(st, 3);
        const unsigned char *tp = sqlite3_column_text(st, 4);
        r->ch_topic      = (tp && tp[0]) ? strdup((const char *)tp) : NULL;
        r->ch_archived   = (uint8_t)(sqlite3_column_type(st, 5) != SQLITE_NULL);
        r->ch_e2e        = (uint8_t)(sqlite3_column_int(st, 6) != 0);
        r->ch_creator    = (uint64_t)sqlite3_column_int64(st, 7);
        r->ch_post_policy = (uint8_t)sqlite3_column_int(st, 8);
        r->ch_call_policy = (uint8_t)sqlite3_column_int(st, 9);
        r->ch_hidden_tabs = (uint8_t)sqlite3_column_int(st, 10);
        r->channel_id    = channel_id;
        found = 1;
    }
    sqlite3_finalize(st);
    /* Its managers (REQ-036b), in the order they were named. */
    free(r->ch_managers); r->ch_managers = NULL; r->n_ch_managers = 0;
    if (found && (r->ch_managers = calloc(OCW_MAX_CHANNEL_MANAGERS, sizeof *r->ch_managers)) != NULL) {
        sqlite3_prepare_v2(db, "SELECT user_id FROM channel_managers WHERE channel_id=?1 "
                               "ORDER BY granted_at_ms, user_id LIMIT ?2;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
        sqlite3_bind_int(st, 2, (int)OCW_MAX_CHANNEL_MANAGERS);
        while (r->n_ch_managers < OCW_MAX_CHANNEL_MANAGERS && sqlite3_step(st) == SQLITE_ROW)
            r->ch_managers[r->n_ch_managers++] = (uint64_t)sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    if (found) r->ch_joined = (uint8_t)(ocd_dbw_is_member(db, channel_id, actor) ? 1 : 0);
    if (found) r->n_ch_groups = ocd_dbw_channel_group_ids(db, channel_id, r->ch_groups, OCW_MAX_CHANNEL_GROUPS);
    /* A DM with more than two participants is a GROUP DM (REQ-056) — the same
     * `kind`, distinguished by its participant set, which is what a DM's identity
     * has always been. Load them so the client can name it. */
    r->n_ch_peers = 0;
    if (found && r->ch_kind == OCW_CHANNEL_KIND_DM) {
        sqlite3_stmt *ps = NULL;
        sqlite3_prepare_v2(db,
            "SELECT user_id FROM channel_members WHERE channel_id=? "
            "ORDER BY joined_at_ms, user_id LIMIT 9;", -1, &ps, NULL);
        sqlite3_bind_int64(ps, 1, (sqlite3_int64)channel_id);
        uint64_t tmp[9]; int tn = 0;
        while (sqlite3_step(ps) == SQLITE_ROW && tn < 9)
            tmp[tn++] = (uint64_t)sqlite3_column_int64(ps, 0);
        sqlite3_finalize(ps);
        if (tn > 2) {
            for (int i = 0; i < tn; i++) r->ch_peers[i] = tmp[i];
            r->n_ch_peers = (uint16_t)tn;
        }
    }
    return found;
}

/* A channel's change, said in it (OPENCHIME_NOTICE_CHANNEL_CHANGES): who, and
 * `what` they did. */
static void channel_change_notice(sqlite3 *db, const ocd_job *j, const char *what) {
    if (!ocd_config_get()->notice_channel_changes) return;
    char *who = ocd_dbw_audit_name_of(db, j->user_id);
    ocd_dbw_notice_channel(db, j->channel_id, "@%s %s", who ? who : "someone", what);
    free(who);
}

/* Everyone still in `channel_id` told its state (CHANNEL_INFO, fanned out),
 * so a member list open elsewhere follows a join, a leave or a removal: they
 * went to the person who acted alone, and every other open list stayed as it
 * was until its channel was opened again. */
static void members_told(sqlite3 *db, uint64_t channel_id, ocd_dbres *r) {
    r->ch_fanout = 1;
    ocd_dbw_load_members(db, channel_id, r);
}

/* Is `user_id` a manager of `channel_id` (REQ-036b)? */
static int is_channel_manager(sqlite3 *db, uint64_t channel_id, uint64_t user_id) {
    sqlite3_stmt *st = NULL;
    int yes = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM channel_managers WHERE channel_id=?1 AND user_id=?2;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)user_id);
        yes = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return yes;
}

/* Grant (`grant` 1) or revoke a channel's manager role (REQ-036b, ARCH-134):
 * by a manager of the channel, an admin or an owner; granted only to a member,
 * revoked from anyone holding it. Holding it already, or not holding it, is a
 * success that changes nothing. Told to every member as CHANNEL_INFO. */
ocd_dbres *ocd_dbw_process_channel_manager(sqlite3 *db, const ocd_job *j, int grant) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    sqlite3_stmt *st = NULL;
    int exists = 0, is_dm = 0;
    sqlite3_prepare_v2(db, "SELECT kind='dm' FROM channels WHERE id=?1;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    if (sqlite3_step(st) == SQLITE_ROW) { exists = 1; is_dm = sqlite3_column_int(st, 0); }
    sqlite3_finalize(st);
    if (!exists) { r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r; }
    if (is_dm)   { r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_INVALID_CHANNEL; return r; }
    uint8_t role = OCW_ROLE_MEMBER;
    ocd_dbw_user_role(db, j->user_id, &role);
    if (!ocd_role_can_moderate(role) && !is_channel_manager(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    uint64_t who = j->target_user_id;
    int changed = 0;
    if (grant) {
        if (!who || !ocd_dbw_is_member(db, j->channel_id, who)) {
            r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
        }
        if (!is_channel_manager(db, j->channel_id, who)) {
            int n = 0;
            sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM channel_managers WHERE channel_id=?1;", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
            if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int(st, 0);
            sqlite3_finalize(st);
            if (n >= (int)OCW_MAX_CHANNEL_MANAGERS) {
                r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_INVALID_CHANNEL; return r;
            }
            sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO channel_managers(channel_id, user_id, granted_by, granted_at_ms) "
                                   "VALUES(?1, ?2, ?3, ?4);", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)who);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
            changed = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
            sqlite3_finalize(st);
        }
    } else {
        sqlite3_prepare_v2(db, "DELETE FROM channel_managers WHERE channel_id=?1 AND user_id=?2;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)who);
        changed = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
        sqlite3_finalize(st);
    }
    if (changed) {
        char cid[24];
        snprintf(cid, sizeof cid, "%llu", (unsigned long long)j->channel_id);
        ocd_dbw_audit_actor_in(db, OCD_AUDIT_ADMIN, grant ? "channel.manager.grant" : "channel.manager.revoke",
                       j->user_id, j->channel_id, who, cid, 1, NULL);
    }
    r->type = OCD_RES_CHANNEL_INFO;
    ocd_dbw_load_channel_info(db, j->channel_id, j->user_id, r);
    r->ch_fanout = 1;              /* every member's view of who runs it */
    ocd_dbw_load_members(db, j->channel_id, r);
    return r;
}

/* Change a channel: topic, name, archive, unarchive (REQ-034/035/036, ARCH-93).
 *
 * One handler for four verbs because they are one row's state and one fan-out.
 * Authority splits on blast radius: a topic is already visible to the channel
 * and trivially corrected, so any member may set it; a rename or an archive
 * changes what people who are NOT looking at the channel see, so both are
 * owner/admin. */
ocd_dbres *ocd_dbw_process_update_channel(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;

    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT kind FROM channels WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    int exists = 0, is_dm = 0, is_search = 0;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *kn = sqlite3_column_text(st, 0);
        exists = 1; is_dm = (kn && strcmp((const char *)kn, "dm") == 0);
        is_search = (kn && strcmp((const char *)kn, "search") == 0);
    }
    sqlite3_finalize(st);
    if (!exists) { r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r; }
    /* A search channel is changed by its query alone (SEARCH-CHANNELS.md): no
     * rename, topic, visibility or archive. */
    if (is_search) {
        r->type = OCD_RES_CHANNEL_ERR;
        r->err_code = ocd_dbw_is_member(db, j->channel_id, j->user_id) ? OCW_ERR_SEARCH_CHANNEL : OCW_ERR_UNKNOWN_CHANNEL;
        return r;
    }
    /* A DM has no name to rename, no topic worth setting, and archiving one is
     * "close the conversation" — a different feature (REQ-235-adjacent), not
     * this one. */
    if (is_dm) { r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_INVALID_CHANNEL; return r; }
    if (!ocd_dbw_is_member(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }

    uint8_t role = OCW_ROLE_MEMBER;
    ocd_dbw_user_role(db, j->user_id, &role);
    size_t vlen = j->ch_name ? strlen(j->ch_name) : 0;

    /* A demo's channels say what the demo is: their text is a moderator's. */
    if (ocd_dbw_demo && (j->chup_op == OCW_CHUP_TOPIC || j->chup_op == OCW_CHUP_DESCRIPTION) &&
        !ocd_role_can_moderate(role)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    if (j->chup_op == OCW_CHUP_TOPIC) {
        if (vlen > OCW_MAX_TOPIC) {
            r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_INVALID_CHANNEL; return r;
        }
        int own = ocd_dbw_owh_txn_begin(db);
        sqlite3_prepare_v2(db, "UPDATE channels SET topic=? WHERE id=?;", -1, &st, NULL);
        if (vlen) sqlite3_bind_text(st, 1, j->ch_name, (int)vlen, SQLITE_STATIC);
        else      sqlite3_bind_null(st, 1);          /* "" clears the topic */
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        sqlite3_step(st); sqlite3_finalize(st);
        owh_said(db, j->channel_id, j->user_id, "topic", j->ch_name, vlen);
        ocd_dbw_owh_txn_end(db, own);
        ocd_dbw_audit_actor_in(db, OCD_AUDIT_ADMIN, "channel.topic", j->user_id, j->channel_id, 0, NULL, 1, NULL);
    } else if (j->chup_op == OCW_CHUP_CALLS_EVERYONE || j->chup_op == OCW_CHUP_CALLS_MANAGERS ||
               j->chup_op == OCW_CHUP_CALLS_NOBODY) {
        /* Who may start a call from it (REQ-301): a manager of the channel, an
         * admin or an owner sets it, as they rename and archive it. */
        if (!ocd_role_can_moderate(role) && !is_channel_manager(db, j->channel_id, j->user_id)) {
            r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
        }
        int pol = j->chup_op == OCW_CHUP_CALLS_MANAGERS ? (int)OCW_CALLS_MANAGERS
                : j->chup_op == OCW_CHUP_CALLS_NOBODY   ? (int)OCW_CALLS_NOBODY : (int)OCW_CALLS_EVERYONE;
        sqlite3_prepare_v2(db, "UPDATE channels SET call_policy=? WHERE id=?;", -1, &st, NULL);
        sqlite3_bind_int  (st, 1, pol);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        sqlite3_step(st); sqlite3_finalize(st);
        static const char *const WHO[] = { "everyone", "managers", "nobody" };
        ocd_dbw_audit_actor_in(db, OCD_AUDIT_ADMIN, "channel.call_policy", j->user_id, j->channel_id, 0,
                               WHO[pol], 1, NULL);
        static const char *const SAID[] = { "let everyone start calls here again.",
                                            "let only this channel's managers and admins start calls here.",
                                            "turned off starting calls here." };
        channel_change_notice(db, j, SAID[pol]);
    } else if (j->chup_op >= OCW_CHUP_HIDE_FILES && j->chup_op <= OCW_CHUP_SHOW_PINS) {
        /* A tab hidden for everyone in it, or shown again (REQ-397): by those
         * who may change its bookmarks, and not while it is archived. */
        if (!ocd_role_can_moderate(role) && !is_channel_manager(db, j->channel_id, j->user_id)) {
            r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
        }
        if (ocd_dbw_channel_is_archived(db, j->channel_id)) {
            r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_CHANNEL_ARCHIVED; return r;
        }
        int bit = j->chup_op == OCW_CHUP_HIDE_FILES || j->chup_op == OCW_CHUP_SHOW_FILES ? (int)OCW_TAB_FILES : (int)OCW_TAB_PINS;
        int hide = j->chup_op == OCW_CHUP_HIDE_FILES || j->chup_op == OCW_CHUP_HIDE_PINS;
        sqlite3_prepare_v2(db, hide ? "UPDATE channels SET hidden_tabs = hidden_tabs | ?1 WHERE id=?2;"
                                    : "UPDATE channels SET hidden_tabs = hidden_tabs & ~?1 WHERE id=?2;", -1, &st, NULL);
        sqlite3_bind_int  (st, 1, bit);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        sqlite3_step(st); sqlite3_finalize(st);
        ocd_dbw_audit_actor_in(db, OCD_AUDIT_ADMIN, "channel.tabs", j->user_id, j->channel_id, 0,
                               hide ? (bit == (int)OCW_TAB_FILES ? "files hidden" : "pins hidden")
                                    : (bit == (int)OCW_TAB_FILES ? "files shown" : "pins shown"), 1, NULL);
    } else if (j->chup_op == OCW_CHUP_DESCRIPTION) {
        /* Any member, on the topic's reasoning (ARCH-93): it is visible to
         * everyone in the channel and a wrong one is corrected in seconds. */
        if (vlen > OCW_MAX_DESCRIPTION) {
            r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_INVALID_CHANNEL; return r;
        }
        int own = ocd_dbw_owh_txn_begin(db);
        sqlite3_prepare_v2(db, "UPDATE channels SET description=? WHERE id=?;", -1, &st, NULL);
        if (vlen) sqlite3_bind_text(st, 1, j->ch_name, (int)vlen, SQLITE_STATIC);
        else      sqlite3_bind_null(st, 1);          /* "" clears it */
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        sqlite3_step(st); sqlite3_finalize(st);
        owh_said(db, j->channel_id, j->user_id, "purpose", j->ch_name, vlen);   /* Slack's purpose */
        ocd_dbw_owh_txn_end(db, own);
        ocd_dbw_audit_actor_in(db, OCD_AUDIT_ADMIN, "channel.description", j->user_id, j->channel_id, 0, NULL, 1, NULL);
        channel_change_notice(db, j, vlen ? "changed this channel's description." : "cleared this channel's description.");
        /* Announced on its own frame, not CHANNEL_INFO: the text does not ride
         * the channel-state frame, so a sidebar has nothing to redraw -- only a
         * member looking at the About has anything to show. */
        r->type = OCD_RES_CHANNEL_DESCRIPTION;
        if (vlen) {
            r->body = malloc(vlen);
            if (r->body) { memcpy(r->body, j->ch_name, vlen); r->body_len = vlen; }
        }
        r->ch_fanout = 1;
        ocd_dbw_load_members(db, j->channel_id, r);
        return r;
    } else if (j->chup_op == OCW_CHUP_RENAME) {
        /* An owner or admin, or a manager of this channel (REQ-036b). */
        if (!ocd_role_can_moderate(role) && !is_channel_manager(db, j->channel_id, j->user_id)) {
            r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
        }
        if (vlen == 0 || vlen > OCW_MAX_CHANNEL_NAME) {
            r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_INVALID_CHANNEL; return r;
        }
        /* Pre-check so the client gets a usable error instead of a constraint
         * failure — the same shape migration 0020 established for create. */
        sqlite3_prepare_v2(db,
            "SELECT 1 FROM channels WHERE kind='channel' AND lower(name)=lower(?) AND id<>?;",
            -1, &st, NULL);
        sqlite3_bind_text(st, 1, j->ch_name, (int)vlen, SQLITE_STATIC);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        int taken = (sqlite3_step(st) == SQLITE_ROW);
        sqlite3_finalize(st);
        if (taken) { r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_CHANNEL_EXISTS; return r; }

        int own = ocd_dbw_owh_txn_begin(db);
        char *was = NULL;
        sqlite3_prepare_v2(db, "SELECT COALESCE(name,'') FROM channels WHERE id=?;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
        if (sqlite3_step(st) == SQLITE_ROW) was = strdup((const char *)sqlite3_column_text(st, 0));
        sqlite3_finalize(st);
        sqlite3_prepare_v2(db, "UPDATE channels SET name=? WHERE id=?;", -1, &st, NULL);
        sqlite3_bind_text(st, 1, j->ch_name, (int)vlen, SQLITE_STATIC);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        sqlite3_step(st); sqlite3_finalize(st);
        owh_channel(db, j->channel_id, j->user_id, "channel_rename");
        owh_renamed(db, j->channel_id, j->user_id, was, j->ch_name, vlen);
        free(was);
        ocd_dbw_owh_txn_end(db, own);
        /* The id is untouched, so membership, history and cursors all follow the
         * rename for free — nothing durable was ever keyed on the name. */
        ocd_dbw_audit_actor_in(db, OCD_AUDIT_ADMIN, "channel.rename", j->user_id, j->channel_id, 0, j->ch_name, 1, NULL);
        {
            char what[OCW_MAX_CHANNEL_NAME + 48];
            snprintf(what, sizeof what, "renamed this channel to #%.*s.", (int)vlen, j->ch_name);
            channel_change_notice(db, j, what);
        }
    } else if (j->chup_op == OCW_CHUP_PRIVATE || j->chup_op == OCW_CHUP_PUBLIC) {
        /* Visibility (REQ-031). Owner/admin, like a rename and an archive: it changes
         * what people who are NOT in the channel can see, which is the line this
         * codebase draws between "any member" and "moderator". */
        if (!ocd_role_can_moderate(role)) {
            r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
        }
        int pub = (j->chup_op == OCW_CHUP_PUBLIC);
        /* No membership surgery in either direction, and that is deliberate:
         *
         *   PUBLIC -> PRIVATE: read access is `is_public=1 OR ocd_dbw_is_member`, so the flag
         *   alone pins the audience to the people who actually JOINED. Anyone who was
         *   only browsing loses access, which is what "make it private" means.
         *
         *   PRIVATE -> PUBLIC: nobody is added, because membership is a subscription
         *   (it drives the sidebar and delivery cursors), not permission. Everyone can
         *   now READ it; the members are still the members.
         *
         * The history is untouched either way — a channel's messages have never been
         * keyed on its visibility, so there is nothing to migrate and nothing that can
         * be half-migrated. */
        sqlite3_prepare_v2(db, "UPDATE channels SET is_public=? WHERE id=?;", -1, &st, NULL);
        sqlite3_bind_int  (st, 1, pub ? 1 : 0);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        sqlite3_step(st); sqlite3_finalize(st);
        /* Audited as two distinct actions rather than one "visibility changed": going
         * public is a disclosure of everything said in there while it was private, and
         * an audit reader should not have to open the row to see which way it went. */
        ocd_dbw_audit_actor_in(db, OCD_AUDIT_ADMIN, pub ? "channel.public" : "channel.private",
                       j->user_id, j->channel_id, 0, NULL, 1, NULL);
        channel_change_notice(db, j, pub ? "made this channel public." : "made this channel private.");
    } else if (j->chup_op == OCW_CHUP_POST_MANAGERS || j->chup_op == OCW_CHUP_POST_EVERYONE) {
        /* Who may post: a manager of the channel, an admin or an owner sets it,
         * as they rename and archive it. */
        if (!ocd_role_can_moderate(role) && !is_channel_manager(db, j->channel_id, j->user_id)) {
            r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
        }
        int restrict_ = (j->chup_op == OCW_CHUP_POST_MANAGERS);
        sqlite3_prepare_v2(db, "UPDATE channels SET post_policy=? WHERE id=?;", -1, &st, NULL);
        sqlite3_bind_int  (st, 1, restrict_ ? (int)OCW_POST_MANAGERS : (int)OCW_POST_EVERYONE);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        sqlite3_step(st); sqlite3_finalize(st);
        ocd_dbw_audit_actor_in(db, OCD_AUDIT_ADMIN, "channel.post_policy", j->user_id, j->channel_id, 0,
                               restrict_ ? "managers" : "everyone", 1, NULL);
        channel_change_notice(db, j, restrict_ ? "let only this channel's managers and admins post here."
                                               : "let everyone post here again.");
    } else if (j->chup_op == OCW_CHUP_ARCHIVE || j->chup_op == OCW_CHUP_UNARCHIVE) {
        if (!ocd_role_can_moderate(role) && !is_channel_manager(db, j->channel_id, j->user_id)) {
            r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
        }
        int on = (j->chup_op == OCW_CHUP_ARCHIVE);
        sqlite3_prepare_v2(db, "UPDATE channels SET archived_at_ms=? WHERE id=?;", -1, &st, NULL);
        if (on) sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
        else    sqlite3_bind_null(st, 1);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        int own = ocd_dbw_owh_txn_begin(db);
        sqlite3_step(st); sqlite3_finalize(st);
        owh_channel(db, j->channel_id, j->user_id, on ? "channel_archive" : "channel_unarchive");
        ocd_dbw_owh_txn_end(db, own);
        ocd_dbw_audit_actor_in(db, OCD_AUDIT_ADMIN, on ? "channel.archive" : "channel.unarchive",
                       j->user_id, j->channel_id, 0, NULL, 1, NULL);
        channel_change_notice(db, j, on ? "archived this channel." : "unarchived this channel.");
    } else {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_INVALID_CHANNEL; return r;
    }

    r->type = OCD_RES_CHANNEL_INFO;
    ocd_dbw_load_channel_info(db, j->channel_id, j->user_id, r);
    r->ch_fanout = 1;              /* everyone's sidebar is affected, not just mine */
    ocd_dbw_load_members(db, j->channel_id, r);
    return r;
}

/* Create a named channel (REQ-050); the creator auto-joins. */
ocd_dbres *ocd_dbw_process_create_channel(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;

    size_t nlen = j->ch_name ? strlen(j->ch_name) : 0;
    if (nlen == 0 || nlen > OCW_MAX_CHANNEL_NAME) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_INVALID_CHANNEL; return r;
    }
    /* Its topic and description, made with it, held to the bounds setting
     * them later is (UPDATE_CHANNEL). */
    size_t tlen = j->ch_topic ? strlen(j->ch_topic) : 0, dlen = j->ch_descr ? strlen(j->ch_descr) : 0;
    if (tlen > OCW_MAX_TOPIC || dlen > OCW_MAX_DESCRIPTION) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_INVALID_CHANNEL; return r;
    }

    /* Names are unique case-insensitively (migration 0020). Check first so the
     * caller gets a specific "that name is taken" rather than a generic internal
     * error off the unique index — the index is the backstop, not the message. */
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT 1 FROM channels WHERE kind='channel' AND lower(name)=lower(?1);", -1, &st, NULL);
    sqlite3_bind_text(st, 1, j->ch_name, (int)nlen, SQLITE_STATIC);
    int taken = (sqlite3_step(st) == SQLITE_ROW);
    sqlite3_finalize(st);
    if (taken) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_CHANNEL_EXISTS; return r;
    }

    sqlite3_prepare_v2(db,
        "INSERT INTO channels(kind,name,is_public,created_at_ms,created_by,topic,description) "
        "VALUES('channel',?,?,?,?,?,?);",
        -1, &st, NULL);
    sqlite3_bind_text(st, 1, j->ch_name, (int)nlen, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, j->ch_is_public ? 1 : 0);
    uint64_t made_at = dbw_now_ms();
    sqlite3_bind_int64(st, 3, (sqlite3_int64)made_at);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)j->user_id);
    if (tlen) sqlite3_bind_text(st, 5, j->ch_topic, (int)tlen, SQLITE_STATIC); else sqlite3_bind_null(st, 5);   /* none, as a cleared one is */
    if (dlen) sqlite3_bind_text(st, 6, j->ch_descr, (int)dlen, SQLITE_STATIC); else sqlite3_bind_null(st, 6);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
    }
    uint64_t cid = (uint64_t)sqlite3_last_insert_rowid(db);
    ocd_dbw_add_membership(db, cid, j->user_id);
    /* Its creator is its first manager (REQ-036b). */
    sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO channel_managers(channel_id, user_id, granted_by, granted_at_ms) "
                           "VALUES(?1, ?2, ?2, ?3);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
    sqlite3_step(st);
    sqlite3_finalize(st);
    /* A new public channel, said where the workspace is told to say it, and to
     * the apps and webhooks that listen for one. */
    if (j->ch_is_public) {
        owh_channel_created(db, cid, j->user_id, j->ch_name, nlen, made_at);
        char *who = ocd_dbw_audit_name_of(db, j->user_id);
        ocd_dbw_notice_named(db, ocd_config_get()->notice_channel_created, "@%s created #%.*s.",
                     who ? who : "someone", (int)nlen, j->ch_name);
        free(who);
    }

    r->type = OCD_RES_CHANNEL_INFO;
    ocd_dbw_load_channel_info(db, cid, j->user_id, r);
    return r;
}

/* List the channels visible to the user: every public channel plus any private
 * channel they belong to, each flagged with whether they are a member. */
/* CHANNEL_VISITED: the member opened the channel. Stamped at most once an hour
 * a channel, so switching back and forth writes nothing; not a member, nothing.
 * Nobody is answered: the stamp is read with the next CHANNEL_LIST. */
#define OCD_VISIT_COALESCE_MS (60u * 60u * 1000u)
ocd_dbres *ocd_dbw_process_channel_visited(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_OK;
    int64_t now = (int64_t)dbw_now_ms();
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "UPDATE channel_members SET last_visit_ms=?3 WHERE channel_id=?1 AND user_id=?2 "
            "AND ?3 - last_visit_ms >= ?4;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 3, now);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)OCD_VISIT_COALESCE_MS);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    return r;
}

ocd_dbres *ocd_dbw_process_list_channels(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_CHANNEL_LIST;

    /* Every public named channel, plus any named channel or DM the user belongs
     * to. DMs are members-only (is_public=0) and surface only to their two
     * participants (REQ-050). */
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT c.id, c.name, c.is_public, "
        "  EXISTS(SELECT 1 FROM channel_members m WHERE m.channel_id=c.id AND m.user_id=?1), c.kind, "
        /* Newest top-level message, and how many the user has not acked (REQ-090)
         * — so a cache-less client can sort and badge the sidebar immediately. */
        "  (SELECT COALESCE(MAX(x.created_at_ms),0) FROM messages x "
        "     WHERE x.channel_id=c.id AND (x.parent_id IS NULL OR x.also_channel=1)), "
        /* A badge counts what WOULD HAVE NOTIFIED, with the schedule and the
         * pause left out: those govern when to interrupt you, not whether a
         * message mattered, so a night of quiet hours still leaves a count in
         * the morning. Everything else is the evaluator's — mute silences
         * absolutely, a priority person pierces the level, and MENTIONS is
         * satisfied by a mention or a keyword hit. Thread replies are not here
         * -- they badge the Threads view -- unless also posted to the channel
         * (REQ-062), when they count here once, as a top-level message does.
         *
         * This is oct_notify_decide reduced for quiet=0, paused=0 and written as
         * SQL, because a badge is a COUNT over a channel's backlog rather than a
         * decision about one message. It is a restatement, and the parity sweep
         * is what stops it drifting: every state it can express is compared
         * against the evaluator's own answer. */
        "  (SELECT COUNT(*) FROM messages x "
        "     WHERE x.channel_id=c.id AND (x.parent_id IS NULL OR x.also_channel=1) AND x.author_id<>?1 "
        /* The workspace's notices are no one's unread (oct_notify_decide's `own`). */
        "       AND x.author_id NOT IN (SELECT su.id FROM users su WHERE su.is_system=1) "
        "       AND x.deleted_at_ms IS NULL "
        "       AND x.id > COALESCE((SELECT dc.message_id FROM delivery_cursors dc "
        "                             WHERE dc.user_id=?1 AND dc.channel_id=c.id),0) "
        "       AND COALESCE((SELECT np.muted FROM notification_prefs np "
        "                      WHERE np.user_id=?1 AND np.channel_id=c.id),0) = 0 "
        /* Nor is a person the reader muted (`muted_author`), whoever else they are. */
        "       AND NOT EXISTS(SELECT 1 FROM muted_users mu "
        "                       WHERE mu.user_id=?1 AND mu.muted_id=x.author_id) "
        /* Nor what a block withheld from them, which they never receive. */
        "       AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id=?1 AND wm.message_id=x.id)" " AND" OCD_SQL_ABOVE_FLOOR("?1", "x.id") " "
        "       AND ( EXISTS(SELECT 1 FROM priority_people pp "
        "                     WHERE pp.user_id=?1 AND pp.person_id=x.author_id) "
        "          OR COALESCE((SELECT np.level FROM notification_prefs np "
        "                        WHERE np.user_id=?1 AND np.channel_id=c.id), "
        "                      (SELECT u2.notify_default FROM users u2 WHERE u2.id=?1)) = 0 "
        "          OR ( COALESCE((SELECT np.level FROM notification_prefs np "
        "                          WHERE np.user_id=?1 AND np.channel_id=c.id), "
        "                        (SELECT u2.notify_default FROM users u2 WHERE u2.id=?1)) = 1 "
        "               AND EXISTS(SELECT 1 FROM mentions mn WHERE mn.message_id=x.id "
        "                           AND ((mn.user_id=?1 AND mn.kind IN (0,4,5)) "
        "                                OR mn.kind IN (1,2,3))) ) ) ), "
        /* A DM has no name; the client titles it by its peer, so send that too —
         * otherwise a cache-less client shows "direct message" until it opens one. */
        "  COALESCE((SELECT m2.user_id FROM channel_members m2 "
        "              WHERE m2.channel_id=c.id AND m2.user_id<>?1 LIMIT 1), ?1), "
        "  c.topic, c.archived_at_ms, c.created_at_ms, "
        /* The newest top-level message, for the list preview. Tombstones are
         * skipped: "(deleted)" is not a useful thing to show as the latest
         * activity, and the row below it usually is. An action's preview is its
         * action text, flagged, so the client reads "<author> <text>" (REQ-058). */
        "  (SELECT oc_excerpt(substr(CASE WHEN (SELECT e2e FROM channels WHERE id=x.channel_id)=1 THEN '' ELSE COALESCE(x.body,'') END,1+COALESCE((SELECT ac.text_start FROM actions ac WHERE ac.message_id=x.id),0)),?2) FROM messages x "
        "     WHERE x.channel_id=c.id AND (x.parent_id IS NULL OR x.also_channel=1) AND x.deleted_at_ms IS NULL "
        "     ORDER BY x.id DESC LIMIT 1), "
        "  COALESCE((SELECT x.author_id FROM messages x "
        "     WHERE x.channel_id=c.id AND (x.parent_id IS NULL OR x.also_channel=1) AND x.deleted_at_ms IS NULL "
        "     ORDER BY x.id DESC LIMIT 1),0), "
        "  COALESCE((SELECT EXISTS(SELECT 1 FROM actions ac WHERE ac.message_id=x.id) FROM messages x "
        "     WHERE x.channel_id=c.id AND (x.parent_id IS NULL OR x.also_channel=1) AND x.deleted_at_ms IS NULL "
        "     ORDER BY x.id DESC LIMIT 1),0), "
        "  c.e2e, "
        /* When I last opened it, or joined it when never; and whether I am in
         * it myself rather than only through a group. */
        "  COALESCE((SELECT CASE WHEN m.last_visit_ms > 0 THEN m.last_visit_ms ELSE m.joined_at_ms END "
        "             FROM channel_members m WHERE m.channel_id=c.id AND m.user_id=?1),0), "
        "  COALESCE((SELECT m.direct FROM channel_members m WHERE m.channel_id=c.id AND m.user_id=?1),0), c.post_policy, COALESCE((SELECT m3.closed FROM channel_members m3 WHERE m3.channel_id=c.id AND m3.user_id=?1), 0), c.call_policy , "
        "  COALESCE((SELECT dc.message_id FROM delivery_cursors dc "
        "             WHERE dc.user_id=?1 AND dc.channel_id=c.id),0), "
        "  (SELECT COUNT(*) FROM channel_members mc WHERE mc.channel_id=c.id), c.hidden_tabs "
        /* A call's chat is the call's, reached from the call, and in no list
         * of conversations (CALLS.md §1). */
        "FROM channels c WHERE c.call_id IS NULL AND ( "
        "  (c.kind='channel' AND (c.is_public=1 OR EXISTS(SELECT 1 FROM channel_members m WHERE m.channel_id=c.id AND m.user_id=?1))) "
        "  OR (c.kind IN ('dm','search') AND EXISTS(SELECT 1 FROM channel_members m WHERE m.channel_id=c.id AND m.user_id=?1)) ) "
        /* An archived channel is hidden from the default list unless you are a
         * member of it (REQ-035) — hidden, not deleted: a member keeps the way
         * back in, and its history stays searchable for everyone who could read
         * it before. Of the whole list: AND binds tighter than OR, and inside
         * the parentheses above it held for DMs alone, so an archived public
         * channel stayed in everyone's list. */
        "  AND (c.archived_at_ms IS NULL "
        "       OR EXISTS(SELECT 1 FROM channel_members m WHERE m.channel_id=c.id AND m.user_id=?1)) "
        "ORDER BY c.id;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    /* ?2 is the preview length. An unbound parameter is NULL, and
     * substr(x, 1, NULL) is NULL — so forgetting this bind does not fail, it
     * silently returns an empty preview for every channel. */
    sqlite3_bind_int(st, 2, (int)OCW_MAX_PREVIEW);

    size_t cap = 8, n = 0;
    ocd_channel_row *arr = malloc(cap * sizeof *arr);
    while (arr && sqlite3_step(st) == SQLITE_ROW) {
        if (n == cap) { cap *= 2; ocd_channel_row *g = realloc(arr, cap * sizeof *arr); if (!g) break; arr = g; }
        const unsigned char *nm = sqlite3_column_text(st, 1);
        const unsigned char *kn = sqlite3_column_text(st, 4);
        arr[n].channel_id = (uint64_t)sqlite3_column_int64(st, 0);
        arr[n].name       = strdup(nm ? (const char *)nm : "");
        arr[n].is_public  = (uint8_t)(sqlite3_column_int(st, 2) != 0);
        arr[n].joined     = (uint8_t)(sqlite3_column_int(st, 3) != 0);
        arr[n].kind       = ocd_dbw_kind_code((const char *)kn);
        arr[n].last_message_at = (uint64_t)sqlite3_column_int64(st, 5);
        arr[n].unread          = (uint32_t)sqlite3_column_int64(st, 6);
        arr[n].peer_id         = (uint64_t)sqlite3_column_int64(st, 7);
        const unsigned char *tp = sqlite3_column_text(st, 8);
        arr[n].topic           = (tp && tp[0]) ? strdup((const char *)tp) : NULL;
        arr[n].archived        = (uint8_t)(sqlite3_column_type(st, 9) != SQLITE_NULL);
        arr[n].created_at      = (uint64_t)sqlite3_column_int64(st, 10);
        const unsigned char *pv = sqlite3_column_text(st, 11);
        arr[n].preview         = (pv && pv[0]) ? strdup((const char *)pv) : NULL;
        arr[n].preview_author  = (uint64_t)sqlite3_column_int64(st, 12);
        arr[n].preview_action  = (uint8_t)(sqlite3_column_int(st, 13) != 0);
        arr[n].e2e             = (uint8_t)(sqlite3_column_int(st, 14) != 0);
        arr[n].last_visit      = (uint64_t)sqlite3_column_int64(st, 15);
        arr[n].may_leave       = (uint8_t)(sqlite3_column_int(st, 16) != 0);
        arr[n].post_policy     = (uint8_t)sqlite3_column_int(st, 17);
        arr[n].closed          = (uint8_t)(sqlite3_column_int(st, 18) != 0);
        arr[n].call_policy     = (uint8_t)sqlite3_column_int(st, 19);
        arr[n].read_upto       = (uint64_t)sqlite3_column_int64(st, 20);
        arr[n].member_count    = (uint32_t)sqlite3_column_int64(st, 21);
        arr[n].hidden_tabs     = (uint8_t)sqlite3_column_int(st, 22);
        /* An encrypted DM's latest body is ciphertext: no preview of it. */
        if (arr[n].e2e) { free(arr[n].preview); arr[n].preview = NULL; arr[n].preview_action = 0; }
        arr[n].n_peers         = 0;
        n++;
    }
    sqlite3_finalize(st);

    /* Group DMs (REQ-056): one pass over the participants of the DMs just listed.
     * A correlated subquery per row would have to return N values, which SQL cannot
     * do in one column — so this is a second, small query rather than a clever one. */
    for (size_t i = 0; i < n; i++) {
        if (arr[i].kind != OCW_CHANNEL_KIND_DM) continue;
        sqlite3_stmt *ps = NULL;
        sqlite3_prepare_v2(db,
            "SELECT user_id FROM channel_members WHERE channel_id=? "
            "ORDER BY joined_at_ms, user_id LIMIT 9;", -1, &ps, NULL);
        sqlite3_bind_int64(ps, 1, (sqlite3_int64)arr[i].channel_id);
        uint64_t tmp[9]; int tn = 0;
        while (sqlite3_step(ps) == SQLITE_ROW && tn < 9)
            tmp[tn++] = (uint64_t)sqlite3_column_int64(ps, 0);
        sqlite3_finalize(ps);
        if (tn > 2) {
            for (int k = 0; k < tn; k++) arr[i].peers[k] = tmp[k];
            arr[i].n_peers = (uint16_t)tn;
        }
    }

    /* Each channel's groups (REQ-309), so a client knows at sign-in which of
     * its channels it is in through a group. */
    for (size_t i = 0; i < n; i++)
        if (arr[i].kind == OCW_CHANNEL_KIND)
            arr[i].n_groups = ocd_dbw_channel_group_ids(db, arr[i].channel_id, arr[i].groups, OCW_MAX_CHANNEL_GROUPS);

    r->chlist = arr;
    r->n_chlist = n;
    ocd_dbw_dmconv_pending(db, j->user_id, r);   /* proposals waiting in their DMs, said after the list */
    ocd_dbw_search_list(db, j->user_id, r);   /* each search channel's query, told beside the list */
    return r;
}

/* Join a channel: public channels are self-joinable; a private channel requires
 * an existing membership (obtained via INVITE), else FORBIDDEN. */
ocd_dbres *ocd_dbw_process_join_channel(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;

    uint8_t is_public = 0;
    if (!ocd_dbw_named_channel_exists(db, j->channel_id, &is_public)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r;
    }
    /* A private channel one is not in is no channel at all to them: "forbidden"
     * told a stranger it existed. */
    if (!is_public && !ocd_dbw_is_member(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r;
    }
    /* A visitor reaches only its own conversation (SCHEMA.md §3bj). */
    if (ocd_dbw_user_is_visitor(db, j->user_id)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    ocd_dbw_add_membership(db, j->channel_id, j->user_id);
    r->type = OCD_RES_CHANNEL_INFO;
    ocd_dbw_load_channel_info(db, j->channel_id, j->user_id, r);
    members_told(db, j->channel_id, r);
    return r;
}

/* Leave a channel: drop the caller's own membership (idempotent). */
ocd_dbres *ocd_dbw_process_leave_channel(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;

    if (ocd_dbw_leave_group_dm(db, j, r)) return r;         /* a group message (REQ-056) */
    /* A search channel is left as any channel is (SEARCH-CHANNELS.md). */
    if (!ocd_dbw_named_channel_exists(db, j->channel_id, NULL) &&
        !(ocd_dbw_search_channel(db, j->channel_id, NULL, 0, NULL, NULL) && ocd_dbw_is_member(db, j->channel_id, j->user_id))) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r;
    }
    /* In only through a group, a leave would change nothing: the group keeps
     * them in. Refused, so the client can say why and offer a mute (REQ-309).
     * Added directly as well, the leave clears the direct half, and the group
     * keeps them in. */
    if (member_only_via_group(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_MEMBER_VIA_GROUP; return r;
    }
    ocd_dbw_membership_sync(db, j->channel_id, j->user_id, 0);

    r->type = OCD_RES_CHANNEL_INFO;
    ocd_dbw_load_channel_info(db, j->channel_id, j->user_id, r);   /* ch_joined now 0 */
    members_told(db, j->channel_id, r);
    return r;
}

/* Remove another user from a channel (REQ-033): any existing member may. */
ocd_dbres *ocd_dbw_process_remove_channel(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;

    if (!ocd_dbw_named_channel_exists(db, j->channel_id, NULL)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r;
    }
    if (!ocd_dbw_is_member(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    /* In only through a group, they cannot be removed alone: the group would
     * keep them in (REQ-309). Take them out of the group, or the group off.
     * Added directly as well, the remove clears the direct half. */
    if (member_only_via_group(db, j->channel_id, j->target_user_id)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_MEMBER_VIA_GROUP; return r;
    }
    /* An agent is taken out by an owner or an admin alone (docs/details/MCP.md
     * §6), and that is an administrative act, audited as one. */
    if (ocd_dbw_user_kind_is(db, j->target_user_id, "agent")) {
        if (!ocd_dbw_actor_manages(db, j->user_id)) { r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r; }
        if (ocd_dbw_membership_sync(db, j->channel_id, j->target_user_id, 0) < 0) {
            ocd_dbw_audit_actor_in(db, OCD_AUDIT_ADMIN, "agent.channel.remove", j->user_id, j->channel_id,
                           j->target_user_id, NULL, 1, NULL);
            ocd_dbw_note_change(db, r, j->channel_id, j->target_user_id, 0);
        }
        r->type = OCD_RES_CHANNEL_INFO;
        ocd_dbw_load_channel_info(db, j->channel_id, j->user_id, r);
        ocd_dbw_fill_briefs(db, r);
        members_told(db, j->channel_id, r);
        return r;
    }
    if (ocd_dbw_membership_sync(db, j->channel_id, j->target_user_id, 0) < 0) {
        /* REQ-251's moderation family names this explicitly: removing a member
         * from a channel, alongside a moderator deleting another user's message. */
        ocd_dbw_audit_actor_in(db, OCD_AUDIT_MODERATION, "channel.member.remove", j->user_id, j->channel_id,
                       j->target_user_id, NULL, 1, NULL);
        ocd_dbw_note_change(db, r, j->channel_id, j->target_user_id, 0);   /* they are told */
    }

    r->type = OCD_RES_CHANNEL_INFO;
    ocd_dbw_load_channel_info(db, j->channel_id, j->user_id, r);
    ocd_dbw_fill_briefs(db, r);
    members_told(db, j->channel_id, r);
    return r;
}

/* Mark unread (REQ-235): set the read cursor DELIBERATELY, including
 * backwards, which the ack path must never do.
 *
 * ocd_dbw_process_client_ack upserts MAX(message_id, excluded.message_id) so a replayed ack
 * cannot rewind anyone's cursor — a correctness property, not an oversight. This op
 * exists precisely so marking unread does not require relaxing it.
 *
 * message_id 0 means "all unread": the cursor goes to 0 rather than being deleted, so
 * the row keeps existing and the unread count query has something to compare against.
 */
ocd_dbres *ocd_dbw_process_set_read_cursor(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    if (!ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_NOTIFY_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; r->user_id = j->user_id; return r;
    }
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT INTO delivery_cursors(user_id,channel_id,message_id,updated_at_ms) "
        "VALUES(?1,?2,?3,?4) ON CONFLICT(user_id,channel_id) DO UPDATE SET "
        "message_id=excluded.message_id, updated_at_ms=excluded.updated_at_ms;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)j->message_id);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { r->type = OCD_RES_NOTIFY_ERR; r->err_code = OCW_ERR_INTERNAL;
                             r->user_id = j->user_id; return r; }
    /* Told to the reader's own connections, once this commit has landed: each
     * device resets its position, and one asking for the channel list after this
     * reads the new cursor rather than racing it. */
    r->type = OCD_RES_OWN_READ_CURSOR;
    r->user_id = j->user_id;
    r->message_id = j->message_id;
    return r;
}

/* Sections a person's sidebar could have (REQ-234, ocw_sidebar_suggestions), from
 * the channels they are in: named, not archived, never a DM or a call's chat.
 * What the daemon itself says in a channel is not somebody posting. */
ocd_dbres *ocd_dbw_process_sidebar_suggestions(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_SIDEBAR_SUGGESTIONS;
    ocw_suggestion *by = calloc(OCW_MAX_SUGGESTIONS, sizeof *by);
    sqlite3_stmt *st = NULL;
    if (by && sqlite3_prepare_v2(db,
            "SELECT c.id, c.created_at_ms, "
            "  COUNT(DISTINCT CASE WHEN m.created_at_ms / 86400000 > ?2 / 86400000 - 14 THEN m.created_at_ms / 86400000 END), "
            "  COUNT(m.id), COUNT(DISTINCT m.author_id) "
            "FROM channel_members cm JOIN channels c ON c.id = cm.channel_id "
            "LEFT JOIN messages m ON m.channel_id = c.id AND m.kind = 0 AND m.deleted_at_ms IS NULL "
            "                    AND m.created_at_ms > ?2 - 30 * 86400000 "
            "WHERE cm.user_id = ?1 AND c.kind = 'channel' AND c.archived_at_ms IS NULL AND c.call_id IS NULL "
            "GROUP BY c.id ORDER BY lower(c.name), c.id;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_int64 now = (sqlite3_int64)dbw_now_ms();
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, now);
        while (sqlite3_step(st) == SQLITE_ROW) {
            int days = sqlite3_column_int(st, 2), n = sqlite3_column_int(st, 3), people = sqlite3_column_int(st, 4);
            int k = days >= 8 ? (int)OCW_SUGGEST_OFTEN
                  : n >= 5 && people <= 3 ? (int)OCW_SUGGEST_ANNOUNCEMENTS
                  : n == 0 && sqlite3_column_int64(st, 1) <= now - 30ll * 86400000 ? (int)OCW_SUGGEST_QUIET : -1;
            if (k >= 0 && by[k].n < OCW_MAX_SUGGEST_CHANNELS) by[k].ids[by[k].n++] = (uint64_t)sqlite3_column_int64(st, 0);
        }
    }
    sqlite3_finalize(st);
    for (unsigned k = 0; by && k < OCW_MAX_SUGGESTIONS; k++) {
        if (by[k].n < 2) continue;
        by[k].kind = (uint8_t)k;
        r->suggest.items[r->suggest.n++] = by[k];
    }
    free(by);
    return r;
}

/* ---- A channel's bookmarks ---------------------------------------------
 *
 * Its standing links, in order under its header: a titled http or https
 * address, or an OpenChime permalink (a message or a file is bookmarked by its
 * permalink). Any member reads them; its managers, admins and owners change
 * them, and nobody does while it is archived. A DM has none. Every change is
 * answered with the whole list, to every connected member. */

/* An address a bookmark may hold: the whole of it one link MARKDOWN.md §4 makes. */
static int bm_address_ok(const char *a) {
    size_t n = strlen(a);
    if (n == 0 || n > OCW_MAX_BOOKMARK_ADDRESS) return 0;
    return oct_url_len(a, n, 0) == n || oct_url_permalink_len(a, n, 0) == n;
}

static void bm_load(sqlite3 *db, uint64_t cid, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    r->bm_rows = calloc(OCW_MAX_BOOKMARKS, sizeof *r->bm_rows);
    r->n_bm = 0;
    if (!r->bm_rows) return;
    if (sqlite3_prepare_v2(db, "SELECT id, title, address, as_tab FROM channel_bookmarks WHERE channel_id=?1 "
                               "ORDER BY position, id LIMIT ?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
        sqlite3_bind_int(st, 2, (int)OCW_MAX_BOOKMARKS);
        while (sqlite3_step(st) == SQLITE_ROW && r->n_bm < OCW_MAX_BOOKMARKS) {
            struct ocd_bookmark_row *b = &r->bm_rows[r->n_bm];
            b->id = (uint64_t)sqlite3_column_int64(st, 0);
            b->title = strdup((const char *)sqlite3_column_text(st, 1));
            b->address = strdup((const char *)sqlite3_column_text(st, 2));
            b->as_tab = (uint8_t)(sqlite3_column_int(st, 3) != 0);
            if (!b->title || !b->address) { free(b->title); free(b->address); break; }
            r->n_bm++;
        }
    }
    sqlite3_finalize(st);
}

/* The channel's bookmark ids, in order: `ids` holds OCW_MAX_BOOKMARKS. */
static size_t bm_ids(sqlite3 *db, uint64_t cid, uint64_t *ids) {
    sqlite3_stmt *st = NULL;
    size_t n = 0;
    if (sqlite3_prepare_v2(db, "SELECT id FROM channel_bookmarks WHERE channel_id=?1 ORDER BY position, id;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
        while (sqlite3_step(st) == SQLITE_ROW && n < OCW_MAX_BOOKMARKS) ids[n++] = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return n;
}

/* How many of the channel's bookmarks are tabs, `but` not counted. */
static int bm_tabs(sqlite3 *db, uint64_t cid, uint64_t but) {
    sqlite3_stmt *st = NULL;
    int n = 0;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM channel_bookmarks WHERE channel_id=?1 AND as_tab=1 AND id<>?2;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)but);
        if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    return n;
}

/* Positions 0..n-1 in the order of `ids`: no gaps, after a removal or a move. */
static void bm_renumber(sqlite3 *db, const uint64_t *ids, size_t n) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE channel_bookmarks SET position=?1 WHERE id=?2;", -1, &st, NULL) != SQLITE_OK) return;
    for (size_t i = 0; i < n; i++) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)i);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)ids[i]);
        sqlite3_step(st);
        sqlite3_reset(st);
    }
    sqlite3_finalize(st);
}

ocd_dbres *ocd_dbw_process_bookmarks(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    r->type = OCD_RES_BOOKMARK_ERR;
    if (!ocd_dbw_channel_exists(db, j->channel_id, NULL)) { r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r; }
    if (!ocd_dbw_named_channel_exists(db, j->channel_id, NULL)) { r->err_code = OCW_ERR_INVALID_CHANNEL; return r; }   /* a DM */
    if (!ocd_dbw_is_member(db, j->channel_id, j->user_id)) { r->err_code = OCW_ERR_NOT_A_MEMBER; return r; }
    if (j->type == OCD_JOB_LIST_BOOKMARKS) {
        bm_load(db, j->channel_id, r);
        r->type = OCD_RES_BOOKMARKS;
        return r;
    }
    uint8_t role = OCW_ROLE_MEMBER;
    ocd_dbw_user_role(db, j->user_id, &role);
    if (!ocd_role_can_moderate(role) && !is_channel_manager(db, j->channel_id, j->user_id)) {
        r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    if (ocd_dbw_channel_is_archived(db, j->channel_id)) { r->err_code = OCW_ERR_CHANNEL_ARCHIVED; return r; }
    uint64_t ids[OCW_MAX_BOOKMARKS];
    size_t n = bm_ids(db, j->channel_id, ids), at = n;
    for (size_t i = 0; i < n; i++) if (ids[i] == j->bm_id) at = i;
    sqlite3_stmt *st = NULL;
    if (j->type == OCD_JOB_SET_BOOKMARK) {
        const char *t = j->bm_title ? j->bm_title : "", *a = j->bm_address ? j->bm_address : "";
        size_t tl = strlen(t);
        if (tl == 0 || tl > OCW_MAX_BOOKMARK_TITLE || !bm_address_ok(a) ||
            (j->bm_id == 0 && n >= OCW_MAX_BOOKMARKS) || (j->bm_id != 0 && at == n)) {
            r->err_code = OCW_ERR_INVALID_BOOKMARK; return r;
        }
        if (j->bm_as_tab && (!oct_url_is_message_link(a) ||   /* a web address is a bookmark, never a tab */
                             bm_tabs(db, j->channel_id, j->bm_id) >= (int)OCW_MAX_TAB_BOOKMARKS)) {
            r->err_code = OCW_ERR_INVALID_BOOKMARK; return r;
        }
        if (j->bm_id == 0) {
            sqlite3_prepare_v2(db, "INSERT INTO channel_bookmarks(channel_id, title, address, position, created_by, created_at_ms, as_tab) "
                                   "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7);", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
            sqlite3_bind_text (st, 2, t, -1, SQLITE_STATIC);
            sqlite3_bind_text (st, 3, a, -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)n);
            sqlite3_bind_int64(st, 5, (sqlite3_int64)j->user_id);
            sqlite3_bind_int64(st, 6, (sqlite3_int64)dbw_now_ms());
            sqlite3_bind_int  (st, 7, j->bm_as_tab ? 1 : 0);
        } else {
            sqlite3_prepare_v2(db, "UPDATE channel_bookmarks SET title=?1, address=?2, as_tab=?5 WHERE id=?3 AND channel_id=?4;",
                               -1, &st, NULL);
            sqlite3_bind_text (st, 1, t, -1, SQLITE_STATIC);
            sqlite3_bind_text (st, 2, a, -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)j->bm_id);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)j->channel_id);
            sqlite3_bind_int  (st, 5, j->bm_as_tab ? 1 : 0);
        }
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) { r->err_code = OCW_ERR_INTERNAL; return r; }
    } else {
        if (at == n) { r->err_code = OCW_ERR_INVALID_BOOKMARK; return r; }
        uint64_t moved = ids[at];
        memmove(&ids[at], &ids[at + 1], (n - at - 1) * sizeof ids[0]);
        n--;
        if (j->type == OCD_JOB_REMOVE_BOOKMARK) {
            sqlite3_prepare_v2(db, "DELETE FROM channel_bookmarks WHERE id=?1;", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)moved);
            sqlite3_step(st);
            sqlite3_finalize(st);
        } else {
            size_t to = j->bm_position > n ? n : j->bm_position;
            memmove(&ids[to + 1], &ids[to], (n - to) * sizeof ids[0]);
            ids[to] = moved;
            n++;
        }
        bm_renumber(db, ids, n);
    }
    bm_load(db, j->channel_id, r);
    r->type = OCD_RES_BOOKMARKS;
    r->ch_fanout = 1;
    ocd_dbw_load_members(db, j->channel_id, r);
    return r;
}

/* May `user_id` post in `channel_id`? Everyone may, unless its policy keeps
 * posting to its managers, admins and owners. A channel that does not exist,
 * or a DM, has no policy here: other checks speak for those. */
int ocd_dbw_may_post(sqlite3 *db, uint64_t channel_id, uint64_t user_id) {
    sqlite3_stmt *st = NULL;
    int policy = 0;
    if (sqlite3_prepare_v2(db, "SELECT post_policy FROM channels WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
        if (sqlite3_step(st) == SQLITE_ROW) policy = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    if (policy != (int)OCW_POST_MANAGERS) return 1;
    uint8_t role = OCW_ROLE_MEMBER;
    ocd_dbw_user_role(db, user_id, &role);
    return ocd_role_can_moderate(role) || is_channel_manager(db, channel_id, user_id);
}

/* May `user_id` start a call from `channel_id` (REQ-301)? Everyone may, unless
 * its policy keeps that to its managers, admins and owners, or to nobody. A
 * channel that does not exist, or a DM, has no policy: other checks speak for
 * those. */
int ocd_dbw_may_call(sqlite3 *db, uint64_t channel_id, uint64_t user_id) {
    sqlite3_stmt *st = NULL;
    int policy = 0;
    if (sqlite3_prepare_v2(db, "SELECT call_policy FROM channels WHERE id=?1 AND kind<>'dm';", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
        if (sqlite3_step(st) == SQLITE_ROW) policy = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    if (policy == (int)OCW_CALLS_NOBODY) return 0;
    if (policy != (int)OCW_CALLS_MANAGERS) return 1;
    uint8_t role = OCW_ROLE_MEMBER;
    ocd_dbw_user_role(db, user_id, &role);
    return ocd_role_can_moderate(role) || is_channel_manager(db, channel_id, user_id);
}

int ocd_dbw_may_manage_channel(sqlite3 *db, uint64_t channel_id, uint64_t user_id) {
    uint8_t role = OCW_ROLE_MEMBER;
    ocd_dbw_user_role(db, user_id, &role);
    return ocd_role_can_moderate(role) || is_channel_manager(db, channel_id, user_id);
}
