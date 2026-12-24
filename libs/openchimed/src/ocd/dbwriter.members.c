/* The database writer (dbwriter.h): the workspace's members -- invites, roles,
 * enabling and removing people, and user groups (REQ-307-309, ARCH-114). */

#include "ocd/emailmsg.h"
#include "ocd/dbwriter.priv.h"

const char *ocd_dbw_u8_to_role(uint8_t r) {
    if (r == OCW_ROLE_OWNER) return "owner";
    if (r == OCW_ROLE_ADMIN) return "admin";
    return "member";
}

/* Owners who can still sign in. A removed owner keeps the role on its row, and a
 * workspace whose only owners are removed has nobody to run it. */
int ocd_dbw_count_active_owners(sqlite3 *db) {
    sqlite3_stmt *st = NULL;
    int n = 0;
    sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM users WHERE role='owner' AND disabled=0;",
                       -1, &st, NULL);
    if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    return n;
}

/* Bring a removed member back (REQ-033): who may do it is who may remove them.
 * Nothing removal dropped comes back -- channels, groups, drafts -- but the
 * workspace's default channel at the next sign-in; a local account, whose
 * password went too, comes back with a reset link to set one. */
ocd_dbres *ocd_dbw_process_enable_user(ocd_dbwriter *w, const ocd_job *j) {
    sqlite3 *db = w->db;
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    uint8_t actor_role = OCW_ROLE_MEMBER, target_role = OCW_ROLE_MEMBER;
    if (!ocd_dbw_user_role(db, j->user_id, &actor_role) || !ocd_dbw_user_role(db, j->target_user_id, &target_role) ||
        !ocd_role_can_manage_members(actor_role) ||
        (target_role != OCW_ROLE_MEMBER && actor_role != OCW_ROLE_OWNER) || !ocd_dbw_user_disabled(db, j->target_user_id)) {
        r->type = OCD_RES_USER_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    /* Back is a seat taken, as a new member's is (AUTH.md §2). */
    if (ocd_dbw_user_slots_full(db, "", 0, w->max_users)) { r->type = OCD_RES_USER_ERR; r->err_code = OCW_ERR_USER_LIMIT; return r; }
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "UPDATE users SET disabled=0 WHERE id=? AND disabled=1;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->target_user_id);
    int ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
    sqlite3_finalize(st);
    if (!ok) { r->type = OCD_RES_USER_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "user.enable", j->user_id, j->target_user_id, NULL, 1, NULL);
    /* A local account's way back in: the link a reset makes. */
    ocd_job rj = *j;
    rj.scope = 0;
    ocd_dbres *link = ocd_dbw_process_reset_credential(db, &rj);
    if (link && link->type == OCD_RES_CREDENTIAL_RESET) { r->body = link->body; r->body_len = link->body_len; link->body = NULL; }
    ocd_dbres_free(link);
    r->type = OCD_RES_USER_UPDATED;
    r->user_id = j->target_user_id;
    r->role = target_role;
    r->disabled = 0;
    return r;
}

/* Change a user's tenant role (ARCH-60, §6). Enforces the role policy
 * (roles.c) and the ≥1-owner invariant (REQ-030): the last owner cannot be
 * demoted. The actor is j->user_id (the authenticated caller). */
ocd_dbres *ocd_dbw_process_set_role(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;

    uint8_t actor_role = OCW_ROLE_MEMBER, target_cur = OCW_ROLE_MEMBER;
    if (!ocd_dbw_user_role(db, j->user_id, &actor_role) ||
        !ocd_dbw_user_role(db, j->target_user_id, &target_cur)) {
        /* Unknown actor or target: don't disclose which — just forbid. */
        r->type = OCD_RES_SETROLE_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    uint8_t next = j->role;
    if (!ocd_role_can_set_role(actor_role, target_cur, next)) {
        /* A denied privileged action is exactly what an audit log is for. */
        ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "role.change.denied", j->user_id,
                    j->target_user_id, NULL, 0, "insufficient privilege");
        r->type = OCD_RES_SETROLE_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    /* ≥1-owner invariant: refuse demoting the tenant's last owner. */
    if (target_cur == OCW_ROLE_OWNER && next != OCW_ROLE_OWNER && ocd_dbw_count_active_owners(db) <= 1) {
        r->type = OCD_RES_SETROLE_ERR; r->err_code = OCW_ERR_LAST_OWNER; return r;
    }

    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "UPDATE users SET role=? WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, ocd_dbw_u8_to_role(next), -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->target_user_id);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        r->type = OCD_RES_SETROLE_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
    }
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "role.change", j->user_id,
                j->target_user_id, ocd_dbw_u8_to_role(next), 1, NULL);
    if (next != target_cur && j->target_user_id != j->user_id) {
        char *who = ocd_dbw_audit_name_of(db, j->user_id);
        ocd_dbw_notice_person(db, j->target_user_id, "@%s made you %s.", who ? who : "someone",
                      next == OCW_ROLE_OWNER ? "an owner" : next == OCW_ROLE_ADMIN ? "an admin" : "a member");
        free(who);
    }
    r->type = OCD_RES_SETROLE_OK;
    r->user_id = j->target_user_id;
    r->role = next;
    return r;
}

/* Enumerate every tenant user. Available to any authenticated user (a client
 * needs the roster to address messages and pick op targets). */
ocd_dbres *ocd_dbw_process_list_users(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_USER_LIST;
    ocd_dbw_user_rows(db, 0, r);
    /* When each was last around: an administrative fact, so to an owner or an
     * admin, whose answer this is alone. */
    uint8_t role = OCW_ROLE_MEMBER;
    if (ocd_dbw_user_role(db, j->user_id, &role) && role >= OCW_ROLE_ADMIN && r->n_ulist) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, "SELECT user_id, MAX(COALESCE(last_seen_ms, 0)) FROM sessions GROUP BY user_id;",
                               -1, &st, NULL) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                uint64_t uid = (uint64_t)sqlite3_column_int64(st, 0), seen = (uint64_t)sqlite3_column_int64(st, 1);
                for (size_t i = 0; i < r->n_ulist; i++) if (r->ulist[i].user_id == uid) { r->ulist[i].last_seen = seen; break; }
            }
        }
        sqlite3_finalize(st);
    }
    return r;
}

/* Mint an invite for `role`: random token to the caller, only its SHA-256 +
 * expiry stored. `created_by` is the issuing user (0 -> NULL, e.g. a first-run
 * setup token with no issuer). Returns 0 and fills token/expiry, or -1.
 *
 * `hash_out` (may be NULL) receives the SHA-256 the row is keyed by. `uses` is
 * how many may redeem it (REQ-026): 1, N, or 0 for no limit until it expires. */
