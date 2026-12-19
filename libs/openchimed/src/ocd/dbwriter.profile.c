/* The database writer (dbwriter.h): a person's own profile and settings -- name,
 * email, status, out of office, avatar, time zone, the workspace's profile
 * fields, client settings, and leaving (REQ-020, REQ-240/241). */

#include "ocd/dbwriter.priv.h"

static ocd_dbres *profile_err(const ocd_job *j, uint16_t code);

/* A person deactivates their own account: a removal's state exactly, recorded
 * as their own act. The last active owner may not leave the workspace without
 * one (LAST_OWNER): another owner is needed first. */
ocd_dbres *ocd_dbw_process_deactivate_self(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    uint8_t role = OCW_ROLE_MEMBER;
    if (!ocd_dbw_user_role(db, j->user_id, &role) || ocd_dbw_user_disabled(db, j->user_id)) {
        r->type = OCD_RES_USER_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    if (role == OCW_ROLE_OWNER && ocd_dbw_count_active_owners(db) <= 1) {
        r->type = OCD_RES_USER_ERR; r->err_code = OCW_ERR_LAST_OWNER; return r;
    }
    ocd_dbw_deactivate_user(db, j->user_id, j->user_id, "account.deactivate_self");
    r->type = OCD_RES_USER_UPDATED;
    r->user_id = j->user_id;
    r->role = role;
    r->disabled = 1;
    return r;
}

/* Fold a message away for its reader, or open it again (PROTOCOL.md
 * SET_COLLAPSED): a message in a channel they are a member of, not a tombstone.
 * The answer is for every connection of theirs. Write. */
ocd_dbres *ocd_dbw_process_set_collapsed(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    r->message_id = j->message_id;
    r->save_op = j->save_op ? 1 : 0;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT channel_id FROM messages WHERE id=? AND deleted_at_ms IS NULL;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    uint64_t cid = (sqlite3_step(st) == SQLITE_ROW) ? (uint64_t)sqlite3_column_int64(st, 0) : 0;
    sqlite3_finalize(st);
    if (!cid) { r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r; }
    if (!ocd_dbw_is_member(db, cid, j->user_id)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    sqlite3_prepare_v2(db, r->save_op
        ? "INSERT OR IGNORE INTO collapsed_messages(user_id,message_id,created_at_ms) VALUES(?1,?2,?3);"
        : "DELETE FROM collapsed_messages WHERE user_id=?1 AND message_id=?2;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->message_id);
    if (r->save_op) sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
    sqlite3_step(st);
    sqlite3_finalize(st);
    r->type = OCD_RES_COLLAPSED;
    return r;
}

/* Load a (user, client_type) settings bucket into `r` as a CLIENT_SETTINGS
 * snapshot. Shared by set (returns a fresh snapshot to sync the user's other
 * devices of the same client_type) and list. */
static void build_client_settings(sqlite3 *db, uint64_t user_id, const char *client_type, ocd_dbres *r) {
    r->type = OCD_RES_CLIENT_SETTINGS;
    r->user_id = user_id;
    r->cs_client_type = client_type ? strdup(client_type) : strdup("");
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT key, value FROM client_settings WHERE user_id=? AND client_type=? "
        "ORDER BY key LIMIT ?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)user_id);
    sqlite3_bind_text (st, 2, client_type ? client_type : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int  (st, 3, (int)OCW_MAX_CLIENT_SETTINGS);
    size_t cap = 8;
    r->cslist = malloc(cap * sizeof *r->cslist);
    while (r->cslist && sqlite3_step(st) == SQLITE_ROW && r->n_cslist < OCW_MAX_CLIENT_SETTINGS) {
        if (r->n_cslist == cap) {
            cap *= 2;
            ocd_client_setting_row *g = realloc(r->cslist, cap * sizeof *g);
            if (!g) break;
            r->cslist = g;
        }
        const char *k = (const char *)sqlite3_column_text(st, 0);
        const char *v = (const char *)sqlite3_column_text(st, 1);
        r->cslist[r->n_cslist].key = strdup(k ? k : "");
        r->cslist[r->n_cslist].value = strdup(v ? v : "");
        r->n_cslist++;
    }
    sqlite3_finalize(st);
}

/* Upsert (or, with an empty value, delete) one synced client setting. Returns a
 * fresh bucket snapshot (net thread syncs it to the user's same-type devices).
 * Write. */
ocd_dbres *ocd_dbw_process_set_client_setting(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    const char *ct = j->cs_client_type ? j->cs_client_type : "";
    const char *key = j->cs_key ? j->cs_key : "";
    const char *val = j->cs_value ? j->cs_value : "";
    sqlite3_stmt *st = NULL;
    if (val[0] == '\0') {
        sqlite3_prepare_v2(db,
            "DELETE FROM client_settings WHERE user_id=? AND client_type=? AND key=?;",
            -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_text (st, 2, ct, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text (st, 3, key, -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_prepare_v2(db,
            "INSERT INTO client_settings(user_id, client_type, key, value, updated_ms) "
            "VALUES(?, ?, ?, ?, ?) ON CONFLICT(user_id, client_type, key) "
            "DO UPDATE SET value=excluded.value, updated_ms=excluded.updated_ms;",
            -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_text (st, 2, ct, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text (st, 3, key, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text (st, 4, val, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)dbw_now_ms());
    }
    sqlite3_step(st);
    sqlite3_finalize(st);
    build_client_settings(db, j->user_id, ct, r);
    return r;
}

/* The caller's full settings bucket for a client_type. Read. */
ocd_dbres *ocd_dbw_process_list_client_settings(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    build_client_settings(db, j->user_id, j->cs_client_type ? j->cs_client_type : "", r);
    return r;
}

/* `uid`'s user object in an event of `type` (user_change: their profile
 * changed; team_join: they joined), to every webhook that takes it, whatever
 * its channels. */
void ocd_dbw_owh_user_event(sqlite3 *db, uint64_t uid, const char *type) {
    size_t n = 0;
    uint64_t *ids = ocd_dbw_owh_wanted(db, 0, type, &n);
    if (!n) { free(ids); return; }
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT COALESCE(display_name,''), COALESCE(full_name,''), COALESCE(title,''),"
            "       COALESCE(pronouns,''), COALESCE(timezone,''), kind <> 'human'"
            "  FROM users WHERE id=?1 AND is_system=0;", -1, &st, NULL) != SQLITE_OK ||
        (sqlite3_bind_int64(st, 1, (sqlite3_int64)uid), sqlite3_step(st)) != SQLITE_ROW) {
        sqlite3_finalize(st);
        free(ids);
        return;
    }
    owh_sb b = { 0 };
    char team[80];
    ocd_dbw_team_id(db, team, sizeof team);
    ocd_dbw_sb_fmt(&b, "{\"type\":\"%s\",\"user\":{\"id\":\"U%llu\",\"team_id\":", type, (unsigned long long)uid);
    ocd_dbw_sb_jstr(&b, team);
    ocd_dbw_sb_str(&b, ",\"deleted\":false,\"name\":");
    ocd_dbw_sb_jstr(&b, (const char *)sqlite3_column_text(st, 0));
    ocd_dbw_sb_str(&b, ",\"real_name\":");
    ocd_dbw_sb_jstr(&b, (const char *)sqlite3_column_text(st, 1));
    ocd_dbw_sb_str(&b, ",\"tz\":");
    ocd_dbw_sb_jstr(&b, (const char *)sqlite3_column_text(st, 4));
    ocd_dbw_sb_fmt(&b, ",\"is_bot\":%s,\"profile\":{\"display_name\":", sqlite3_column_int(st, 5) ? "true" : "false");
    ocd_dbw_sb_jstr(&b, (const char *)sqlite3_column_text(st, 0));
    ocd_dbw_sb_str(&b, ",\"real_name\":");
    ocd_dbw_sb_jstr(&b, (const char *)sqlite3_column_text(st, 1));
    ocd_dbw_sb_str(&b, ",\"title\":");
    ocd_dbw_sb_jstr(&b, (const char *)sqlite3_column_text(st, 2));
    ocd_dbw_sb_str(&b, ",\"pronouns\":");
    ocd_dbw_sb_jstr(&b, (const char *)sqlite3_column_text(st, 3));
    char ets[32];
    ocd_dbw_owh_event_ts(ets);
    ocd_dbw_sb_fmt(&b, "}},\"event_ts\":\"%s\"}", ets);
    sqlite3_finalize(st);
    if (!b.bad) ocd_dbw_owh_queue(db, ids, n, b.p);
    free(b.p);
    free(ids);
}

static void fill_profile_fields(sqlite3 *db, ocd_dbres *r) {
    r->type = OCD_RES_PROFILE_FIELDS;
    ocd_dbw_load_profile_fields(db, r);
}

/* `uid`'s values for the workspace's profile fields, in the fields' order. */
static void load_profile_values(sqlite3 *db, uint64_t uid, ocd_dbres *r) {
    r->pfv = calloc(OCW_MAX_PROFILE_FIELDS, sizeof *r->pfv);
    if (!r->pfv) return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT v.field_id, v.value FROM profile_field_values v "
            "  JOIN profile_fields f ON f.id = v.field_id "
            " WHERE v.user_id = ?1 ORDER BY f.position, f.id LIMIT ?2;", -1, &st, NULL) != SQLITE_OK) return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    sqlite3_bind_int(st, 2, (int)OCW_MAX_PROFILE_FIELDS);
    while (r->n_pfv < OCW_MAX_PROFILE_FIELDS && sqlite3_step(st) == SQLITE_ROW) {
        struct ocd_pfv_row *v = &r->pfv[r->n_pfv++];
        v->field_id = (uint64_t)sqlite3_column_int64(st, 0);
        const unsigned char *t = sqlite3_column_text(st, 1);
        snprintf(v->value, sizeof v->value, "%s", t ? (const char *)t : "");
    }
    sqlite3_finalize(st);
}

/* Fill a PROFILE_INFO result for `uid`. Expired status reads as absent: the row is
 * left alone (a lazy sweep beats a timer thread) and every reader applies the same
 * rule, so nobody sees a stale status even before it is cleaned up. */
static void build_profile(sqlite3 *db, uint64_t uid, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    r->type = OCD_RES_PROFILE_INFO;
    r->user_id = uid;
    sqlite3_prepare_v2(db,
        "SELECT COALESCE(display_name,''), COALESCE(email,''), COALESCE(status_emoji,''), "
        "       COALESCE(status_text,''), status_expires_ms, COALESCE(title,''), "
        "       COALESCE(timezone,''), COALESCE(avatar_attachment_id,0), role, "
        "       COALESCE(full_name,''), COALESCE(pronouns,''), COALESCE(phone,''), "
        "       COALESCE(voice_id,''), ooo_start_ms, ooo_end_ms, ooo_message, "
        "       COALESCE(pronunciation,'') "
        "  FROM users WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *dn = sqlite3_column_text(st, 0);
        const unsigned char *em = sqlite3_column_text(st, 1);
        const unsigned char *se = sqlite3_column_text(st, 2);
        const unsigned char *sx = sqlite3_column_text(st, 3);
        uint64_t exp = (uint64_t)sqlite3_column_int64(st, 4);
        const unsigned char *ti = sqlite3_column_text(st, 5);
        const unsigned char *tz = sqlite3_column_text(st, 6);
        int expired = (exp != 0 && exp <= dbw_now_ms());
        r->author_name = strdup(dn ? (const char *)dn : "");
        /* r->body is the generic byte payload (uint8_t*), reused here for the email.
         * Cast once and measure the source, rather than strlen on a uint8_t*. */
        const char *emv = em ? (const char *)em : "";
        r->body        = (uint8_t *)strdup(emv);
        r->body_len    = strlen(emv);
        r->st_emoji    = strdup(expired ? "" : (se ? (const char *)se : ""));
        r->st_text     = strdup(expired ? "" : (sx ? (const char *)sx : ""));
        r->st_expires  = expired ? 0 : exp;
        r->pf_title    = strdup(ti ? (const char *)ti : "");
        r->pf_tz       = strdup(tz ? (const char *)tz : "");
        r->pf_avatar   = (uint64_t)sqlite3_column_int64(st, 7);
        const unsigned char *rl = sqlite3_column_text(st, 8);
        r->role = (rl && !strcmp((const char *)rl, "owner")) ? OCW_ROLE_OWNER
                : (rl && !strcmp((const char *)rl, "admin")) ? OCW_ROLE_ADMIN
                                                             : OCW_ROLE_MEMBER;
        const unsigned char *fn = sqlite3_column_text(st, 9);
        const unsigned char *pr = sqlite3_column_text(st, 10);
        const unsigned char *ph = sqlite3_column_text(st, 11);
        r->pf_full_name = strdup(fn ? (const char *)fn : "");
        r->pf_pronouns  = strdup(pr ? (const char *)pr : "");
        r->pf_phone     = strdup(ph ? (const char *)ph : "");
        const unsigned char *vc = sqlite3_column_text(st, 12);
        r->pf_voice_id  = strdup(vc ? (const char *)vc : "");
        r->pf_ooo_start = (uint64_t)sqlite3_column_int64(st, 13);
        r->pf_ooo_end   = (uint64_t)sqlite3_column_int64(st, 14);
        const unsigned char *om = sqlite3_column_text(st, 15);
        r->pf_ooo_message = strdup(om ? (const char *)om : "");
        const unsigned char *pn = sqlite3_column_text(st, 16);
        r->pf_pronunciation = strdup(pn ? (const char *)pn : "");
    }
    sqlite3_finalize(st);
    load_profile_values(db, uid, r);
}

/*
 * Both live on `users`. Status carries an EXPIRY that the daemon enforces, because a
 * client that is not running cannot clear its own status — "in a meeting until 3pm"
 * has to stop being true whether or not you are online.
 */
ocd_dbres *ocd_dbw_process_set_status(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    sqlite3_stmt *st = NULL;
    /* Empty text clears it, including any expiry: "no status" is one state, not two. */
    int clearing = !j->ch_name || !j->ch_name[0];
    sqlite3_prepare_v2(db,
        "UPDATE users SET status_emoji=?1, status_text=?2, status_expires_ms=?3 WHERE id=?4;",
        -1, &st, NULL);
    /* The LENGTH, not -1: ocd_job_set_body copies exactly `len` bytes and does NOT
     * NUL-terminate, so binding with -1 read past the end until it happened to find a
     * zero — a real overread that stored a 4-byte emoji as 6 bytes of which 2 were
     * whatever followed in the heap. Every bind of j->body must pass j->body_len. */
    sqlite3_bind_text (st, 1, clearing ? "" : (j->body ? (const char *)j->body : ""),
                       clearing ? 0 : (int)j->body_len, SQLITE_TRANSIENT);
    sqlite3_bind_text (st, 2, clearing ? "" : j->ch_name, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)(clearing ? 0 : j->message_id));  /* expires_at */
    sqlite3_bind_int64(st, 4, (sqlite3_int64)j->user_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "user.status", j->user_id, j->user_id, NULL, 1, NULL);
    build_profile(db, j->user_id, r);
    return r;
}

/* A local account's own address (REQ-240): one address, nothing else; stored as
 * the account's, never as a verified identity, so it admits nobody under a join
 * rule or an invitation (AUTH.md §8.4). A provider's account keeps the address
 * its provider gives, refreshed at each sign-in. Empty clears it. */
ocd_dbres *ocd_dbw_process_set_email(sqlite3 *db, const ocd_job *j) {
    const char *e = j->pf_name ? j->pf_name : "";
    size_t n = strlen(e);
    const char *at = strchr(e, '@');
    int ok = n == 0 || (n <= OCW_MAX_EMAIL && at && at != e && at[1] && !strchr(at + 1, '@') &&
                        !strpbrk(e, " \t\r\n<>\",;"));
    if (!ok) return profile_err(j, OCW_ERR_FORBIDDEN);
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "UPDATE users SET email=lower(?) WHERE id=? AND subject LIKE 'local:%';", -1, &st, NULL);
    if (n) sqlite3_bind_text(st, 1, e, (int)n, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 1);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    int changed = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
    sqlite3_finalize(st);
    if (!changed) return profile_err(j, OCW_ERR_FORBIDDEN);   /* not a local account */
    ocd_dbw_audit_actor(db, OCD_AUDIT_ACCOUNT, "account.email", j->user_id, 0, NULL, 1, NULL);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    build_profile(db, j->user_id, r);
    r->pf_fanout = 1;
    return r;
}

ocd_dbres *ocd_dbw_process_set_profile(sqlite3 *db, const ocd_job *j) {
    /* How the name is said (REQ-240): a line beside it, not an essay. */
    if (j->pf_pronunciation && strlen(j->pf_pronunciation) > OCW_MAX_PRONUNCIATION)
        return profile_err(j, OCW_ERR_BODY_TOO_LARGE);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    sqlite3_stmt *st = NULL;
    /* One statement for the whole screen: the fields are edited together and
     * committed together, so a partial write cannot leave the card showing a
     * mix of what was saved and what was not. */
    sqlite3_prepare_v2(db,
        "UPDATE users SET full_name=?1, title=?2, pronouns=?3, phone=?4, timezone=?5, "
        /* An empty voice keeps the one in place: a client that does not know
         * about read-aloud sends nothing there, and must not clear it. */
        "       voice_id=CASE WHEN ?7 = '' THEN voice_id ELSE ?7 END, "
        "       pronunciation=NULLIF(?8, '') "
        "  WHERE id=?6;", -1, &st, NULL);
    sqlite3_bind_text (st, 1, j->pf_full_name ? j->pf_full_name : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text (st, 2, j->pf_title     ? j->pf_title     : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text (st, 3, j->pf_pronouns  ? j->pf_pronouns  : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text (st, 4, j->pf_phone     ? j->pf_phone     : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text (st, 5, j->pf_timezone  ? j->pf_timezone  : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)j->user_id);
    sqlite3_bind_text (st, 7, j->pf_voice_id  ? j->pf_voice_id  : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text (st, 8, j->pf_pronunciation ? j->pf_pronunciation : "", -1, SQLITE_TRANSIENT);
    int own = ocd_dbw_owh_txn_begin(db);
    sqlite3_step(st);
    sqlite3_finalize(st);
    ocd_dbw_owh_user_event(db, j->user_id, "user_change");
    ocd_dbw_owh_txn_end(db, own);
    build_profile(db, j->user_id, r);
    r->pf_fanout = 1;
    return r;
}

/* The avatar. An attachment id, validated here rather than trusted: it must
 * exist, be finalized, be an image, and be one THIS user uploaded. Without the last
 * check any member could point their avatar at somebody else's private-channel
 * attachment and have the daemon serve it to the whole workspace — the relaxation in
 * attachment_read_access() below makes an avatar readable by everyone, so the id has
 * to be one the user was entitled to in the first place. */
ocd_dbres *ocd_dbw_process_set_avatar(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    uint64_t aid = j->message_id;          /* 0 clears */
    if (aid) {
        sqlite3_stmt *ck = NULL;
        int ok = 0;
        sqlite3_prepare_v2(db,
            "SELECT 1 FROM attachments WHERE id=?1 AND uploader_id=?2 "
            "  AND size > 0 AND mime LIKE 'image/%' "
            /* Finished (its bytes arrived: sha256 is set when they do, as
             * link_attachments requires) and not reclaimed: an image that is
             * there. */
            "  AND sha256 IS NOT NULL AND reclaimed_at_ms = 0;", -1, &ck, NULL);
        sqlite3_bind_int64(ck, 1, (sqlite3_int64)aid);
        sqlite3_bind_int64(ck, 2, (sqlite3_int64)j->user_id);
        ok = (sqlite3_step(ck) == SQLITE_ROW);
        sqlite3_finalize(ck);
        if (!ok) {
            r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_UNKNOWN_ATTACHMENT;
            r->user_id = j->user_id;
            return r;
        }
    }
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "UPDATE users SET avatar_attachment_id=?1 WHERE id=?2;", -1, &st, NULL);
    if (aid) sqlite3_bind_int64(st, 1, (sqlite3_int64)aid);
    else     sqlite3_bind_null (st, 1);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
    build_profile(db, j->user_id, r);
    return r;
}

/* Out of office (REQ-122). Stored as given; an end of 0 or already past clears
 * all three. The answer is the person's whole profile to their connections,
 * and their roster row to everyone, whose marks and composer notices follow. */
ocd_dbres *ocd_dbw_process_set_out_of_office(sqlite3 *db, const ocd_job *j) {
    const char *msg = j->pf_name ? j->pf_name : "";
    size_t n = strlen(msg);
    uint64_t now = dbw_now_ms();
    int clear = j->ooo_end == 0 || j->ooo_end <= now;
    if (!clear && (j->ooo_end <= j->ooo_start || n > OCW_OOO_MESSAGE_MAX))
        return profile_err(j, OCW_ERR_INVALID_OUT_OF_OFFICE);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE users SET ooo_start_ms=?1, ooo_end_ms=?2, ooo_message=?3 WHERE id=?4;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, clear ? 0 : (sqlite3_int64)j->ooo_start);
        sqlite3_bind_int64(st, 2, clear ? 0 : (sqlite3_int64)j->ooo_end);
        sqlite3_bind_text (st, 3, clear ? "" : msg, clear ? 0 : (int)n, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)j->user_id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    build_profile(db, j->user_id, r);
    r->pf_fanout = 1;
    ocd_dbw_user_rows(db, j->user_id, r);
    r->joined = r->n_ulist != 0;   /* the row, to everyone signed in */
    return r;
}

ocd_dbres *ocd_dbw_process_get_profile(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    /* Any tenant member may read any member's profile, the phone number in it:
     * the roster is visible to everyone already (REQ-030), and Edit profile
     * says who sees the number. It is not on the roster, so it goes only to
     * someone who opens the card. */
    build_profile(db, j->message_id ? j->message_id : j->user_id, r);
    return r;
}

/*
 * Defined by an owner or admin, at most OCW_MAX_PROFILE_FIELDS, each text or a
 * link; each person fills their own. A value is never more than 200 bytes, and a
 * link's starts https:// so a card never offers a script or a local file. */

static int pf_text_ok(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) if ((unsigned char)s[i] < 0x20 || s[i] == 0x7f) return 0;
    return 1;
}

static const char *pf_kind_name(uint8_t k) {
    return k == OCW_PROFILE_FIELD_LINK ? "link" : k == OCW_PROFILE_FIELD_DATE ? "date"
         : k == OCW_PROFILE_FIELD_PERSON ? "person" : "text";
}

/* A date field's value: YYYY-MM-DD, a day the calendar has. */
static int pf_date_ok(const char *v, size_t n) {
    if (n != 10 || v[4] != '-' || v[7] != '-') return 0;
    for (int i = 0; i < 10; i++) if (i != 4 && i != 7 && (v[i] < '0' || v[i] > '9')) return 0;
    int y = (v[0]-'0')*1000 + (v[1]-'0')*100 + (v[2]-'0')*10 + (v[3]-'0');
    int m = (v[5]-'0')*10 + (v[6]-'0'), d = (v[8]-'0')*10 + (v[9]-'0');
    static const int days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (y < 1 || m < 1 || m > 12 || d < 1) return 0;
    int leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return d <= days[m - 1] + (m == 2 && leap);
}

/* A person field's value: the decimal id of someone in the workspace -- a
 * person, not the workspace's own sender, an agent or a visitor, and not removed. */
static int pf_person_ok(sqlite3 *db, const char *v, size_t n) {
    if (!n || n > 19) return 0;
    for (size_t i = 0; i < n; i++) if (v[i] < '0' || v[i] > '9') return 0;
    uint64_t id = strtoull(v, NULL, 10);
    return id && !ocd_dbw_user_disabled(db, id) && !ocd_dbw_user_not_person(db, id) && !ocd_dbw_user_is_visitor(db, id) &&
           ocd_dbw_user_kind_is(db, id, "human");
}

ocd_dbres *ocd_dbw_process_set_profile_field(sqlite3 *db, const ocd_job *j) {
    uint8_t role = OCW_ROLE_MEMBER;
    if (!ocd_dbw_user_role(db, j->user_id, &role) || !ocd_role_can_manage_members(role))
        return profile_err(j, OCW_ERR_FORBIDDEN);
    uint64_t id = j->message_id;
    const char *label = j->pf_name ? j->pf_name : "";
    size_t n = strlen(label);
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (j->pfd_op == OCW_PROFILE_FIELD_DELETE) {
        if (!id) return profile_err(j, OCW_ERR_INVALID_PROFILE_FIELD);
        sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
        if (sqlite3_prepare_v2(db, "DELETE FROM profile_field_values WHERE field_id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
            sqlite3_step(st);
        }
        sqlite3_finalize(st); st = NULL;
        if (sqlite3_prepare_v2(db, "DELETE FROM profile_fields WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
            ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
        }
        sqlite3_finalize(st);
        sqlite3_exec(db, ok ? "COMMIT;" : "ROLLBACK;", NULL, NULL, NULL);
        if (!ok) return profile_err(j, OCW_ERR_INVALID_PROFILE_FIELD);
        ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "profile_field.delete", j->user_id, 0, NULL, 1, NULL);
    } else {
        const char *section = j->pf_section ? j->pf_section : "";
        size_t sn = strlen(section);
        if (j->pfd_op != OCW_PROFILE_FIELD_SET || n == 0 || n > OCW_PROFILE_FIELD_LABEL_MAX ||
            !pf_text_ok(label, n) || j->pfd_kind > OCW_PROFILE_FIELD_PERSON ||
            sn > OCW_PROFILE_FIELD_SECTION_MAX || !pf_text_ok(section, sn))
            return profile_err(j, OCW_ERR_INVALID_PROFILE_FIELD);
        if (id == 0) {
            /* A new one, within the cap, last unless a place is asked for. */
            if (sqlite3_prepare_v2(db,
                    "INSERT INTO profile_fields(label, kind, position, created_at_ms, section) "
                    "SELECT ?1, ?2, CASE WHEN ?3 > 0 THEN ?3 "
                    "                    ELSE (SELECT COALESCE(MAX(position), 0) + 1 FROM profile_fields) END, ?4, ?6 "
                    " WHERE (SELECT COUNT(*) FROM profile_fields) < ?5;", -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_text (st, 1, label, (int)n, SQLITE_TRANSIENT);
                sqlite3_bind_text (st, 2, pf_kind_name(j->pfd_kind), -1, SQLITE_STATIC);
                sqlite3_bind_text (st, 6, section, (int)sn, SQLITE_TRANSIENT);
                sqlite3_bind_int  (st, 3, (int)j->pfd_position);
                sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
                sqlite3_bind_int  (st, 5, (int)OCW_MAX_PROFILE_FIELDS);
                ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
            }
        } else {
            /* A rename, and a move when a place is given. The kind stays what it
             * was made: values already given were checked against it. */
            if (sqlite3_prepare_v2(db,
                    "UPDATE profile_fields SET label=?1, section=?4, "
                    "       position=CASE WHEN ?2 > 0 THEN ?2 ELSE position END WHERE id=?3;",
                    -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_text (st, 1, label, (int)n, SQLITE_TRANSIENT);
                sqlite3_bind_text (st, 4, section, (int)sn, SQLITE_TRANSIENT);
                sqlite3_bind_int  (st, 2, (int)j->pfd_position);
                sqlite3_bind_int64(st, 3, (sqlite3_int64)id);
                ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
            }
        }
        sqlite3_finalize(st);
        if (!ok) return profile_err(j, OCW_ERR_INVALID_PROFILE_FIELD);
        ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "profile_field.set", j->user_id, 0, NULL, 1, NULL);
    }
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    fill_profile_fields(db, r);
    r->ch_fanout = 1;   /* every client's cards and editors change with it */
    return r;
}

ocd_dbres *ocd_dbw_process_set_profile_field_value(sqlite3 *db, const ocd_job *j) {
    const char *v = j->pf_name ? j->pf_name : "";
    size_t n = strlen(v);
    sqlite3_stmt *st = NULL;
    int kind = -1;
    if (sqlite3_prepare_v2(db, "SELECT CASE kind WHEN 'link' THEN 1 WHEN 'date' THEN 2 WHEN 'person' THEN 3 ELSE 0 END "
                               "FROM profile_fields WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        if (sqlite3_step(st) == SQLITE_ROW) kind = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st); st = NULL;
    if (kind < 0 || n > OCW_PROFILE_FIELD_VALUE_MAX || !pf_text_ok(v, n) ||
        (kind == 1 && n && (strncmp(v, "https://", 8) != 0 || n == 8 || strpbrk(v, " <>\"'`"))) ||
        (kind == (int)OCW_PROFILE_FIELD_DATE && n && !pf_date_ok(v, n)) ||
        (kind == (int)OCW_PROFILE_FIELD_PERSON && n && !pf_person_ok(db, v, n)))
        return profile_err(j, OCW_ERR_INVALID_PROFILE_FIELD);
    if (n == 0)
        sqlite3_prepare_v2(db, "DELETE FROM profile_field_values WHERE user_id=?1 AND field_id=?2;", -1, &st, NULL);
    else
        sqlite3_prepare_v2(db,
            "INSERT INTO profile_field_values(user_id, field_id, value) VALUES(?1, ?2, ?3) "
            "ON CONFLICT(user_id, field_id) DO UPDATE SET value=excluded.value;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->message_id);
    if (n) sqlite3_bind_text(st, 3, v, (int)n, SQLITE_TRANSIENT);
    sqlite3_step(st);
    sqlite3_finalize(st);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    build_profile(db, j->user_id, r);
    r->pf_fanout = 1;   /* every device of theirs, as SET_PROFILE */
    return r;
}

/* Refresh the stored UTC offset (ARCH-103). Fire-and-forget: it returns no
 * result, because nothing observable changed for this session — the offset only
 * matters later, to the push worker deciding whether a per-weekday quiet-hours
 * window is currently in force on the recipient's own calendar day. Clamped to
 * the range real offsets occupy, so a broken or hostile client cannot move
 * somebody's local day by an arbitrary amount.
 *
 * The offset quiet hours are evaluated against (ARCH-103), refreshed by the
 * client from the OS on every connect.
 *
 * It ANSWERS, with the schedule the offset belongs to. It used to return NULL,
 * which meant a timezone change reached the net thread through nothing — and
 * that is the common path rather than an edge case, because the refresh lands
 * AFTER the AUTH_OK that seeded the cache. A first connect from a new machine
 * would otherwise have evaluated somebody's quiet hours against a stale
 * offset, or against zero. */
ocd_dbres *ocd_dbw_process_set_tz_offset(sqlite3 *db, const ocd_job *j) {
    int off = j->tz_offset_min;
    if (off < -720) off = -720;        /* UTC-12, the westmost real offset */
    if (off >  840) off =  840;        /* UTC+14, the eastmost */
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "UPDATE users SET tz_offset_min=?1 WHERE id=?2;", -1, &st, NULL);
    sqlite3_bind_int(st, 1, off);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_step(st);
    sqlite3_finalize(st);

    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    ocd_dbw_build_schedule(db, j->user_id, r);
    return r;
}

void ocd_dbw_build_schedule(sqlite3 *db, uint64_t uid, ocd_dbres *r) {
    r->type = OCD_RES_SCHEDULE;
    r->user_id = uid;
    ocd_dbw_fill_schedule(db, uid, r);
}

/* Ok result: PROFILE_UPDATED carrying `name` (ownership taken) for user_id. */
static ocd_dbres *profile_ok(const ocd_job *j, char *name) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) { free(name); return NULL; }
    r->type = OCD_RES_PROFILE_UPDATED;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    r->profile_name = name ? name : strdup("");
    return r;
}

static ocd_dbres *profile_err(const ocd_job *j, uint16_t code) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_PROFILE_ERR;
    r->conn_id = j->conn_id;
    r->err_code = code;
    r->user_id = j->user_id;
    return r;
}

/* Rename yourself. The new name folds into every client's roster (net thread
 * fans PROFILE_UPDATED tenant-wide). Write. */
ocd_dbres *ocd_dbw_process_set_display_name(sqlite3 *db, const ocd_job *j) {
    const char *name = j->pf_name ? j->pf_name : "";
    size_t nlen = strlen(name);
    if (nlen == 0 || nlen > OCW_MAX_DISPLAY_NAME) return profile_err(j, OCW_ERR_FORBIDDEN);
    /* A group's handle is not a name a person can take: @name has to mean one
     * thing (REQ-307). */
    if (ocd_dbw_group_by_handle(db, name)) return profile_err(j, OCW_ERR_GROUP_HANDLE_TAKEN);
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "UPDATE users SET display_name=? WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_text (st, 1, name, (int)nlen, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) return profile_err(j, OCW_ERR_INTERNAL);
    return profile_ok(j, strdup(name));
}