static int mint_invite_for(sqlite3 *db, uint64_t created_by, uint8_t role, const char *email,
                           uint16_t uses, uint8_t token[OCW_INVITE_TOKEN_LEN], uint64_t *expiry_out,
                           uint8_t hash_out[OCD_SHA256_LEN]) {
    uint8_t hash[OCD_SHA256_LEN];
    if (ocd_rand_bytes(token, OCW_INVITE_TOKEN_LEN) != 0 ||
        ocd_sha256(token, OCW_INVITE_TOKEN_LEN, hash) != 0) return -1;
    if (hash_out) memcpy(hash_out, hash, sizeof hash);
    uint64_t expiry = dbw_now_ms() + INVITE_TTL_MS;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT INTO invites(token_hash,created_by,role,expires_at_ms,email,uses,created_at_ms) "
        "VALUES(?,?,?,?,lower(?),?,?);",
        -1, &st, NULL);
    sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_STATIC);
    if (created_by) sqlite3_bind_int64(st, 2, (sqlite3_int64)created_by);
    else            sqlite3_bind_null(st, 2);
    sqlite3_bind_text(st, 3, ocd_dbw_u8_to_role(role), -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)expiry);
    if (email && email[0]) sqlite3_bind_text(st, 5, email, -1, SQLITE_STATIC);
    else                   sqlite3_bind_null(st, 5);
    sqlite3_bind_int(st, 6, uses);
    sqlite3_bind_int64(st, 7, (sqlite3_int64)dbw_now_ms());
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) return -1;
    if (expiry_out) *expiry_out = expiry;
    return 0;
}

static int mint_invite(sqlite3 *db, uint64_t created_by, uint8_t role,
                       uint8_t token[OCW_INVITE_TOKEN_LEN], uint64_t *expiry_out) {
    return mint_invite_for(db, created_by, role, NULL, 1, token, expiry_out, NULL);
}

/* The id an invitation is reported to central under (ARCH-85's invitation
 * mail): 16 bytes of SHA-256 over a label and the row's key, as lowercase hex.
 * Derived rather than stored, so every retry of one report names the same
 * invitation and the table needs no column for it. The key is the hash of a
 * token nobody holds -- an address-bound invite hands out no token -- and the
 * label keeps the id from being that hash. */
static void invite_report_id(const uint8_t hash[OCD_SHA256_LEN], char out[33]) {
    static const char LABEL[] = "openchime-invite-id-v1|";
    uint8_t buf[sizeof LABEL - 1 + OCD_SHA256_LEN], id[OCD_SHA256_LEN];
    memcpy(buf, LABEL, sizeof LABEL - 1);
    memcpy(buf + sizeof LABEL - 1, hash, OCD_SHA256_LEN);
    if (ocd_sha256(buf, sizeof buf, id) != 0) { out[0] = '\0'; return; }
    static const char HEX[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) { out[2 * i] = HEX[id[i] >> 4]; out[2 * i + 1] = HEX[id[i] & 15]; }
    out[32] = '\0';
}

/* Whether a user already holds `email`, compared case-blind. */
static int user_with_email(sqlite3 *db, const char *email) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE lower(email)=lower(?) LIMIT 1;", -1, &st, NULL) != SQLITE_OK)
        return 0;
    sqlite3_bind_text(st, 1, email, -1, SQLITE_STATIC);
    int found = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return found;
}

/* Mint an invite token for a new local account (REQ-033). Owner/admin only; only
 * an owner may invite at an elevated (admin/owner) role. Only the token's SHA-256
 * is stored; the raw token is returned once for the actor to share. */
ocd_dbres *ocd_dbw_process_invite_user(ocd_dbwriter *w, const ocd_job *j) {
    sqlite3 *db = w->db;
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    /* An invitation central queued for this workspace (central_invites.h): no
     * inviting user, a member, one use, bound to its address. Its outcome goes
     * back to central under central's id; a refusal says why. */
    int central = j->central_id[0] != '\0';
    if (central) memcpy(r->central_id, j->central_id, sizeof r->central_id);

    uint8_t actor_role = OCW_ROLE_MEMBER;
    if (!central && (!ocd_dbw_user_role(db, j->user_id, &actor_role) || !ocd_role_can_manage_members(actor_role))) {
        r->type = OCD_RES_INVITE_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    uint8_t want = central || j->role > OCW_ROLE_OWNER ? OCW_ROLE_MEMBER : j->role;
    if (want != OCW_ROLE_MEMBER && actor_role != OCW_ROLE_OWNER) {
        r->type = OCD_RES_INVITE_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    /* An invite names an address or mints a bearer token, never both: bound to an
     * address it is spent by that address's verified sign-in (AUTH.md §8.4), and
     * the token that comes back is zeros — there is nothing to hand anybody. */
    const char *email = (j->email && j->email[0]) ? j->email : NULL;
    if ((central && !email) || (email && !ocw_email_plausible(email))) {
        r->type = OCD_RES_INVITE_ERR; r->err_code = OCW_ERR_FORBIDDEN;
        r->central_why = "not an email address"; return r;
    }
    /* How many may redeem it (REQ-026): 1 is an invitation to one person; N, or
     * 0 for no limit, is a link to pass around. One address spends its invite
     * once, whatever was asked. A link passed around makes members only:
     * nobody mints admins by forwarding a message. */
    uint16_t uses = email ? 1 : j->uses;
    if (uses != 1 && want != OCW_ROLE_MEMBER) {
        r->type = OCD_RES_INVITE_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    /* Only a provider's verified sign-in spends an address-bound invite: the
     * relay's, or a direct connection's, which goes through the same admission
     * and spends it the same way. Where neither is on, nothing could ever redeem
     * it, and minting it anyway would hand the inviter a row that sits there
     * until it expires. */
    if (email && !(w->auth_methods & OCW_AUTH_OIDC) && w->n_direct_iss == 0) {
        r->type = OCD_RES_INVITE_ERR; r->err_code = OCW_ERR_INVITE_UNREDEEMABLE;
        r->central_why = "this workspace signs nobody in by email address"; return r;
    }
    /* Central's invitation to somebody already here has nothing to do. */
    if (central && user_with_email(db, email)) {
        r->type = OCD_RES_INVITE_ERR; r->err_code = OCW_ERR_FORBIDDEN;
        r->central_why = "already a member"; return r;
    }
    uint8_t token[OCW_INVITE_TOKEN_LEN], hash[OCD_SHA256_LEN]; uint64_t expiry = 0;
    if (mint_invite_for(db, j->user_id, want, email, uses, token, &expiry, hash) != 0) {
        r->type = OCD_RES_INVITE_ERR; r->err_code = OCW_ERR_INTERNAL;
        r->central_why = "could not be made"; return r;
    }
    if (email) {
        memset(token, 0, sizeof token);
        /* What the invitation mail report needs (ARCH-85): the address as it was
         * stored, and an id that stays the same for this invite. */
        invite_report_id(hash, r->invite_id);
        r->invite_email = strdup(email);
        for (char *p = r->invite_email; p && *p; p++)
            if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
        /* Its mail, owed with it (EMAIL.md §5). */
        if (ocd_config_get()->invite_mail && !j->mail_withheld && r->invite_email) {
            char f[48];
            snprintf(f, sizeof f, "\"expiresAt\":%llu", (unsigned long long)(expiry / 1000u));
            if (ocd_dbw_email_queue(db, OCD_EMAIL_INVITE, r->invite_id, 0, r->invite_email, f) == 0) r->email_owed = 1;
        }
    }
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "user.invite", j->user_id, 0,
                ocd_dbw_u8_to_role(j->role), 1, email);
    r->type = OCD_RES_INVITE_OK;
    memcpy(r->session_token, token, OCW_INVITE_TOKEN_LEN);  /* carries the invite token */
    r->session_expiry = expiry;
    r->role = want;
    r->invite_uses = uses;
    return r;
}

/* Unredeemed setup tokens are spent: a newer one replaces them, and an owner who
 * can sign in ends them all. */
void ocd_dbw_spend_setup_tokens(sqlite3 *db) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        /* A setup token has no inviter and no address; an invitation central
         * queued has no inviter either, but is bound to one, and stands. */
        "UPDATE invites SET consumed_at_ms=? WHERE created_by IS NULL AND email IS NULL AND consumed_at_ms IS NULL;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
    sqlite3_step(st);
    sqlite3_finalize(st);
}

/* First-run bootstrap (REQ-024): if the tenant has no owner who can sign in, mint
 * a one-time owner invite so the operator can create one by redeeming it (no
 * pre-existing admin needed, air-gapped-safe). Only the newest works: each boot
 * prints one, and a log keeps every one it printed. Returns INVITE_OK with the
 * token, or INVITE_ERR/err_code 0 when an owner exists (nothing to do). */
ocd_dbres *ocd_dbw_process_setup_invite(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    if (ocd_dbw_count_active_owners(db) > 0) { r->type = OCD_RES_INVITE_ERR; r->err_code = 0; return r; }
    ocd_dbw_spend_setup_tokens(db);
    uint8_t token[OCW_INVITE_TOKEN_LEN]; uint64_t expiry = 0;
    if (mint_invite(db, 0, OCW_ROLE_OWNER, token, &expiry) != 0) {
        r->type = OCD_RES_INVITE_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
    }
    r->type = OCD_RES_INVITE_OK;
    memcpy(r->session_token, token, OCW_INVITE_TOKEN_LEN);
    r->session_expiry = expiry;
    r->role = OCW_ROLE_OWNER;
    return r;
}

/* An account deactivated (REQ-033): nothing is deleted. The person is marked
 * disabled and signed out everywhere; out of every group and every channel but
 * their DMs; their password, webhooks, devices, drafts and scheduled messages
 * gone. A removal and a person's own deactivation are this one act, told apart
 * in the audit log by `action`, done by `actor`. */
void ocd_dbw_deactivate_user(sqlite3 *db, uint64_t uid, uint64_t actor, const char *action) {
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "UPDATE users SET disabled=1 WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid); sqlite3_step(st); sqlite3_finalize(st);
    sqlite3_prepare_v2(db, "DELETE FROM sessions WHERE user_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid); sqlite3_step(st); sqlite3_finalize(st);
    /* Out of every group first, so the rule leaves them in no channel; then out
     * of every channel but the DMs and group DMs, which keep them as a member so
     * the conversation stays whole for everyone else in it. */
    sqlite3_prepare_v2(db, "DELETE FROM user_group_members WHERE user_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid); sqlite3_step(st); sqlite3_finalize(st);
    {
        size_t nch = 0;
        uint64_t *chans = ocd_dbw_ids_of(db,
            "SELECT cm.channel_id FROM channel_members cm JOIN channels c ON c.id = cm.channel_id "
            " WHERE cm.user_id=?1 AND c.kind <> 'dm';",
            uid, &nch);
        for (size_t c = 0; c < nch; c++) ocd_dbw_membership_sync(db, chans[c], uid, 0);
        free(chans);
    }
    sqlite3_prepare_v2(db, "DELETE FROM local_credentials WHERE user_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid); sqlite3_step(st); sqlite3_finalize(st);
    /* What acts for them when they are not there stops too: their webhooks post
     * in their name, and their devices would keep being woken for the workspace. */
    sqlite3_prepare_v2(db, "UPDATE webhooks SET disabled=1 WHERE creator_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid); sqlite3_step(st); sqlite3_finalize(st);
    sqlite3_prepare_v2(db, "DELETE FROM device_tokens WHERE user_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid); sqlite3_step(st); sqlite3_finalize(st);
    /* Their drafts go with them (REQ-223, ARCH-101): unsent, so nobody else's. */
    sqlite3_prepare_v2(db, "DELETE FROM drafts WHERE user_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid); sqlite3_step(st); sqlite3_finalize(st);
    /* And anything they had scheduled (REQ-224): the account is gone, so the
     * promise cannot be kept and there is nobody left to tell. */
    sqlite3_prepare_v2(db, "DELETE FROM scheduled_messages WHERE user_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid); sqlite3_step(st); sqlite3_finalize(st);
    /* And the apps acting as them (APPS.md §4): their user tokens gone. */
    ocd_dbw_user_tokens_revoke(db, 0, uid, actor, "deactivated");
    /* And the AI clients connected as them (AUTH.md §8.13): revoked, their
     * tokens gone, so not one more request is answered as them. */
    sqlite3_prepare_v2(db, "DELETE FROM mcp_access_tokens WHERE connection_id IN"
                           " (SELECT id FROM mcp_connections WHERE user_id=?);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid); sqlite3_step(st); sqlite3_finalize(st);
    sqlite3_prepare_v2(db, "UPDATE mcp_connections SET revoked_at_ms=?2, refresh_hash=NULL"
                           " WHERE user_id=?1 AND revoked_at_ms=0;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid); sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
    sqlite3_step(st); sqlite3_finalize(st);
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);

    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, action, actor, uid, NULL, 1, NULL);
}

/* Remove a member from the tenant (REQ-033): deactivate them. What goes is the
 * account's reach -- sign-in, sessions, the local password, channel and group
 * memberships, pushes, webhooks, drafts and scheduled messages. What stays is
 * everything anyone said: every message, file, reaction and pin, and every DM
 * and group DM they were in, whole, with them still in it, so the others keep
 * the conversation and opening a DM with them again finds it. The row survives,
 * `disabled`, which clients show as deactivated. Owner/admin only; an admin
 * cannot remove an admin/owner, and the last owner cannot be removed. */
ocd_dbres *ocd_dbw_process_remove_user(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;

    uint8_t actor_role = OCW_ROLE_MEMBER, target_role = OCW_ROLE_MEMBER;
    if (!ocd_dbw_user_role(db, j->user_id, &actor_role) ||
        !ocd_dbw_user_role(db, j->target_user_id, &target_role)) {
        r->type = OCD_RES_USER_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    if (!ocd_role_can_manage_members(actor_role)) {
        r->type = OCD_RES_USER_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    if (target_role != OCW_ROLE_MEMBER && actor_role != OCW_ROLE_OWNER) {
        r->type = OCD_RES_USER_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    if (target_role == OCW_ROLE_OWNER && ocd_dbw_count_active_owners(db) <= 1) {
        r->type = OCD_RES_USER_ERR; r->err_code = OCW_ERR_LAST_OWNER; return r;
    }

    ocd_dbw_deactivate_user(db, j->target_user_id, j->user_id, "user.remove");

    r->type = OCD_RES_USER_UPDATED;
    r->user_id = j->target_user_id;
    r->role = target_role;
    r->disabled = 1;
    return r;
}

/* A channel's member roster (REQ-031).
 *
 * The membership has always been stored; what was missing was any way for a
 * client to READ it, so a frontend showed the tenant roster beside a channel
 * name and called it "members" — wrong the moment a workspace holds more people
 * than one channel does. */
ocd_dbres *ocd_dbw_process_list_members(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;

    /* You may only enumerate a channel you can read -- a public one, or one
     * you are in -- or this becomes a way to discover who is in a private
     * channel you were never invited to. */
    if (!ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    r->type = OCD_RES_MEMBER_LIST;

    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT cm.user_id, cm.joined_at_ms, u.role, "
        "       cm.direct = 0 AND EXISTS(SELECT 1 FROM channel_groups cg "
        "           JOIN user_group_members gm ON gm.group_id = cg.group_id "
        "           WHERE cg.channel_id = cm.channel_id AND gm.user_id = cm.user_id) "
        "  FROM channel_members cm "
        "  JOIN users u ON u.id = cm.user_id "
        " WHERE cm.channel_id=? AND (u.disabled=0 OR EXISTS(SELECT 1 FROM channels c "
        "       WHERE c.id = cm.channel_id AND c.kind='dm')) "
        " ORDER BY cm.joined_at_ms LIMIT ?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)OCW_MAX_MEMBER_LIST);

    ocd_chanmem_row *arr = calloc(OCW_MAX_MEMBER_LIST, sizeof *arr);
    size_t n = 0;
    while (arr && n < OCW_MAX_MEMBER_LIST && sqlite3_step(st) == SQLITE_ROW) {
        arr[n].user_id   = (uint64_t)sqlite3_column_int64(st, 0);
        arr[n].joined_at = (uint64_t)sqlite3_column_int64(st, 1);
        arr[n].role      = ocd_dbw_role_to_u8((const char *)sqlite3_column_text(st, 2));
        arr[n].only_via_group = (uint8_t)(sqlite3_column_int(st, 3) != 0);
        n++;
    }
    sqlite3_finalize(st);
    r->cmlist = arr;
    r->n_cmlist = n;
    return r;
}

/* The ids a query returns in its first column, into a heap array. */
uint64_t *ocd_dbw_ids_of(sqlite3 *db, const char *sql, uint64_t a, size_t *n_out) {
    sqlite3_stmt *st = NULL;
    *n_out = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return NULL;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)a);
    size_t cap = 16, n = 0;
    uint64_t *arr = malloc(cap * sizeof *arr);
    while (arr && sqlite3_step(st) == SQLITE_ROW) {
        if (n == cap) { cap *= 2; uint64_t *g = realloc(arr, cap * sizeof *arr); if (!g) break; arr = g; }
        arr[n++] = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    *n_out = n;
    return arr;
}

/* Fill every noted channel's brief: its CHANNEL_INFO fields, its groups and its
 * members as they now are. Called once, at the end of a change. */
void ocd_dbw_fill_briefs(sqlite3 *db, ocd_dbres *r) {
    for (size_t i = 0; i < r->n_mchan; i++) {
        ocd_chan_brief *b = &r->mchan[i];
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db, "SELECT kind, name, is_public, created_at_ms, topic, archived_at_ms, post_policy, call_policy, hidden_tabs "
                               "FROM channels WHERE id=?;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)b->channel_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char *kn = sqlite3_column_text(st, 0);
            const unsigned char *nm = sqlite3_column_text(st, 1);
            const unsigned char *tp = sqlite3_column_text(st, 4);
            b->kind = ocd_dbw_kind_code((const char *)kn);
            b->name = strdup(nm ? (const char *)nm : "");
            b->is_public = (uint8_t)(sqlite3_column_int(st, 2) != 0);
            b->created_at = (uint64_t)sqlite3_column_int64(st, 3);
            b->topic = (tp && tp[0]) ? strdup((const char *)tp) : NULL;
            b->archived = (uint8_t)(sqlite3_column_type(st, 5) != SQLITE_NULL);
            b->post_policy = (uint8_t)sqlite3_column_int(st, 6);
            b->call_policy = (uint8_t)sqlite3_column_int(st, 7);
            b->hidden_tabs = (uint8_t)sqlite3_column_int(st, 8);
        }
        sqlite3_finalize(st);
        b->n_groups = ocd_dbw_channel_group_ids(db, b->channel_id, b->groups, OCW_MAX_CHANNEL_GROUPS);
        b->members = ocd_dbw_ids_of(db, "SELECT user_id FROM channel_members WHERE channel_id=?1;",
                            b->channel_id, &b->n_members);
    }
}

/* One group, whole, into `g`. 1 found, 0 not. */
int ocd_dbw_load_group(sqlite3 *db, uint64_t group_id, ocd_group_row *g) {
    sqlite3_stmt *st = NULL;
    int found = 0;
    memset(g, 0, sizeof *g);
    sqlite3_prepare_v2(db, "SELECT handle, name, description, created_by FROM user_groups WHERE id=?;",
                       -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)group_id);
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *h = sqlite3_column_text(st, 0), *n = sqlite3_column_text(st, 1),
                            *d = sqlite3_column_text(st, 2);
        g->id = group_id;
        g->handle = strdup(h ? (const char *)h : "");
        g->name = strdup(n ? (const char *)n : "");
        g->description = strdup(d ? (const char *)d : "");
        g->created_by = (uint64_t)sqlite3_column_int64(st, 3);
        found = 1;
    }
    sqlite3_finalize(st);
    if (!found) return 0;
    size_t n = 0;
    g->members = ocd_dbw_ids_of(db, "SELECT gm.user_id FROM user_group_members gm JOIN users u ON u.id = gm.user_id "
                            "WHERE gm.group_id=?1 AND u.disabled = 0 ORDER BY gm.added_at_ms, gm.user_id;",
                        group_id, &n);
    g->n_members = (uint16_t)(n > OCW_MAX_GROUP_MEMBERS ? OCW_MAX_GROUP_MEMBERS : n);
    return 1;
}

/* A handle is what `@` names (the mention scanner's characters), 1..48 long,
 * not beginning with a digit or a dot. */
static int group_handle_valid(const char *h, size_t n) {
    if (n == 0 || n > OCW_GROUP_HANDLE_MAX) return 0;
    if ((h[0] >= '0' && h[0] <= '9') || h[0] == '.' || h[0] == '-' || h[0] == '_') return 0;
    for (size_t i = 0; i < n; i++) {
        char c = h[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-')) return 0;
    }
    return 1;
}

/* Does something else already answer to @`name`: a broadcast word, another
 * group (not `except_group`), or -- with `people` -- a person's display name?
 * Compared without case, as mentions are. */
static int name_taken(sqlite3 *db, const char *name, uint64_t except_group, int people) {
    static const char *const RESERVED[] = { "here", "channel", "everyone" };
    for (size_t i = 0; i < sizeof RESERVED / sizeof *RESERVED; i++)
        if (strcasecmp(name, RESERVED[i]) == 0) return 1;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT 1 FROM user_groups WHERE lower(handle) = lower(?1) AND id <> ?2 LIMIT 1;",
                       -1, &st, NULL);
    sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)except_group);
    int taken = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    if (taken || !people) return taken;
    sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE lower(display_name) = lower(?1) LIMIT 1;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
    taken = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return taken;
}

int ocd_dbw_group_exists(sqlite3 *db, uint64_t group_id) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT 1 FROM user_groups WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)group_id);
    int found = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return found;
}

static ocd_dbres *group_err(const ocd_job *j, uint16_t code) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_GROUP_ERR;
    r->err_code = code;
    r->group_id = j->group_id;
    return r;
}

/* The group, whole, as the one a CHANGED result carries. */
/* ---- User groups' events (APPS.md §5.1) ----------------------------------
 * Workspace-wide, as team_join is: to every app holding usergroups:read that
 * subscribed, and every webhook set up for them, whatever their channels. */

/* Group `gid` as Slack's `subteam` object, appended to `b`. */
static void owh_subteam(sqlite3 *db, owh_sb *b, uint64_t gid) {
    sqlite3_stmt *st = NULL;
    char team[80];
    ocd_dbw_team_id(db, team, sizeof team);
    if (sqlite3_prepare_v2(db, "SELECT handle, name, COALESCE(description,''), COALESCE(created_by,0), created_at_ms,"
                               " COALESCE(disabled_at_ms,0) FROM user_groups WHERE id=?1;", -1, &st, NULL) != SQLITE_OK ||
        (sqlite3_bind_int64(st, 1, (sqlite3_int64)gid), sqlite3_step(st)) != SQLITE_ROW) {
        sqlite3_finalize(st);
        b->bad = 1;
        return;
    }
    ocd_dbw_sb_fmt(b, "{\"id\":\"S%llu\",\"team_id\":", (unsigned long long)gid);
    ocd_dbw_sb_jstr(b, team);
    ocd_dbw_sb_str(b, ",\"is_usergroup\":true,\"name\":");
    ocd_dbw_sb_jstr(b, (const char *)sqlite3_column_text(st, 1));
    ocd_dbw_sb_str(b, ",\"description\":");
    ocd_dbw_sb_jstr(b, (const char *)sqlite3_column_text(st, 2));
    ocd_dbw_sb_str(b, ",\"handle\":");
    ocd_dbw_sb_jstr(b, (const char *)sqlite3_column_text(st, 0));
    long long by = (long long)sqlite3_column_int64(st, 3);
    ocd_dbw_sb_fmt(b, ",\"is_external\":false,\"date_create\":%lld,\"date_update\":%lld,\"date_delete\":%lld,"
                      "\"created_by\":\"%s%lld\"",
                   (long long)(sqlite3_column_int64(st, 4) / 1000), (long long)(dbw_now_ms() / 1000),
                   (long long)(sqlite3_column_int64(st, 5) / 1000), by ? "U" : "", by);
    sqlite3_finalize(st);
    size_t n = 0;
    uint64_t *u = ocd_dbw_ids_of(db, "SELECT user_id FROM user_group_members WHERE group_id=?1 ORDER BY user_id;", gid, &n);
    ocd_dbw_sb_str(b, ",\"users\":[");
    for (size_t i = 0; i < n; i++) ocd_dbw_sb_fmt(b, "%s\"U%llu\"", i ? "," : "", (unsigned long long)u[i]);
    ocd_dbw_sb_fmt(b, "],\"user_count\":%zu}", n);
    free(u);
}

/* Group `gid` made or changed: subteam_created or subteam_updated. */
static void owh_group(sqlite3 *db, uint64_t gid, const char *type) {
    size_t n = 0;
    uint64_t *ids = ocd_dbw_owh_wanted(db, 0, type, &n);
    if (!n) { free(ids); return; }
    char ets[32];
    ocd_dbw_owh_event_ts(ets);
    owh_sb b = { 0 };
    ocd_dbw_sb_fmt(&b, "{\"type\":\"%s\",\"subteam\":", type);
    owh_subteam(db, &b, gid);
    ocd_dbw_sb_fmt(&b, ",\"event_ts\":\"%s\"}", ets);
    if (!b.bad) ocd_dbw_owh_queue(db, ids, n, b.p);
    free(b.p);
    free(ids);
}

/* People added to and taken from group `gid`: subteam_members_changed. */
static void owh_group_members(sqlite3 *db, uint64_t gid, const uint64_t *added, size_t na, const uint64_t *removed,
                              size_t nr) {
    if (!na && !nr) return;
    size_t n = 0;
    uint64_t *ids = ocd_dbw_owh_wanted(db, 0, "subteam_members_changed", &n);
    if (!n) { free(ids); return; }
    char ets[32], team[80];
    ocd_dbw_owh_event_ts(ets);
    ocd_dbw_team_id(db, team, sizeof team);
    owh_sb b = { 0 };
    ocd_dbw_sb_fmt(&b, "{\"type\":\"subteam_members_changed\",\"subteam_id\":\"S%llu\",\"team_id\":",
                   (unsigned long long)gid);
    ocd_dbw_sb_jstr(&b, team);
    ocd_dbw_sb_fmt(&b, ",\"date_update\":%llu,\"added_users\":[", (unsigned long long)(dbw_now_ms() / 1000));
    for (size_t i = 0; i < na; i++) ocd_dbw_sb_fmt(&b, "%s\"U%llu\"", i ? "," : "", (unsigned long long)added[i]);
    ocd_dbw_sb_fmt(&b, "],\"added_users_count\":\"%zu\",\"removed_users\":[", na);
    for (size_t i = 0; i < nr; i++) ocd_dbw_sb_fmt(&b, "%s\"U%llu\"", i ? "," : "", (unsigned long long)removed[i]);
    ocd_dbw_sb_fmt(&b, "],\"removed_users_count\":\"%zu\",\"event_ts\":\"%s\"}", nr, ets);
    if (!b.bad) ocd_dbw_owh_queue(db, ids, n, b.p);
    free(b.p);
    free(ids);
}

static ocd_dbres *group_changed(sqlite3 *db, const ocd_job *j, uint64_t group_id, ocd_dbres *r) {
    if (!r && !(r = calloc(1, sizeof *r))) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_GROUP_CHANGED;
    r->groups = calloc(1, sizeof *r->groups);
    if (r->groups && ocd_dbw_load_group(db, group_id, &r->groups[0])) r->n_groups = 1;
    ocd_dbw_fill_briefs(db, r);
    return r;
}

/* Owners and admins manage every group (REQ-307); where the workspace lets
 * members make groups, a member manages the ones they made. `group_id` 0 asks
 * whether the actor may create one. */
static int may_manage_groups(sqlite3 *db, uint64_t actor, uint64_t group_id) {
    if (ocd_dbw_user_disabled(db, actor)) return 0;
    if (ocd_dbw_get_role(db, actor) >= OCW_ROLE_ADMIN) return 1;
    if (!ocd_config_get()->members_create_groups || ocd_dbw_user_not_person(db, actor)) return 0;
    if (!group_id) return 1;
    sqlite3_stmt *st = NULL;
    int mine = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM user_groups WHERE id=? AND created_by=?;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)group_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)actor);
        mine = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return mine;
}

/* At most this many groups made by one person in any 24 hours (REQ-307). */
#define GROUPS_PER_DAY 10

/* Every group, whole, ordered by handle. A read. */
ocd_dbres *ocd_dbw_process_list_groups(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_GROUP_LIST;
    size_t n = 0;
    uint64_t *ids = ocd_dbw_ids_of(db, "SELECT id FROM user_groups WHERE ?1 = ?1 AND disabled_at_ms IS NULL ORDER BY lower(handle);", 0, &n);
    if (n > OCW_MAX_GROUPS) n = OCW_MAX_GROUPS;
    r->groups = n ? calloc(n, sizeof *r->groups) : NULL;
    for (size_t i = 0; r->groups && i < n; i++)
        if (ocd_dbw_load_group(db, ids[i], &r->groups[r->n_groups])) r->n_groups++;
    free(ids);
    return r;
}

/* The text of a group, as a CREATE or UPDATE gave it: in bounds, or the error. */
static uint16_t group_text_check(sqlite3 *db, const ocd_job *j, uint64_t except_group) {
    const char *h = j->grp_handle ? j->grp_handle : "";
    const char *nm = j->grp_name ? j->grp_name : "";
    const char *d = j->grp_desc ? j->grp_desc : "";
    if (!group_handle_valid(h, strlen(h)) || strlen(nm) == 0 || strlen(nm) > OCW_GROUP_NAME_MAX ||
        strlen(d) > OCW_GROUP_DESC_MAX) return OCW_ERR_INVALID_GROUP;
    if (name_taken(db, h, except_group, 1)) return OCW_ERR_GROUP_HANDLE_TAKEN;
    return 0;
}

ocd_dbres *ocd_dbw_process_create_group(sqlite3 *db, const ocd_job *j) {
    if (!may_manage_groups(db, j->user_id, 0)) return group_err(j, OCW_ERR_FORBIDDEN);
    uint16_t bad = group_text_check(db, j, 0);
    if (bad) return group_err(j, bad);
    {
        sqlite3_stmt *st = NULL;
        int64_t made = 0;
        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM user_groups WHERE created_by=? AND created_at_ms>?;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)(dbw_now_ms() - 86400000ull));
            if (sqlite3_step(st) == SQLITE_ROW) made = sqlite3_column_int64(st, 0);
        }
        sqlite3_finalize(st);
        if (made >= GROUPS_PER_DAY) return group_err(j, OCW_ERR_SEND_RATE_LIMITED);
    }
    size_t have = 0;
    free(ocd_dbw_ids_of(db, "SELECT id FROM user_groups WHERE ?1 = ?1;", 0, &have));
    if (have >= OCW_MAX_GROUPS) return group_err(j, OCW_ERR_INVALID_GROUP);
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "INSERT INTO user_groups(handle,name,description,created_by,created_at_ms) "
                           "VALUES(?,?,?,?,?);", -1, &st, NULL);
    sqlite3_bind_text(st, 1, j->grp_handle, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, j->grp_name, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, j->grp_desc ? j->grp_desc : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)dbw_now_ms());
    int own = ocd_dbw_owh_txn_begin(db);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    uint64_t gid = rc == SQLITE_DONE ? (uint64_t)sqlite3_last_insert_rowid(db) : 0;
    if (gid) owh_group(db, gid, "subteam_created");
    ocd_dbw_owh_txn_end(db, own);
    if (rc != SQLITE_DONE) return group_err(j, OCW_ERR_GROUP_HANDLE_TAKEN);   /* the unique index */
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "group.create", j->user_id, 0, j->grp_handle, 1, NULL);
    return group_changed(db, j, gid, NULL);
}

ocd_dbres *ocd_dbw_process_update_group(sqlite3 *db, const ocd_job *j) {
    if (!may_manage_groups(db, j->user_id, j->group_id)) return group_err(j, OCW_ERR_FORBIDDEN);
    if (!ocd_dbw_group_exists(db, j->group_id)) return group_err(j, OCW_ERR_UNKNOWN_GROUP);
    uint16_t bad = group_text_check(db, j, j->group_id);
    if (bad) return group_err(j, bad);
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "UPDATE user_groups SET handle=?, name=?, description=? WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, j->grp_handle, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, j->grp_name, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, j->grp_desc ? j->grp_desc : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)j->group_id);
    int own = ocd_dbw_owh_txn_begin(db);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc == SQLITE_DONE) owh_group(db, j->group_id, "subteam_updated");
    ocd_dbw_owh_txn_end(db, own);
    if (rc != SQLITE_DONE) return group_err(j, OCW_ERR_GROUP_HANDLE_TAKEN);
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "group.update", j->user_id, 0, j->grp_handle, 1, NULL);
    return group_changed(db, j, j->group_id, NULL);
}

int ocd_dbw_group_disabled(sqlite3 *db, uint64_t group_id) {
    sqlite3_stmt *st = NULL;
    int off = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM user_groups WHERE id=? AND disabled_at_ms IS NOT NULL;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)group_id);
        off = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return off;
}

/* Disabling a group keeps its people, its channels and its handle; the clients
 * drop it from their lists, as for a group deleted, and nobody can mention it.
 * Enabled again, it is back as it was. */
ocd_dbres *ocd_dbw_process_group_disable(sqlite3 *db, const ocd_job *j, int disable) {
    if (!may_manage_groups(db, j->user_id, j->group_id)) return group_err(j, OCW_ERR_FORBIDDEN);
    if (!ocd_dbw_group_exists(db, j->group_id)) return group_err(j, OCW_ERR_UNKNOWN_GROUP);
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, disable ? "UPDATE user_groups SET disabled_at_ms=COALESCE(disabled_at_ms, ?2) WHERE id=?1;"
                                   : "UPDATE user_groups SET disabled_at_ms=NULL WHERE id=?1 AND ?2=?2;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->group_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
    int own = ocd_dbw_owh_txn_begin(db);
    sqlite3_step(st);
    sqlite3_finalize(st);
    owh_group(db, j->group_id, "subteam_updated");   /* Slack's: disabled, date_delete set */
    ocd_dbw_owh_txn_end(db, own);
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, disable ? "group.disable" : "group.enable", j->user_id, 0, NULL, 1, NULL);
    if (!disable) return group_changed(db, j, j->group_id, NULL);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_GROUP_DELETED;
    r->group_id = j->group_id;
    return r;
}

/* Deleting a group takes it out of every channel it was in, and out of the
 * membership it gave, in one transaction. Past mentions keep their people and
 * lose only the reference to a group that no longer exists. */
ocd_dbres *ocd_dbw_process_delete_group(sqlite3 *db, const ocd_job *j) {
    if (!may_manage_groups(db, j->user_id, j->group_id)) return group_err(j, OCW_ERR_FORBIDDEN);
    if (!ocd_dbw_group_exists(db, j->group_id)) return group_err(j, OCW_ERR_UNKNOWN_GROUP);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_GROUP_DELETED;
    r->group_id = j->group_id;
    size_t nch = 0, nu = 0;
    uint64_t *chans = ocd_dbw_ids_of(db, "SELECT channel_id FROM channel_groups WHERE group_id=?1;", j->group_id, &nch);
    uint64_t *users = ocd_dbw_ids_of(db, "SELECT user_id FROM user_group_members WHERE group_id=?1;", j->group_id, &nu);
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    sqlite3_stmt *st = NULL;
    static const char *const DEL[] = {
        "DELETE FROM channel_groups WHERE group_id=?;",
        "DELETE FROM user_group_members WHERE group_id=?;",
        "UPDATE mentions SET group_id = NULL WHERE group_id=?;",
        "DELETE FROM user_groups WHERE id=?;",
    };
    for (size_t k = 0; k < sizeof DEL / sizeof *DEL; k++) {
        sqlite3_prepare_v2(db, DEL[k], -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->group_id);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    for (size_t c = 0; c < nch; c++) {
        ocd_dbw_note_change(db, r, chans[c], 0, 0);
        r->mchan[r->n_mchan - 1].groups_changed = 1;
        for (size_t u = 0; u < nu; u++)
            if (ocd_dbw_membership_sync(db, chans[c], users[u], -1) < 0) ocd_dbw_note_change(db, r, chans[c], users[u], 0);
    }
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    free(chans); free(users);
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "group.delete", j->user_id, 0, NULL, 1, NULL);
    ocd_dbw_fill_briefs(db, r);
    return r;
}

/* Add or remove people. Each one added gains every channel the group is in,
 * and each one removed loses those it has only through it. */
ocd_dbres *ocd_dbw_process_group_members(sqlite3 *db, const ocd_job *j, int add) {
    if (!may_manage_groups(db, j->user_id, j->group_id)) return group_err(j, OCW_ERR_FORBIDDEN);
    if (!ocd_dbw_group_exists(db, j->group_id)) return group_err(j, OCW_ERR_UNKNOWN_GROUP);
    /* Who is taken out, then who is put in: an ADD may also name people to
     * take out (grp_rm_uids), so one change of a group's people is one
     * transaction and one subteam_members_changed, as Slack's. */
    const uint64_t *out = add ? j->grp_rm_uids : j->grp_uids, *in = add ? j->grp_uids : NULL;
    uint16_t n_out = add ? j->n_grp_rm_uids : j->n_grp_uids, n_in = add ? j->n_grp_uids : 0;
    if (n_in) {
        size_t have = 0;
        free(ocd_dbw_ids_of(db, "SELECT user_id FROM user_group_members WHERE group_id=?1;", j->group_id, &have));
        if (have + n_in > (size_t)OCW_MAX_GROUP_MEMBERS + n_out) return group_err(j, OCW_ERR_INVALID_GROUP);
    }
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    size_t nch = 0, nadded = 0, nremoved = 0;
    uint64_t *chans = ocd_dbw_ids_of(db, "SELECT channel_id FROM channel_groups WHERE group_id=?1;", j->group_id, &nch);
    uint64_t *added = calloc(n_in ? n_in : 1, sizeof *added), *removed = calloc(n_out ? n_out : 1, sizeof *removed);
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    for (int pass = 0; pass < 2; pass++) {
        int putting = pass == 1;
        const uint64_t *who_list = putting ? in : out;
        uint16_t cnt = putting ? n_in : n_out;
        for (uint16_t i = 0; i < cnt; i++) {
            uint64_t uid = who_list[i];
            sqlite3_stmt *st = NULL;
            if (putting) {
                /* A removed member, or a visitor, who would gain channels through
                 * the group (SCHEMA.md §3bj), is not added. */
                if (ocd_dbw_user_disabled(db, uid) || ocd_dbw_user_not_person(db, uid)) continue;
                uint8_t role;
                if (!ocd_dbw_user_role(db, uid, &role)) continue;          /* no such person: nothing to add */
                sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO user_group_members(group_id,user_id,added_at_ms) "
                                       "VALUES(?,?,?);", -1, &st, NULL);
                sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
            } else {
                sqlite3_prepare_v2(db, "DELETE FROM user_group_members WHERE group_id=? AND user_id=?;", -1, &st, NULL);
            }
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->group_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)uid);
            sqlite3_step(st);
            int changed = sqlite3_changes(db) > 0;
            sqlite3_finalize(st);
            if (!changed) continue;
            if (putting && added) added[nadded++] = uid;
            if (!putting && removed) removed[nremoved++] = uid;
            ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, putting ? "group.member.add" : "group.member.remove", j->user_id, uid,
                        NULL, 1, NULL);
            if (putting && uid != j->user_id) {
                char *who = ocd_dbw_audit_name_of(db, j->user_id), *handle = NULL;
                sqlite3_stmt *hq = NULL;
                sqlite3_prepare_v2(db, "SELECT handle FROM user_groups WHERE id=?1;", -1, &hq, NULL);
                sqlite3_bind_int64(hq, 1, (sqlite3_int64)j->group_id);
                if (sqlite3_step(hq) == SQLITE_ROW && sqlite3_column_text(hq, 0))
                    handle = strdup((const char *)sqlite3_column_text(hq, 0));
                sqlite3_finalize(hq);
                ocd_dbw_notice_person(db, uid, "@%s added you to the group @%s.", who ? who : "someone", handle ? handle : "group");
                free(who); free(handle);
            }
            for (size_t c = 0; c < nch; c++) {
                int d = ocd_dbw_membership_sync(db, chans[c], uid, -1);
                if (d) ocd_dbw_note_change(db, r, chans[c], uid, d > 0);
            }
        }
    }
    owh_group_members(db, j->group_id, added, nadded, removed, nremoved);
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    free(added);
    free(removed);
    free(chans);
    return group_changed(db, j, j->group_id, r);
}

/* Invite another user to a channel (REQ-033, channel-level): any existing member
 * may add anyone — the mechanism that makes a private channel reachable. The
 * result acks the actor and flags the target so the net thread can push it a
 * CHANNEL_INFO. */
ocd_dbres *ocd_dbw_process_invite_channel(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;

    /* A search channel takes members as a channel does -- but a personal one,
     * which reads its creator's own conversations, its creator alone. */
    int sc_scope = -1;
    int search = ocd_dbw_search_channel(db, j->channel_id, NULL, 0, &sc_scope, NULL) &&
                 ocd_dbw_is_member(db, j->channel_id, j->user_id);
    if (search && sc_scope == OCW_SEARCH_SCOPE_PERSONAL) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_SEARCH_PERSONAL; return r;
    }
    if (!search && !ocd_dbw_named_channel_exists(db, j->channel_id, NULL)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r;
    }
    if (!ocd_dbw_is_member(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    uint8_t trole = OCW_ROLE_MEMBER;
    if (!ocd_dbw_user_role(db, j->target_user_id, &trole) || ocd_dbw_user_disabled(db, j->target_user_id) ||
        ocd_dbw_user_is_visitor(db, j->target_user_id) || ocd_dbw_user_is_visitor(db, j->user_id)) {
        /* unknown or removed target, or a visitor on either side (SCHEMA.md
         * §3bj): no disclosure */
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    /* An agent (docs/details/MCP.md §6) is put in a channel by an owner or an
     * admin alone, who must be in it -- adding one shows the channel's history
     * to whoever holds its token -- and is never put anywhere by itself. An
     * app's bot is added by any member, as in Slack, while its app is
     * installed (APPS.md §4); a bot no app has is put nowhere. */
    int agent = ocd_dbw_user_kind_is(db, j->target_user_id, "agent");
    int bot_live = 0;
    if (ocd_dbw_user_kind_is(db, j->target_user_id, "bot")) {
        sqlite3_stmt *bs = NULL;
        if (sqlite3_prepare_v2(db, "SELECT 1 FROM app_installs WHERE bot_user_id=?1 AND uninstalled_at_ms=0;", -1, &bs, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(bs, 1, (sqlite3_int64)j->target_user_id);
            bot_live = sqlite3_step(bs) == SQLITE_ROW ? 1 : -1;
        } else bot_live = -1;
        sqlite3_finalize(bs);
    }
    if ((agent && !ocd_dbw_actor_manages(db, j->user_id)) || bot_live < 0 ||
        !ocd_dbw_user_kind_is(db, j->user_id, "human")) {
        r->type = OCD_RES_CHANNEL_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    int was_in = ocd_dbw_is_member(db, j->channel_id, j->target_user_id);
    ocd_dbw_add_membership(db, j->channel_id, j->target_user_id);
    if (agent && !was_in)
        ocd_dbw_audit_actor_in(db, OCD_AUDIT_ADMIN, "agent.channel.add", j->user_id, j->channel_id, j->target_user_id, NULL, 1, NULL);
    /* Told, always: someone put them somewhere. An agent has no notices. */
    if (!was_in && !agent && j->target_user_id != j->user_id) {
        char *who = ocd_dbw_audit_name_of(db, j->user_id), *ch = NULL;
        sqlite3_stmt *nq = NULL;
        sqlite3_prepare_v2(db, "SELECT name FROM channels WHERE id=?1;", -1, &nq, NULL);
        sqlite3_bind_int64(nq, 1, (sqlite3_int64)j->channel_id);
        if (sqlite3_step(nq) == SQLITE_ROW && sqlite3_column_text(nq, 0))
            ch = strdup((const char *)sqlite3_column_text(nq, 0));
        sqlite3_finalize(nq);
        ocd_dbw_notice_person(db, j->target_user_id, "@%s added you to #%s.", who ? who : "someone", ch ? ch : "a channel");
        free(who); free(ch);
    }

    r->type = OCD_RES_CHANNEL_INFO;
    ocd_dbw_load_channel_info(db, j->channel_id, j->user_id, r);
    r->push_user_id = j->target_user_id;
    /* Every member told too, so a member list open elsewhere takes them in. */
    r->ch_fanout = 1;
    ocd_dbw_load_members(db, j->channel_id, r);
    return r;
}

/* The caller's full notification settings (REQ-130/131). Read. */
/* ---- invite management (REQ-026) ------------------------------------
 *
 * The `invites` table has carried role, expires_at_ms and consumed_at_ms since
 * migration 0002; nothing could read them, so a minted invite was write-only —
 * no way to see what was outstanding, and no way to take one back.
 *
 * Outstanding means: not consumed and not expired. A consumed one is history (the
 * audit log has it) and an expired one is already inert, so listing either would
 * pad the view with rows nobody can act on.
 */
ocd_dbres *ocd_dbw_process_list_invites(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    uint8_t role = OCW_ROLE_MEMBER;
    ocd_dbw_user_role(db, j->user_id, &role);
    if (role < OCW_ROLE_ADMIN) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    r->type = OCD_RES_INVITE_LIST;

    /* rowid AS the id: the table is keyed by token_hash, and a hash is exactly what
     * must not travel. rowid is stable for the life of the row, which is all a
     * revoke needs. */
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT rowid, role, expires_at_ms, COALESCE(created_by,0), uses, used, COALESCE(created_at_ms,0) FROM invites "
        " WHERE consumed_at_ms IS NULL AND expires_at_ms > ?1 "
        " ORDER BY expires_at_ms ASC LIMIT ?2;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
    sqlite3_bind_int64(st, 2, (sqlite3_int64)OCW_MAX_INVITES);
    ocw_invite_entry *arr = calloc(OCW_MAX_INVITES, sizeof *arr);
    size_t n = 0;
    while (arr && n < OCW_MAX_INVITES && sqlite3_step(st) == SQLITE_ROW) {
        arr[n].invite_id  = (uint64_t)sqlite3_column_int64(st, 0);
        const unsigned char *rl = sqlite3_column_text(st, 1);
        arr[n].role = (rl && !strcmp((const char *)rl, "owner")) ? OCW_ROLE_OWNER
                    : (rl && !strcmp((const char *)rl, "admin")) ? OCW_ROLE_ADMIN
                                                                 : OCW_ROLE_MEMBER;
        arr[n].expires_at = (uint64_t)sqlite3_column_int64(st, 2);
        arr[n].created_by = (uint64_t)sqlite3_column_int64(st, 3);
        arr[n].uses       = (uint16_t)sqlite3_column_int(st, 4);
        arr[n].used       = (uint16_t)sqlite3_column_int(st, 5);
        arr[n].created_at = (uint64_t)sqlite3_column_int64(st, 6);   /* 0: made before the column */
        n++;
    }
    sqlite3_finalize(st);
    r->invites = arr; r->n_invites = n;
    return r;
}

ocd_dbres *ocd_dbw_process_revoke_invite(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    uint8_t role = OCW_ROLE_MEMBER;
    ocd_dbw_user_role(db, j->user_id, &role);
    if (role < OCW_ROLE_ADMIN) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    /* DELETE, not a consumed-stamp: a revoked invite was never redeemed, and
     * marking it consumed would claim in the audit trail that somebody used it. */
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "DELETE FROM invites WHERE rowid=? AND consumed_at_ms IS NULL;",
                       -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);   /* invite rowid */
    sqlite3_step(st);
    int gone = sqlite3_changes(db);
    sqlite3_finalize(st);
    if (!gone) { r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r; }
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "invite.revoke", j->user_id, j->message_id, NULL, 1, NULL);
    r->type = OCD_RES_INVITE_REVOKED;
    r->message_id = j->message_id;
    return r;
}
