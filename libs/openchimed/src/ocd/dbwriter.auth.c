/* The database writer (dbwriter.h): signing in and staying signed in -- the
 * password and identity-provider checks, registration, redeeming an invite or a
 * reset, the second step, sessions and signing out (AUTH.md). */

#include "ocd/dbwriter.priv.h"

#define RESET_TTL_MS (24ull * 60 * 60 * 1000)

static ocd_dbres *web_finish(ocd_dbwriter *w, const ocd_job *j, ocd_dbres *r, uint64_t uid);
static ocd_dbres *security_begin(ocd_dbwriter *w, const ocd_job *j, ocd_dbres *r, uint64_t uid);
static ocd_dbres *process_redeem_job(ocd_dbwriter *w, const ocd_job *j);
static int store_new_password(sqlite3 *db, const ocd_job *j, uint64_t uid, uint64_t keep_session,
                              uint16_t *err);

/* The session policy (REQ-181), set before serving and read on the writer. */
uint64_t ocd_dbw_session_ttl_ms = OCD_SESSION_TTL_MS;

uint64_t ocd_dbw_session_idle_ms;   /* 0: never refused for being idle */

/* The account the job in hand created, or 0. Set by the two statements that
 * make a user row -- register_local and create_oidc_user, which every way in
 * goes through -- and read once the job is done, so whatever the job was, the
 * new member is announced to everyone connected (writer_loop). The writer's
 * own thread only. */
__thread uint64_t ocd_dbw_joined_uid;

uint8_t ocd_dbw_role_to_u8(const char *r) {
    if (r && strcmp(r, "owner") == 0) return OCW_ROLE_OWNER;
    if (r && strcmp(r, "admin") == 0) return OCW_ROLE_ADMIN;
    return OCW_ROLE_MEMBER;
}

/* Build "local:<username>" into buf; returns length, or 0 if username is empty
 * or too long to namespace safely. */
size_t ocd_dbw_local_subject(char *buf, size_t cap, const char *username, size_t ulen) {
    if (ulen == 0 || ulen + 6 > cap) return 0;
    memcpy(buf, "local:", 6);
    memcpy(buf + 6, username, ulen);
    return ulen + 6;
}

static void ensure_default_membership(sqlite3 *db, uint64_t user_id) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT OR IGNORE INTO channels(id,kind,name,is_public,created_at_ms) "
        "VALUES(?, 'channel', 'general', 1, ?);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, OCD_DEFAULT_CHANNEL);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
    sqlite3_step(st);
    sqlite3_finalize(st);

    ocd_dbw_membership_sync(db, OCD_DEFAULT_CHANNEL, user_id, 1);
}

/* True when adding a NEW user `subject` would exceed the cap (AUTH.md §2,
 * OPENCHIME_MANAGED_MAX_USERS). max_users <= 0 is unlimited; an already-existing subject is
 * never capped (idempotent bootstrap / re-login). Counts active people only — a
 * removed member (disabled=1) frees a seat, and a visitor, agent or bot never
 * takes one (SCHEMA.md §3bj). */
int ocd_dbw_user_slots_full(sqlite3 *db, const char *subject, size_t sublen, int max_users) {
    if (max_users <= 0) return 0;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE subject=?;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, subject, (int)sublen, SQLITE_TRANSIENT);
    int exists = (sqlite3_step(st) == SQLITE_ROW);
    sqlite3_finalize(st);
    if (exists) return 0;
    int count = 0;
    sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM users WHERE disabled=0 AND is_system=0 AND kind='human';", -1, &st, NULL);
    if (sqlite3_step(st) == SQLITE_ROW) count = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    return count >= max_users;
}

/* The next credential version (migration 0047): taken inside the caller's
 * transaction, so a write that rolls back gives it back. 0 on failure. */
static uint64_t next_credential_version(sqlite3 *db) {
    sqlite3_stmt *st = NULL;
    uint64_t v = 0;
    if (sqlite3_prepare_v2(db,
            "UPDATE credential_version_seq SET next = next + 1 WHERE id = 1 RETURNING next - 1;",
            -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        v = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return v;
}

/* Create a local account: `local:<username>` user + Argon2id credential (AUTH.md
 * §2). Idempotent — INSERT OR IGNORE means re-running bootstrap never clobbers
 * an existing password. Returns the user id, or 0 on error. */
static uint64_t register_local(sqlite3 *db, const char *username, size_t ulen,
                               const char *password, size_t plen,
                               uint8_t role, uint32_t mem_kib) {
    char subject[256];
    size_t sublen = ocd_dbw_local_subject(subject, sizeof subject, username, ulen);
    if (sublen == 0 || plen == 0) return 0;
    if (mem_kib == 0) mem_kib = OCD_PW_MEM_KIB;

    uint8_t salt[OCD_PW_SALT_LEN], hash[OCD_PW_HASH_LEN];
    if (ocd_rand_bytes(salt, sizeof salt) != 0) return 0;
    if (ocd_pw_derive(password, plen, salt, sizeof salt, mem_kib, hash) != 0) return 0;

    uint64_t now = dbw_now_ms();
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);

    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT OR IGNORE INTO users(subject, display_name, role, created_at_ms) "
        "VALUES(?, ?, ?, ?);", -1, &st, NULL);
    sqlite3_bind_text(st, 1, subject, (int)sublen, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, username, (int)ulen, SQLITE_TRANSIENT);   /* display name = login name */
    sqlite3_bind_text(st, 3, ocd_dbw_u8_to_role(role), -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)now);
    int made = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) > 0;
    sqlite3_finalize(st);

    uint64_t uid = 0;
    sqlite3_prepare_v2(db, "SELECT id FROM users WHERE subject=?;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, subject, (int)sublen, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW) uid = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    if (uid == 0) { sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL); return 0; }

    sqlite3_prepare_v2(db,
        "INSERT OR IGNORE INTO local_credentials(user_id,salt,kdf,hash,updated_at_ms,version) "
        "VALUES(?,?,?,?,?,?);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    sqlite3_bind_blob(st, 2, salt, sizeof salt, SQLITE_STATIC);
    char kdf[OCD_PW_KDF_MAX];
    ocd_pw_kdf_format(mem_kib, kdf);
    sqlite3_bind_text(st, 3, kdf, -1, SQLITE_TRANSIENT);
    sqlite3_bind_blob(st, 4, hash, sizeof hash, SQLITE_STATIC);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)now);
    uint64_t version = next_credential_version(db);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)version);
    if (version == 0) {   /* 0 is what rows before the version carry: never given */
        sqlite3_finalize(st);
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        return 0;
    }
    sqlite3_step(st);
    sqlite3_finalize(st);

    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    ensure_default_membership(db, uid);
    if (made) ocd_dbw_joined_uid = uid;
    return uid;
}

/* Is `version` still user `uid`'s stored credential? A password changed, or the
 * account went, between the reader's fetch and now: then it is not. Versions
 * are never given twice (migration 0047), so a match is the same credential. */
static int credential_current(sqlite3 *db, uint64_t uid, uint64_t version, uint8_t *role_out) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT u.role FROM local_credentials c JOIN users u ON u.id = c.user_id "
        "WHERE c.user_id = ? AND c.version = ?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)version);
    int same = 0;
    if (sqlite3_step(st) == SQLITE_ROW) {
        same = 1;
        if (role_out) *role_out = ocd_dbw_role_to_u8((const char *)sqlite3_column_text(st, 0));
    }
    sqlite3_finalize(st);
    return same;
}

/* A member was active today (REQ-043's usage figures): one row a member a UTC
 * day, written the first time and ignored after. */
static void mark_active_day(sqlite3 *db, uint64_t user_id) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO user_active_days(user_id, day) VALUES(?, ?);",
                           -1, &st, NULL) != SQLITE_OK) return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)(dbw_now_ms() / 86400000ull));
    sqlite3_step(st);
    sqlite3_finalize(st);
}

/* What the device calls itself, for the list of one's sessions (REQ-182). */
static void session_label(sqlite3 *db, uint64_t id, const char *label) {
    sqlite3_stmt *st = NULL;
    if (label[0] && sqlite3_prepare_v2(db, "UPDATE sessions SET device_label=?2 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        sqlite3_bind_text(st, 2, label, -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

/* Mint a session: random 32-byte token to the caller, only its SHA-256 stored
 * (AUTH.md §4). Returns 0 and fills token/expiry, or -1.
 *
 * `out_session_id` (optional) reports the row created, so a SESSION_LIST can mark
 * which entry is the connection asking (REQ-182). */
static int mint_session(sqlite3 *db, uint64_t user_id,
                        uint8_t token_out[OCW_SESSION_TOKEN_LEN], uint64_t *expiry_out,
                        uint64_t *out_session_id) {
    uint8_t token[OCW_SESSION_TOKEN_LEN], hash[OCD_SHA256_LEN];
    if (ocd_rand_bytes(token, sizeof token) != 0) return -1;
    if (ocd_sha256(token, sizeof token, hash) != 0) return -1;

    uint64_t now = dbw_now_ms(), expiry = now + __atomic_load_n(&ocd_dbw_session_ttl_ms, __ATOMIC_RELAXED);
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT INTO sessions(token_hash,user_id,created_at_ms,expires_at_ms,last_seen_ms) "
        "VALUES(?,?,?,?,?);", -1, &st, NULL);
    sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)user_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)now);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)expiry);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)now);
    int rc = sqlite3_step(st);
    if (rc == SQLITE_DONE && out_session_id)
        *out_session_id = (uint64_t)sqlite3_last_insert_rowid(db);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) return -1;
    mark_active_day(db, user_id);   /* signing in is using the workspace today */

    memcpy(token_out, token, sizeof token);
    if (expiry_out) *expiry_out = expiry;
    return 0;
}

/* Reconnect: hash the presented token, look up a live session, touch last_seen.
 * Returns user id + role + expiry, or 0 if unknown/expired (AUTH.md §4). */
static uint64_t lookup_session(sqlite3 *db, const uint8_t *token, size_t tlen,
                               uint8_t *role_out, uint64_t *expiry_out,
                               uint64_t *out_session_id) {
    if (tlen != OCW_SESSION_TOKEN_LEN) return 0;
    uint8_t hash[OCD_SHA256_LEN];
    if (ocd_sha256(token, tlen, hash) != 0) return 0;

    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT s.user_id, s.expires_at_ms, u.role, s.id, COALESCE(s.last_seen_ms, s.created_at_ms) "
        "FROM sessions s JOIN users u ON u.id = s.user_id WHERE s.token_hash = ?;", -1, &st, NULL);
    sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_STATIC);
    uint64_t uid = 0, exp = 0, seen = 0; uint8_t role = OCW_ROLE_MEMBER;
    if (sqlite3_step(st) == SQLITE_ROW) {
        uid  = (uint64_t)sqlite3_column_int64(st, 0);
        exp  = (uint64_t)sqlite3_column_int64(st, 1);
        role = ocd_dbw_role_to_u8((const char *)sqlite3_column_text(st, 2));
        seen = (uint64_t)sqlite3_column_int64(st, 4);
        /* The session's own id, so SESSION_LIST can mark which row is this device
         * (REQ-182). Reported through the out-param below rather than a global. */
        if (out_session_id) *out_session_id = (uint64_t)sqlite3_column_int64(st, 3);
    }
    sqlite3_finalize(st);
    if (uid == 0) return 0;
    if (exp != 0 && dbw_now_ms() >= exp) return 0;   /* expired */
    /* Unused for longer than the workspace allows (REQ-181): gone, as though
     * signed out. `last_seen_ms` moves while a session is in use (sessions_seen),
     * so this is idleness, not age. */
    uint64_t idle = __atomic_load_n(&ocd_dbw_session_idle_ms, __ATOMIC_RELAXED);
    if (idle && dbw_now_ms() - seen >= idle) {
        sqlite3_prepare_v2(db, "DELETE FROM sessions WHERE token_hash=?;", -1, &st, NULL);
        sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_STATIC);
        sqlite3_step(st);
        sqlite3_finalize(st);
        return 0;
    }

    sqlite3_prepare_v2(db, "UPDATE sessions SET last_seen_ms=? WHERE token_hash=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
    sqlite3_bind_blob(st, 2, hash, sizeof hash, SQLITE_STATIC);
    sqlite3_step(st);
    sqlite3_finalize(st);
    mark_active_day(db, uid);       /* and so is coming back to a session */

    if (role_out) *role_out = role;
    if (expiry_out) *expiry_out = exp;
    return uid;
}

/* An owner's or admin's sign-in carries the counts, so the client can show them
 * at once; nobody else's does.
 *
 * How many entries no owner or admin has acknowledged, and how many still hold. */
void ocd_dbw_alerts_counts(sqlite3 *db, uint32_t *unacked, uint32_t *current) {
    sqlite3_stmt *st = NULL;
    *unacked = *current = 0;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FILTER (WHERE acked_ms IS NULL),"
                               " COUNT(*) FILTER (WHERE current = 1) FROM alerts;", -1, &st, NULL) != SQLITE_OK) return;
    if (sqlite3_step(st) == SQLITE_ROW) {
        *unacked = (uint32_t)sqlite3_column_int(st, 0);
        *current = (uint32_t)sqlite3_column_int(st, 1);
    }
    sqlite3_finalize(st);
}

/* A person's summary notices not yet seen, oldest first: told again at sign-in
 * (REQ-310, SUMMARIES.md §5). */
static void notices_on_auth(sqlite3 *db, uint64_t uid, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    size_t cap = 0;
    if (sqlite3_prepare_v2(db, "SELECT id, channel_id, scope, status, start_ms, end_ms, made_at_ms "
                               "FROM summary_notices WHERE user_id=?1 AND seen_at_ms IS NULL ORDER BY id;",
                           -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); return; }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (r->n_sum_notices == cap) {
            size_t nc = cap ? cap * 2 : 8;
            struct ocd_sum_notice_row *nv = realloc(r->sum_notices, nc * sizeof *nv);
            if (!nv) break;
            r->sum_notices = nv;
            cap = nc;
        }
        struct ocd_sum_notice_row *n = &r->sum_notices[r->n_sum_notices++];
        n->id = (uint64_t)sqlite3_column_int64(st, 0);
        n->channel_id = (uint64_t)sqlite3_column_int64(st, 1);
        n->scope = (uint8_t)sqlite3_column_int(st, 2);
        n->status = (uint8_t)sqlite3_column_int(st, 3);
        n->start_ms = (uint64_t)sqlite3_column_int64(st, 4);
        n->end_ms = (uint64_t)sqlite3_column_int64(st, 5);
        n->made_at_ms = (uint64_t)sqlite3_column_int64(st, 6);
    }
    sqlite3_finalize(st);
}

static void alerts_on_auth(sqlite3 *db, ocd_dbres *r) {
    if (!ocd_role_can_manage_members(r->role)) return;
    r->alerts_admin = 1;
    ocd_dbw_alerts_counts(db, &r->alerts_unacked, &r->alerts_current);
}

static void set_role(sqlite3 *db, uint64_t uid, uint8_t role) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "UPDATE users SET role=? WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, ocd_dbw_u8_to_role(role), -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)uid);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

/* 1 if `jti` was new and is now recorded; 0 if it was seen before, or if no
 * slot is free. `exp` and `now` are seconds. */
static int seen_jti_claim(struct seen_jti_entry *t, const char *jti, uint64_t exp, uint64_t now) {
    int free_slot = -1;
    for (int i = 0; i < SEEN_JTI_CAP; i++) {
        if (t->slot[i].jti[0] == '\0' || t->slot[i].exp + 120u < now) {
            t->slot[i].jti[0] = '\0';
            if (free_slot < 0) free_slot = i;
        } else if (strcmp(t->slot[i].jti, jti) == 0) {
            return 0;
        }
    }
    if (free_slot < 0) return 0;
    snprintf(t->slot[free_slot].jti, sizeof t->slot[free_slot].jti, "%s", jti);
    t->slot[free_slot].exp = exp;
    return 1;
}

/* A person who signs in by OIDC is (upstream issuer, subject) — AUTH.md §8.4 —
 * and a token's `sub` spells the pair "<issuer>|<subject>". The issuer is a URL
 * and holds no bar, so the first bar is the seam. 0 unless both halves exist. */
static int split_identity(const char *sub, char *issuer, size_t icap,
                          const char **subject) {
    const char *bar = strchr(sub, '|');
    if (!bar || bar == sub || bar[1] == '\0') return 0;
    size_t n = (size_t)(bar - sub);
    if (n >= icap) return 0;
    memcpy(issuer, sub, n);
    issuer[n] = '\0';
    *subject = bar + 1;
    return 1;
}

/* The user this identity belongs to, or 0. */
static uint64_t identity_user(sqlite3 *db, const char *issuer, const char *subject) {
    sqlite3_stmt *st = NULL;
    uint64_t uid = 0;
    sqlite3_prepare_v2(db, "SELECT user_id FROM user_identities WHERE issuer=? AND subject=?;",
                       -1, &st, NULL);
    sqlite3_bind_text(st, 1, issuer, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, subject, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) uid = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return uid;
}

static uint64_t user_by_subject(sqlite3 *db, const char *subject) {
    sqlite3_stmt *st = NULL;
    uint64_t uid = 0;
    sqlite3_prepare_v2(db, "SELECT id FROM users WHERE subject=? AND is_system=0;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, subject, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) uid = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return uid;
}

/* The one active user a verified address is (AUTH.md §8.4): someone with an
 * identity whose provider verified that same address, compared without case. 0 if
 * nobody -- or if the address is more than one person's, since it cannot then
 * say which -- and never a disabled or removed user: a new way of signing in does
 * not revive an account. */
static uint64_t user_by_verified_email(sqlite3 *db, const char *email) {
    sqlite3_stmt *st = NULL;
    uint64_t found = 0;
    int n = 0;
    sqlite3_prepare_v2(db,
        "SELECT DISTINCT i.user_id FROM user_identities i JOIN users u ON u.id = i.user_id "
        "WHERE i.email_verified = 1 AND lower(i.email) = lower(?1) AND u.disabled = 0;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, email, -1, SQLITE_STATIC);
    while (sqlite3_step(st) == SQLITE_ROW && n < 2) { found = (uint64_t)sqlite3_column_int64(st, 0); n++; }
    sqlite3_finalize(st);
    return n == 1 ? found : 0;
}

/* Record what the provider said this time. The identity row is the only thing a
 * later sign-in touches: the display name and address on `users` are the
 * person's own once they exist. Creates the row when `uid` has none yet. */
static void identity_touch(sqlite3 *db, uint64_t uid, const char *issuer, const char *subject,
                           const ocd_jwt_claims *c) {
    uint64_t now = dbw_now_ms();
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT INTO user_identities(user_id, issuer, subject, idp, tenant, email, "
        " email_verified, first_seen_ms, last_login_ms) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?8) "
        "ON CONFLICT(issuer, subject) DO UPDATE SET idp=excluded.idp, tenant=excluded.tenant, "
        " email=excluded.email, email_verified=excluded.email_verified, "
        " last_login_ms=excluded.last_login_ms;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    sqlite3_bind_text(st, 2, issuer, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, subject, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 4, c->idp, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 5, c->tenant, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 6, c->email, -1, SQLITE_STATIC);
    sqlite3_bind_int(st, 7, c->email_verified ? 1 : 0);
    sqlite3_bind_int64(st, 8, (sqlite3_int64)now);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

/* Just-in-time provision a person's first OIDC sign-in: the name and address
 * come from the token this once. `legacy` keeps `users.subject` unique and
 * readable for what still keys on it. Returns the user id, or 0. */
static uint64_t create_oidc_user(sqlite3 *db, const char *legacy,
                                 const char *email, const char *name) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT INTO users(subject, email, display_name, created_at_ms) VALUES(?,?,?,?);",
        -1, &st, NULL);
    sqlite3_bind_text(st, 1, legacy, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, email, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, name, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
    int ok = (sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
    if (!ok) return 0;
    uint64_t uid = (uint64_t)sqlite3_last_insert_rowid(db);
    ocd_dbw_joined_uid = uid;
    return uid;
}

/* The account a workspace import made for a person nobody had here (wsimport.h), and which
 * nobody has signed in to: whoever is let in at its address, verified, is that person. It is
 * theirs from now on, with what it said and where it was, under `legacy`. 0 for none. */
static uint64_t claim_imported(sqlite3 *db, const char *email, const char *legacy) {
    sqlite3_stmt *st = NULL;
    uint64_t uid = 0;
    sqlite3_prepare_v2(db,
        "UPDATE users SET subject=?2, disabled=0 WHERE id=(SELECT u.id FROM users u WHERE lower(u.email)=lower(?1) AND u.subject LIKE 'imported:%' "
        "AND u.kind='human' AND NOT EXISTS (SELECT 1 FROM user_identities i WHERE i.user_id=u.id) ORDER BY u.id LIMIT 1) RETURNING id;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, email, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, legacy, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) uid = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    if (!uid) return 0;
    ocd_dbw_joined_uid = uid;
    ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "auth.import_bound", uid, uid, NULL, 1, NULL);
    return uid;
}

ocd_dbres *ocd_dbw_process_register(ocd_dbwriter *w, const ocd_job *j) {
    sqlite3 *db = w->db;
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    /* Registered-user cap (AUTH.md §2): refuse a new account at the workspace limit. */
    if (w->max_users > 0) {
        char subject[256];
        const char *uname = j->username ? j->username : "";
        size_t sublen = ocd_dbw_local_subject(subject, sizeof subject, uname, strlen(uname));
        if (sublen > 0 && ocd_dbw_user_slots_full(db, subject, sublen, w->max_users)) {
            r->type = OCD_RES_REGISTER_ERR; r->err_code = OCW_ERR_USER_LIMIT; return r;
        }
    }
    uint64_t uid = register_local(db,
        j->username ? j->username : "", j->username ? strlen(j->username) : 0,
        j->password ? j->password : "", j->password ? strlen(j->password) : 0,
        j->role, j->mem_kib ? j->mem_kib : w->pw_mem);
    if (uid == 0) { r->type = OCD_RES_REGISTER_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }
    r->type = OCD_RES_REGISTER_OK;
    r->user_id = uid;
    r->role = j->role;
    return r;
}

/* An unconsumed, unexpired invite bound to `email` (AUTH.md §8.4). 1 and the
 * role it grants, or 0. The newest wins when an address was invited twice. */
static int invite_for_email(sqlite3 *db, const char *email, uint8_t *role) {
    sqlite3_stmt *st = NULL;
    int found = 0;
    sqlite3_prepare_v2(db,
        "SELECT role FROM invites WHERE email = lower(?1) AND consumed_at_ms IS NULL "
        "AND expires_at_ms > ?2 ORDER BY expires_at_ms DESC LIMIT 1;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, email, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
    if (sqlite3_step(st) == SQLITE_ROW) {
        *role = ocd_dbw_role_to_u8((const char *)sqlite3_column_text(st, 0));
        found = 1;
    }
    sqlite3_finalize(st);
    return found;
}

/* `uid` joined by `by`'s invitation: kept, so the inviter is told (writer_job). */
static void mark_invited(sqlite3 *db, uint64_t uid, uint64_t by) {
    if (!uid || !by || by == UINT64_MAX) return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE users SET invited_by=?2 WHERE id=?1 AND invited_by IS NULL;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)by);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

/* Every open invite for the address is spent at once: the person has joined,
 * by the invitation of whoever made the newest of them, if anyone did. */
static void consume_email_invite(sqlite3 *db, const char *email, uint64_t uid) {
    sqlite3_stmt *st = NULL;
    uint64_t by = 0;
    if (sqlite3_prepare_v2(db, "SELECT COALESCE(created_by,0) FROM invites WHERE email = lower(?1) AND consumed_at_ms IS NULL "
                               "ORDER BY expires_at_ms DESC LIMIT 1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, email, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) by = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    mark_invited(db, uid, by);
    st = NULL;
    sqlite3_prepare_v2(db,
        "UPDATE invites SET consumed_at_ms=?2 WHERE email = lower(?1) AND consumed_at_ms IS NULL;",
        -1, &st, NULL);
    sqlite3_bind_text(st, 1, email, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
    sqlite3_step(st);
    sqlite3_finalize(st);
}

static const char *jwt_reason(ocd_jwt_result jr) {
    switch (jr) {
    case OCD_JWT_E_ALG:       return "alg";
    case OCD_JWT_E_SIGNATURE: return "signature";
    case OCD_JWT_E_CLAIMS:    return "claims";
    case OCD_JWT_E_EXPIRED:   return "expired";
    case OCD_JWT_E_KEY:       return "key";
    default:                 return "format";
    }
}

/* The sign-in limiter counts a source by ocd_source_key -- an IPv6 client by its
 * /64 -- while the audit keeps the address itself. One writer thread, so one
 * static buffer is enough. */
static const char *src_key(const char *source) {
    static char k[OCD_SRC_LEN];
    ocd_source_key(source, k, sizeof k);
    return k;
}

/* A refused OIDC sign-in: counted against its source and written down, exactly
 * as a wrong password is (REQ-191, REQ-251). Never the token — only why it was
 * refused and where it came from. Bounded by the limiter: a throttled attempt
 * returned before it got here. */
static ocd_dbres *oidc_refuse(ocd_dbwriter *w, const ocd_job *j, ocd_dbres *r, uint16_t code,
                             const char *action, const char *who, const char *reason) {
    char detail[OCD_JWT_MAX_FIELD + OCD_JWT_MAX_SHORT + 96];
    if (j->source[0]) ocd_ratelimit_record(w->source_rl, src_key(j->source), dbw_now_ms());
    snprintf(detail, sizeof detail, "%s%s%s", reason, j->source[0] ? " from=" : "", j->source);
    ocd_dbw_audit_log(w->db, OCD_AUDIT_SECURITY, action, 0, NULL, 0, who, 0, detail);
    r->type = OCD_RES_AUTH_ERR;
    r->err_code = code;
    return r;
}

/* Prove identity (local password, an OIDC ES256 JWT, or an existing session
 * token) and converge on a daemon-issued session (AUTH.md §4). */

static ocd_dbres *web_finish(ocd_dbwriter *w, const ocd_job *j, ocd_dbres *r, uint64_t uid);

/* An OIDC identity whose token has been checked, from the relay (`src`
 * "relay") or a direct connection ("direct"), admitted (AUTH.md §8.4): found
 * by its identity -- or by an older account's subject, or linked by a verified
 * address -- or created if the join rules or an invitation admit it. NULL with
 * `*uid_out`/`*role_out` set on success (uid 0 is a refusal the caller turns
 * into one), or `r` filled as the refusal. */
static ocd_dbres *oidc_admit(ocd_dbwriter *w, const ocd_job *j, ocd_dbres *r, const ocd_jwt_claims *claims,
                            const char *src, uint64_t *uid_out, uint8_t *role_out, char *how, size_t howcap) {
    sqlite3 *db = w->db;
    int direct = strcmp(src, "direct") == 0;
    /* Namespace by source: "oidc:<central issuer>|<provider sub>" (AUTH.md §4). */
    char subject[OCD_JWT_MAX_FIELD * 2 + 8];
    snprintf(subject, sizeof subject, "oidc:%s|%s", claims->iss, claims->sub);
    /* Who may join (AUTH.md §8.4). The rules speak only to an identity this
     * workspace has not seen — a known one signs in without them — except the
     * owner rule, which also restores an owner to a workspace left with none. */
    ocd_join_verdict verdict = ocd_join_rules_eval(w->join_rules, claims->sub, claims->idp, claims->tenant,
                                                 claims->email, claims->email_verified);
    char issuer[OCD_JWT_MAX_FIELD];
    const char *person = NULL;
    if (!split_identity(claims->sub, issuer, sizeof issuer, &person)) {
        char why[48];
        snprintf(why, sizeof why, "source=%s reason=subject", src);
        return oidc_refuse(w, j, r, OCW_ERR_AUTH_INVALID_TOKEN, "auth.failed", claims->email, why);
    }
    /* A provider this deployment connects to directly speaks for its people
     * itself: the relay does not deliver its identities (AUTH.md §8.4). */
    if (!direct)
        for (int i = 0; i < w->n_direct_iss; i++)
            if (strcmp(issuer, w->direct_iss[i]) == 0)
                return oidc_refuse(w, j, r, OCW_ERR_AUTH_NOT_ALLOWED, "auth.denied", claims->email,
                                   "source=relay reason=direct-issuer");
    /* An account from before identities were rows is found by the string it was
     * filed under, and gets its row at this sign-in. */
    uint64_t uid = identity_user(db, issuer, person);
    if (!uid) uid = user_by_subject(db, subject);
    /* An account an identity provider made for this verified address and
     * nobody has signed in to (AUTH.md §8.14): this sign-in is its first, and
     * binds this identity to it, as an invitation bound to the address would
     * admit it. It joins now, as a new member does. */
    if (!uid && claims->email_verified && claims->email[0] && (uid = ocd_dbw_scim_pending(db, claims->email)) != 0) {
        ocd_dbw_joined_uid = uid;
        ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "auth.scim_bound", uid, uid, NULL, 1, NULL);
    }
    /* A new way in for someone already here: an identity not seen before,
     * whose provider verified an address a member's provider verified too, is
     * that member -- Google one day, an emailed code the next, one account.
     * Nothing below refuses what the checks above let through, so this comes
     * after them: it never admits an identity the relay may not deliver. */
    int linked = 0;
    /* A direct connection is the operator's own and links nobody by address:
     * it and the relay are never one person on an email's word. */
    if (!uid && !direct && claims->email_verified && claims->email[0])
        linked = (uid = user_by_verified_email(db, claims->email)) != 0;
    if (linked && w->n_direct_iss) {
        /* Nor the other way: a relay sign-in links to no one a direct
         * connection knows. */
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db, "SELECT issuer FROM user_identities WHERE user_id=?;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        while (linked && sqlite3_step(st) == SQLITE_ROW) {
            const char *iss = (const char *)sqlite3_column_text(st, 0);
            for (int i = 0; iss && i < w->n_direct_iss; i++)
                if (strcmp(iss, w->direct_iss[i]) == 0) { linked = 0; uid = 0; }
        }
        sqlite3_finalize(st);
    }
    /* ...but never downward: an emailed code proves only the mailbox, so it
     * does not stand in for a provider -- and its second factor -- the person
     * already signs in with, unless the workspace allows it. An emailed code
     * for an address is always the same identity, so one that would link is
     * one onto a provider's. The other way, a provider for someone known by
     * emailed code, is the stronger proof and links. */
    if (linked && strcmp(claims->idp, "email") == 0 && !w->email_link_any) {
        char why[48];
        snprintf(why, sizeof why, "source=%s idp=email reason=downgrade", src);
        return oidc_refuse(w, j, r, OCW_ERR_AUTH_USE_PROVIDER, "auth.denied", claims->email, why);
    }
    int known = uid != 0;
    /* An invite bound to this verified address admits it where no rule does,
     * and says what role it joins with. */
    uint8_t invited_role = OCW_ROLE_MEMBER;
    int invited = 0;
    if (!known && verdict == OCD_JOIN_DENY && claims->email_verified && claims->email[0])
        invited = invite_for_email(db, claims->email, &invited_role);
    if (invited) verdict = OCD_JOIN_MEMBER;
    if (!known && verdict == OCD_JOIN_DENY) {
        char detail[OCD_JWT_MAX_FIELD + OCD_JWT_MAX_SHORT + 48];
        snprintf(detail, sizeof detail, "source=%s idp=%s tenant=%s", src, claims->idp, claims->tenant);
        return oidc_refuse(w, j, r, OCW_ERR_AUTH_NOT_ALLOWED, "auth.denied", claims->email, detail);
    }
    snprintf(how, howcap, "source=%s idp=%s", src, claims->idp);
    /* Registered-user cap (AUTH.md §2): a first-time OIDC login can't provision a new
     * user past the workspace limit (an existing user still logs in). */
    if (!known && ocd_dbw_user_slots_full(db, subject, strlen(subject), w->max_users)) {
        r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_USER_LIMIT; return r;
    }
    if (!known && claims->email_verified && claims->email[0]) uid = claim_imported(db, claims->email, subject);
    if (!uid) uid = create_oidc_user(db, subject, claims->email, claims->name);
    if (uid) identity_touch(db, uid, issuer, person, claims);
    if (linked) {
        char detail[OCD_JWT_MAX_FIELD + OCD_JWT_MAX_SHORT + 48];
        snprintf(detail, sizeof detail, "source=%s idp=%s tenant=%s", src, claims->idp, claims->tenant);
        ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "auth.subject_linked", uid, uid, NULL, 1, detail);
    }
    if (uid && invited) {
        consume_email_invite(db, claims->email, uid);
        if (invited_role != OCW_ROLE_MEMBER) set_role(db, uid, invited_role);
    }
    if (uid && verdict == OCD_JOIN_OWNER && !ocd_dbw_user_disabled(db, uid) &&
        (!known || ocd_dbw_count_active_owners(db) == 0))
        set_role(db, uid, OCW_ROLE_OWNER);
    *uid_out = uid;
    if (uid) *role_out = ocd_dbw_get_role(db, uid);   /* membership ensured on the common path */
    return NULL;
}

static ocd_dbres *process_auth_job(ocd_dbwriter *w, const ocd_job *j) {
    sqlite3 *db = w->db;
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;

    uint64_t uid = 0, sess_exp = 0, sess_id = 0;
    uint8_t role = OCW_ROLE_MEMBER;
    int fresh = 1;   /* mint a new session unless this is a session re-auth */
    char how[OCD_JWT_MAX_SHORT + 32] = "source=local";   /* what auth.success records */

    if (j->direct) {
        /* A direct connection (AUTH.md §8.5): its worker exchanged the code and
         * checked the provider's token; what is left is who may join. */
        const ocd_direct_auth *d = j->direct;
        if (d->err) {
            char why[96];
            snprintf(why, sizeof why, "source=direct reason=%s", d->reason[0] ? d->reason : "exchange");
            return oidc_refuse(w, j, r, d->err, "auth.failed", d->email[0] ? d->email : NULL, why);
        }
        ocd_jwt_claims claims;
        memset(&claims, 0, sizeof claims);
        if (strlen(d->sub) >= sizeof claims.sub)
            return oidc_refuse(w, j, r, OCW_ERR_AUTH_INVALID_TOKEN, "auth.failed", NULL, "source=direct reason=subject");
        snprintf(claims.iss, sizeof claims.iss, "%s", d->iss);
        memcpy(claims.sub, d->sub, strlen(d->sub) + 1);   /* checked to fit above */
        snprintf(claims.email, sizeof claims.email, "%s", d->email);
        snprintf(claims.name, sizeof claims.name, "%s", d->name);
        snprintf(claims.tenant, sizeof claims.tenant, "%s", d->tenant);
        snprintf(claims.idp, sizeof claims.idp, "%s", d->idp);
        claims.email_verified = d->email_verified;
        ocd_dbres *refused = oidc_admit(w, j, r, &claims, "direct", &uid, &role, how, sizeof how);
        if (refused) return refused;
    } else if (j->method == OCW_AUTH_LOCAL) {
        if (!(w->auth_methods & OCW_AUTH_LOCAL)) {
            r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_REQUIRED; return r;
        }
        /* A password is typed into the daemon's own pages, never sent in a
         * frame (AUTH.md §8.10): the net loop refuses the frame form, so a local
         * job is always a page's. */
        if (!j->web) {
            r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_SOURCE_UNAVAILABLE; return r;
        }
        ocw_slice cred = { (const uint8_t *)j->token, j->token_len };
        ocw_slice user, pass;
        if (ocw_parse_local_credential(cred, &user, &pass) != OCW_OK) {
            r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_INVALID_TOKEN; return r;
        }
        /* Throttle brute force per account and per source IP (REQ-191). Check
         * before the expensive Argon2id so a flood can't also burn CPU. */
        char acct[OCD_RL_KEYMAX];
        size_t al = user.len < sizeof acct - 1 ? user.len : sizeof acct - 1;
        memcpy(acct, user.ptr, al);
        acct[al] = '\0';
        int has_src = j->source[0] != '\0';
        uint64_t now = dbw_now_ms();
        if (j->auth_stage == OCD_AUTH_STAGE_NEW && (ocd_ratelimit_blocked(w->auth_rl, acct, now) ||
            (has_src && ocd_ratelimit_blocked(w->source_rl, src_key(j->source), now)))) {
            /* Throttled attempts are dropped SILENTLY and are deliberately not
             * audited (REQ-251b). Logging them would hand an attacker the very
             * amplification the limiter exists to remove: one packet, one row.
             * The failures that got far enough to be checked are logged below,
             * and the limiter caps those at 5/min/account and 20/min/source. */
            r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_RATE_LIMITED; return r;
        }
        if (j->auth_stage == OCD_AUTH_STAGE_NEW) {
            /* On to a reader for the credential, then the pool for the
             * derivation; the same job comes back here, CHECKED. */
            ((ocd_job *)j)->auth_stage = OCD_AUTH_STAGE_READ;
            ocd_dbw_submit_to_reader(w, (ocd_job *)j);
            w->auth_deferred = 1;
            free(r);
            return NULL;
        }
        /* Back from the pool: the password matched the credential it was
         * checked against, and that is still the stored one. */
        uid = j->auth_ok == 1 && credential_current(db, j->auth_uid, j->auth_version, &role) ? j->auth_uid : 0;
        if (uid == 0) {
            ocd_ratelimit_record(w->auth_rl, acct, now);
            if (has_src) ocd_ratelimit_record(w->source_rl, src_key(j->source), now);
            /* The attempted username and source, never the attempted password
             * (ARCH-79). Bounded by the limiter above — a throttled attempt has
             * already returned — so a spray yields a handful of rows per window
             * rather than one per packet. */
            ocd_dbw_audit_log(db, OCD_AUDIT_SECURITY, "auth.failed", 0, NULL, 0, acct, 0,
                      j->source[0] ? j->source : NULL);
        } else {
            /* Success clears the account counter; the source counter is left so a
             * single success can't reset an in-progress account-spray. */
            ocd_ratelimit_reset(w->auth_rl, acct);
        }
        return web_finish(w, j, r, uid);
    } else if (j->method == OCW_AUTH_OIDC && strcmp(j->auth_source, OCW_SOURCE_ID_LOCAL) == 0) {
        /* The token this daemon's own pages issued (AUTH.md §8.10): its key, its
         * issuer, bound to this client's verifier, used once, naming a user by
         * id -- no join rules, nothing created. */
        if (!(w->auth_methods & OCW_AUTH_LOCAL) || !w->local_iss || !w->seen_jti) {
            r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_REQUIRED; return r;
        }
        if (j->source[0] && ocd_ratelimit_blocked(w->source_rl, src_key(j->source), dbw_now_ms())) {
            r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_RATE_LIMITED; return r;
        }
        const char *pem = ocd_local_issuer_pubkey_pem(w->local_iss);
        ocd_jwt_claims claims;
        ocd_jwt_result jr = ocd_jwt_verify(j->token, j->token_len, pem, strlen(pem) + 1,
                                         ocd_local_issuer_name(w->local_iss), OCD_LOCAL_AUDIENCE,
                                         dbw_now_ms() / 1000u, &claims);
        if (jr != OCD_JWT_OK) {
            char reason[48];
            snprintf(reason, sizeof reason, "source=local reason=%s", jwt_reason(jr));
            return oidc_refuse(w, j, r, OCW_ERR_AUTH_INVALID_TOKEN, "auth.failed", NULL, reason);
        }
        if (!ocd_jwt_nonce_matches(claims.nonce, (const uint8_t *)j->proof, j->proof_len))
            return oidc_refuse(w, j, r, OCW_ERR_AUTH_INVALID_TOKEN, "auth.failed", NULL,
                               "source=local reason=verifier");
        if (!seen_jti_claim(w->seen_jti, claims.jti, claims.exp, dbw_now_ms() / 1000u))
            return oidc_refuse(w, j, r, OCW_ERR_AUTH_INVALID_TOKEN, "auth.failed", NULL,
                               "source=local reason=replayed");
        uid = ocd_local_subject_uid(claims.sub);
        if (!uid) return oidc_refuse(w, j, r, OCW_ERR_AUTH_INVALID_TOKEN, "auth.failed", NULL,
                                     "source=local reason=subject");
        role = ocd_dbw_get_role(db, uid);
        snprintf(how, sizeof how, "source=local via=browser");
    } else if (j->method == OCW_AUTH_OIDC) {
        if (!w->oidc_enabled) {
            r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_REQUIRED; return r;
        }
        /* The per-source limiter stands in front of every source, and in front of
         * the signature work as it stands in front of Argon2id. Throttled attempts
         * are dropped silently and unaudited, for the reason given above. */
        if (j->source[0] && ocd_ratelimit_blocked(w->source_rl, src_key(j->source), dbw_now_ms())) {
            r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_RATE_LIMITED; return r;
        }
        ocd_jwt_claims claims;
        pthread_mutex_lock(&w->keys_mu);
        ocd_jwt_result jr = ocd_jwt_verify(j->token, j->token_len,
                                         w->oidc_keyset_pem, strlen(w->oidc_keyset_pem) + 1,
                                         w->oidc_issuer, w->oidc_audience,
                                         dbw_now_ms() / 1000u, &claims);
        pthread_mutex_unlock(&w->keys_mu);
        if (jr != OCD_JWT_OK) {
            char reason[48];
            snprintf(reason, sizeof reason, "source=relay reason=%s", jwt_reason(jr));
            return oidc_refuse(w, j, r, OCW_ERR_AUTH_INVALID_TOKEN, "auth.failed", NULL, reason);
        }
        /* Proof of possession (AUTH.md §8.2): the token is good only in the hands
         * of the client that asked for it, which kept the verifier its nonce is
         * the hash of. */
        if (!ocd_jwt_nonce_matches(claims.nonce, (const uint8_t *)j->proof, j->proof_len)) {
            return oidc_refuse(w, j, r, OCW_ERR_AUTH_INVALID_TOKEN, "auth.failed", claims.email,
                               "source=relay reason=verifier");
        }
        /* Single use, claimed only once everything else about the token is good, so
         * a token that fails for another reason does not burn its id. */
        if (!w->seen_jti ||
            !seen_jti_claim(w->seen_jti, claims.jti, claims.exp, dbw_now_ms() / 1000u)) {
            return oidc_refuse(w, j, r, OCW_ERR_AUTH_INVALID_TOKEN, "auth.failed", claims.email,
                               "source=relay reason=replayed");
        }
        ocd_dbres *refused = oidc_admit(w, j, r, &claims, "relay", &uid, &role, how, sizeof how);
        if (refused) return refused;
    } else if (j->method == OCW_AUTH_SESSION) {
        /* A session token is 32 random bytes, so guessing one is hopeless — but the
         * limiter is per source, and a source hammering any door is the same source. */
        if (j->source[0] && ocd_ratelimit_blocked(w->source_rl, src_key(j->source), dbw_now_ms())) {
            r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_RATE_LIMITED; return r;
        }
        uid = lookup_session(db, (const uint8_t *)j->token, j->token_len, &role, &sess_exp,
                             &sess_id);
        fresh = 0;
        if (uid == 0 && j->source[0]) ocd_ratelimit_record(w->source_rl, src_key(j->source), dbw_now_ms());
    } else {
        r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_REQUIRED; return r;
    }

    /* A removed member is refused regardless of how identity was proven (REQ-033).
     * Reported as an invalid credential so removal isn't disclosed. */
    if (uid && ocd_dbw_user_disabled(db, uid)) uid = 0;
    if (uid == 0) { r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_INVALID_TOKEN; return r; }
    ensure_default_membership(db, uid);

    r->type = OCD_RES_AUTH_OK;
    r->user_id = uid;
    r->role = role;
    r->session_id = sess_id;   /* REQ-182: which row this connection is using */
    alerts_on_auth(db, r);
    notices_on_auth(db, uid, r);
    ocd_dbw_load_profile_fields(db, r);   /* the workspace's own fields, told at sign-in */
    ocd_dbw_load_linkifiers(db, r);       /* and its linkifiers (MARKDOWN.md §4) */
    /* Do-not-disturb rides along, BOTH halves: the net thread keeps the FACT in
     * memory so presence fan-out can carry it, and it has no database of its
     * own. The pause is an instant (REQ-278); the schedule is a rule the net
     * thread evaluates per tick (REQ-136). Seeding the schedule here rather
     * than waiting for the client to ask for its preferences means a colleague
     * inside their quiet hours reads as such from the first frame. */
    r->snooze_until_ms = ocd_dbw_snooze_until(db, uid);
    ocd_dbw_fill_schedule(db, uid, r);
    if (fresh) {
        uint8_t token[OCW_SESSION_TOKEN_LEN]; uint64_t expiry = 0;
        if (mint_session(db, uid, token, &expiry, &sess_id) != 0) {
            r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
        }
        memcpy(r->session_token, token, sizeof token);
        r->session_id = sess_id;    /* the row just made, not the none above */
        session_label(db, sess_id, j->device);
        ocd_dbw_email_signin(db, uid, j->device, j->source);
        r->has_session_token = 1;
        r->session_expiry = expiry;
        /* Only a fresh local/OIDC login, never a session reconnect (REQ-251):
         * "who signed in, when" means a new credential was proven, not that an
         * already-authenticated connection resumed. */
        ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "auth.success", uid, 0, NULL, 1, how);
    } else {
        r->has_session_token = 0;   /* no new token on reconnect (PROTOCOL.md §4.3) */
        r->session_expiry = sess_exp;
    }
    return r;
}

/* Whether `uid` has a second step set up (AUTH.md §8.6). */
static int has_second_step(sqlite3 *db, uint64_t uid) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT 1 FROM local_totp WHERE user_id=? AND confirmed_at_ms IS NOT NULL;",
                       -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    int yes = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return yes;
}

/* `uid`'s passkeys on relying party `rp`: their ids, base64url, comma-separated
 * (heap), or NULL for none. */
static char *passkeys_for(sqlite3 *db, uint64_t uid, const char *rp) {
    if (!rp || !rp[0]) return NULL;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT cred_id FROM webauthn_credentials WHERE user_id=? AND rp_id=? ORDER BY id LIMIT 16;",
                       -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    sqlite3_bind_text(st, 2, rp, -1, SQLITE_TRANSIENT);
    char *out = NULL;
    size_t len = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        int n = sqlite3_column_bytes(st, 0);
        if (n <= 0 || n > (int)OCD_WA_CRED_MAX) continue;
        char enc[4 * ((OCD_WA_CRED_MAX + 2) / 3) + 2];
        size_t el = ocd_base64url_encode(sqlite3_column_blob(st, 0), (size_t)n, enc);
        char *g = realloc(out, len + el + 2);
        if (!g) break;
        out = g;
        if (len) out[len++] = ',';
        memcpy(out + len, enc, el);
        len += el;
        out[len] = '\0';
    }
    sqlite3_finalize(st);
    return out;
}

/* A passkey's answer for `uid` (AUTH.md §8.6), on the relying party, challenge
 * and origin its ticket named: 1 and its counter moved on, or 0. */
static int check_passkey(sqlite3 *db, uint64_t uid, const ocd_job *j) {
    uint8_t id[OCD_WA_CRED_MAX], cd[2048], ad[1024], sig[600];
    long il = j->wa_cred ? ocd_base64url_decode(j->wa_cred, strlen(j->wa_cred), id, sizeof id) : -1;
    long cl = j->wa_cd ? ocd_base64url_decode(j->wa_cd, strlen(j->wa_cd), cd, sizeof cd) : -1;
    long al = j->wa_ad ? ocd_base64url_decode(j->wa_ad, strlen(j->wa_ad), ad, sizeof ad) : -1;
    long sl = j->wa_sig ? ocd_base64url_decode(j->wa_sig, strlen(j->wa_sig), sig, sizeof sig) : -1;
    if (il <= 0 || cl <= 0 || al <= 0 || sl <= 0 || !j->wa_rp[0] || !j->wa_challenge[0]) return 0;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT id, cose_key, sign_count FROM webauthn_credentials "
                           "WHERE user_id=? AND cred_id=? AND rp_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    sqlite3_bind_blob(st, 2, id, (int)il, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, j->wa_rp, -1, SQLITE_TRANSIENT);
    int ok = 0;
    int64_t row = 0;
    uint32_t count = 0;
    if (sqlite3_step(st) == SQLITE_ROW) {
        row = sqlite3_column_int64(st, 0);
        ok = ocd_webauthn_assert(cd, (size_t)cl, ad, (size_t)al, sig, (size_t)sl,
                                sqlite3_column_blob(st, 1), (size_t)sqlite3_column_bytes(st, 1),
                                (uint32_t)sqlite3_column_int64(st, 2), j->wa_challenge, j->wa_origin, j->wa_rp,
                                &count) == OCD_WA_OK;
    }
    sqlite3_finalize(st);
    if (!ok) return 0;
    sqlite3_prepare_v2(db, "UPDATE webauthn_credentials SET sign_count=?, last_used_at_ms=? WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)count);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
    sqlite3_bind_int64(st, 3, row);
    sqlite3_step(st);
    sqlite3_finalize(st);
    return 1;
}

/* What a page's password check ends in. `stepped`: the second step has been
 * passed too, or the account has none; otherwise an account with one is asked
 * for it (WEB_STEP2) and nothing is minted or stored yet. */
static ocd_dbres *security_begin(ocd_dbwriter *w, const ocd_job *j, ocd_dbres *r, uint64_t uid);

static ocd_dbres *web_finish_as(ocd_dbwriter *w, const ocd_job *j, ocd_dbres *r, uint64_t uid, int stepped) {
    sqlite3 *db = w->db;
    if (uid && ocd_dbw_user_disabled(db, uid)) uid = 0;
    if (!uid) { r->type = OCD_RES_WEB_ERR; r->err_code = OCW_ERR_AUTH_INVALID_TOKEN; return r; }
    if (j->web == OCD_WEB_SECURITY) return security_begin(w, j, r, uid);
    int has_step = w->local_mfa != OCD_MFA_OFF && has_second_step(db, uid);
    /* Required and not set up: no sign-in until it is -- the password is right,
     * so the page can say where to set it up. */
    if (!stepped && !has_step && w->local_mfa == OCD_MFA_REQUIRED && j->web == OCD_WEB_SIGNIN) {
        r->type = OCD_RES_WEB_ERR; r->err_code = OCW_ERR_AUTH_SETUP_REQUIRED; return r;
    }
    if (!stepped && j->web != OCD_WEB_SIGNUP && has_step) {
        r->type = OCD_RES_WEB_STEP2;
        r->user_id = uid;
        r->step_version = j->auth_version;
        r->pk_creds = passkeys_for(db, uid, j->wa_rp);   /* offered on its trusted name only */
        if (j->web == OCD_WEB_PASSWORD && j->pw_derived) {
            r->step_pw = 1;
            r->step_mem = j->pw_mem;
            memcpy(r->step_salt, j->pw_salt, sizeof r->step_salt);
            memcpy(r->step_hash, j->pw_hash, sizeof r->step_hash);
        }
        return r;
    }
    if (j->web == OCD_WEB_PASSWORD) {
        uint16_t err = 0;
        if (store_new_password(db, j, uid, 0, &err) != 0) { r->type = OCD_RES_WEB_ERR; r->err_code = err; return r; }
        ocd_dbw_audit_actor(db, OCD_AUDIT_ACCOUNT, "password.change", uid, 0, NULL, 1, "via=browser");
        r->type = OCD_RES_WEB_OK;
        r->user_id = uid;
        r->revoked = 1;   /* the page is no session: every device signs in again */
        return r;
    }
    char *tok = w->local_iss ? ocd_local_issuer_mint(w->local_iss, uid, j->web_nonce, dbw_now_ms() / 1000u)
                             : NULL;
    if (!tok) { r->type = OCD_RES_WEB_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }
    r->type = OCD_RES_WEB_OK;
    r->user_id = uid;
    r->body = (uint8_t *)tok;
    r->body_len = strlen(tok);
    return r;
}

/* A password check from the daemon's pages is done (AUTH.md §8.10): a sign-in
 * ends with an ID token for the client that sent the person there; a password
 * change stores the new password, derived on the pool, against the version
 * that was checked. A removed member is refused either way, as an invalid
 * credential. */
static ocd_dbres *web_finish(ocd_dbwriter *w, const ocd_job *j, ocd_dbres *r, uint64_t uid) {
    return web_finish_as(w, j, r, uid, 0);
}

/* A recovery code as typed -- any case, with or without its dash and spaces --
 * reduced to the ten characters it stands for. 0, or -1 if it is not one. */
static int recovery_norm(const char *in, char out[11]) {
    size_t n = 0;
    for (; in && *in; in++) {
        char c = *in;
        if (c == '-' || c == ' ') continue;
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) || n == 10) return -1;
        out[n++] = c;
    }
    out[n] = '\0';
    return n == 10 ? 0 : -1;
}

/* Spend one of `uid`'s recovery codes: 1 if `code` is one not yet used, now used. */
static int spend_recovery(sqlite3 *db, uint64_t uid, const char *code) {
    char norm[11];
    if (recovery_norm(code, norm) != 0) return 0;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT id, code_hash FROM local_recovery WHERE user_id=? AND used_at_ms IS NULL;",
                       -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    int64_t hit = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const uint8_t *h = sqlite3_column_blob(st, 1);
        if (sqlite3_column_bytes(st, 1) != 16 + OCD_SHA256_LEN || !h) continue;
        uint8_t buf[16 + 10], dig[OCD_SHA256_LEN];
        memcpy(buf, h, 16);
        memcpy(buf + 16, norm, 10);
        if (ocd_sha256(buf, sizeof buf, dig) != 0) continue;
        /* Every row is compared whole, so the time says nothing of which matched. */
        if (ocd_ct_eq(dig, h + 16, OCD_SHA256_LEN) && !hit) hit = sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    if (!hit) return 0;
    sqlite3_prepare_v2(db, "UPDATE local_recovery SET used_at_ms=? WHERE id=? AND used_at_ms IS NULL;",
                       -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
    sqlite3_bind_int64(st, 2, hit);
    int ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
    sqlite3_finalize(st);
    return ok;
}

/* Check a TOTP code against `uid`'s sealed secret, and on a match take its step,
 * so the same code is not good twice. 1 matched; 0 not; -1 the factor key is
 * missing or does not open the secret -- which refuses, and says so. */
static int check_totp(ocd_dbwriter *w, uint64_t uid, const char *code) {
    sqlite3 *db = w->db;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT secret, last_step FROM local_totp WHERE user_id=? AND confirmed_at_ms IS NOT NULL;",
                       -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    uint8_t sealed[OCD_TOTP_SEALED_LEN];
    int have = 0;
    uint64_t last = 0;
    if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_bytes(st, 0) == (int)sizeof sealed) {
        memcpy(sealed, sqlite3_column_blob(st, 0), sizeof sealed);
        last = (uint64_t)sqlite3_column_int64(st, 1);
        have = 1;
    }
    sqlite3_finalize(st);
    if (!have) return 0;
    uint8_t secret[OCD_TOTP_SECRET_LEN];
    if (!w->have_factor_key || ocd_factor_open(w->factor_key, uid, sealed, sizeof sealed, secret) != 0) {
        fprintf(stderr, "openchimed: a second step was refused: the factor key %s (factor.key in the data directory)\n",
                w->have_factor_key ? "does not open its secret" : "is missing");
        return -1;
    }
    uint64_t matched = 0;
    int ok = ocd_totp_verify(secret, sizeof secret, code, dbw_now_ms() / 1000u, last, &matched);
    ocx_e2e_wipe(secret, sizeof secret);
    if (!ok) return 0;
    sqlite3_prepare_v2(db, "UPDATE local_totp SET last_step=? WHERE user_id=? AND last_step < ?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)matched);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)uid);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)matched);
    ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
    sqlite3_finalize(st);
    return ok;
}

/* A page's second step (AUTH.md §8.6): the code -- a TOTP code, or a recovery
 * code, spent -- against the account whose password was right, then what that
 * page does: a sign-in's token, or the password change it was holding. The
 * password must still be the one checked; wrong codes have a limiter of their
 * own. */
ocd_dbres *ocd_dbw_process_auth_step(ocd_dbwriter *w, const ocd_job *j) {
    sqlite3 *db = w->db;
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    uint64_t uid = j->user_id, now = dbw_now_ms();
    char key[32];
    snprintf(key, sizeof key, "uid:%llu", (unsigned long long)uid);
    if (ocd_ratelimit_blocked(w->step_rl, key, now)) {
        r->type = OCD_RES_WEB_ERR; r->err_code = OCW_ERR_AUTH_RATE_LIMITED; return r;
    }
    uint8_t role = 0;
    if (!uid || !credential_current(db, uid, j->auth_version, &role) || ocd_dbw_user_disabled(db, uid)) {
        r->type = OCD_RES_WEB_ERR; r->err_code = OCW_ERR_AUTH_INVALID_TOKEN; return r;
    }
    const char *code = j->token ? j->token : "";
    int ok = 0, recovery = 0;
    if (j->wa_cd) ok = check_passkey(db, uid, j);   /* a passkey, in place of a code */
    else {
        ok = strlen(code) == OCD_TOTP_DIGITS ? check_totp(w, uid, code) : 0;
        if (ok == 0 && strlen(code) != OCD_TOTP_DIGITS) recovery = ok = spend_recovery(db, uid, code);
    }
    if (ok != 1) {
        ocd_ratelimit_record(w->step_rl, key, now);
        ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "auth.failed", uid, 0, NULL, 0,
                    ok < 0 ? "step=totp reason=factor-key" : "step=code");
        r->type = OCD_RES_WEB_ERR;
        r->err_code = ok < 0 ? OCW_ERR_INTERNAL : OCW_ERR_AUTH_INVALID_TOKEN;
        return r;
    }
    ocd_ratelimit_reset(w->step_rl, key);
    if (recovery) ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "auth.recovery_code", uid, 0, NULL, 1, NULL);
    return web_finish_as(w, j, r, uid, 1);
}

/* The second step's page, past its password (AUTH.md §8.6): an account that has
 * one is told so, and can turn it off with a code; one that has none gets a new
 * secret, sealed and kept unconfirmed until its first code comes back. */
static ocd_dbres *security_begin(ocd_dbwriter *w, const ocd_job *j, ocd_dbres *r, uint64_t uid) {
    sqlite3 *db = w->db;
    r->type = OCD_RES_WEB_SECURITY;
    r->user_id = uid;
    r->step_version = j->auth_version;
    if (has_second_step(db, uid)) { r->step_pw = 1; return r; }
    uint8_t secret[OCD_TOTP_SECRET_LEN], sealed[OCD_TOTP_SEALED_LEN];
    char b32[64];
    if (!w->have_factor_key || ocd_rand_bytes(secret, sizeof secret) != 0 ||
        ocd_factor_seal(w->factor_key, uid, secret, sealed) != 0 ||
        ocd_base32_encode(secret, sizeof secret, b32, sizeof b32) < 0) {
        ocx_e2e_wipe(secret, sizeof secret);
        if (!w->have_factor_key)
            fprintf(stderr, "openchimed: a second step cannot be set up: the factor key is missing "
                            "(factor.key in the data directory)\n");
        r->type = OCD_RES_WEB_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
    }
    ocx_e2e_wipe(secret, sizeof secret);
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT INTO local_totp(user_id, secret, confirmed_at_ms, last_step) VALUES(?, ?, NULL, 0) "
        "ON CONFLICT(user_id) DO UPDATE SET secret=excluded.secret, last_step=0 "
        "WHERE local_totp.confirmed_at_ms IS NULL;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    sqlite3_bind_blob(st, 2, sealed, sizeof sealed, SQLITE_TRANSIENT);
    int ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok || !(r->body = (uint8_t *)strdup(b32))) {
        ocx_e2e_wipe(b32, sizeof b32);
        r->type = OCD_RES_WEB_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
    }
    r->body_len = strlen(b32);
    ocx_e2e_wipe(b32, sizeof b32);
    return r;
}

/* Ten new recovery codes for `uid`, replacing any: written as "XXXXX-XXXXX"
 * lines into a heap string for the page to show once; only their salted hashes
 * are kept. NULL on failure. */
static char *new_recovery_codes(sqlite3 *db, uint64_t uid) {
    static const char A[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";   /* nothing to misread */
    char *out = calloc(10, 12 + 1);
    if (!out) return NULL;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "DELETE FROM local_recovery WHERE user_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    sqlite3_step(st);
    sqlite3_finalize(st);
    size_t o = 0;
    for (int k = 0; k < 10; k++) {
        uint8_t rnd[10], row[16 + OCD_SHA256_LEN], buf[16 + 10];
        char code[11];
        if (ocd_rand_bytes(rnd, sizeof rnd) != 0 || ocd_rand_bytes(row, 16) != 0) { free(out); return NULL; }
        for (int i = 0; i < 10; i++) code[i] = A[rnd[i] & 31];
        code[10] = '\0';
        memcpy(buf, row, 16);
        memcpy(buf + 16, code, 10);
        if (ocd_sha256(buf, sizeof buf, row + 16) != 0) { free(out); return NULL; }
        sqlite3_prepare_v2(db, "INSERT INTO local_recovery(user_id, code_hash) VALUES(?, ?);", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        sqlite3_bind_blob(st, 2, row, sizeof row, SQLITE_TRANSIENT);
        int ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
        if (!ok) { free(out); return NULL; }
        o += (size_t)snprintf(out + o, 13 + 1, "%.5s-%.5s\n", code, code + 5);
        ocx_e2e_wipe(code, sizeof code);
    }
    return out;
}

/* The second step's page, past its password and with a code (AUTH.md §8.6):
 * confirming a new secret turns the step on and hands out recovery codes;
 * turning it off takes a current code or a recovery code. The password must
 * still be the one checked; wrong codes count as a step's do. */
ocd_dbres *ocd_dbw_process_security(ocd_dbwriter *w, const ocd_job *j) {
    sqlite3 *db = w->db;
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    uint64_t uid = j->user_id, now = dbw_now_ms();
    char key[32];
    snprintf(key, sizeof key, "uid:%llu", (unsigned long long)uid);
    if (ocd_ratelimit_blocked(w->step_rl, key, now)) {
        r->type = OCD_RES_WEB_ERR; r->err_code = OCW_ERR_AUTH_RATE_LIMITED; return r;
    }
    uint8_t role = 0;
    if (!uid || !credential_current(db, uid, j->auth_version, &role) || ocd_dbw_user_disabled(db, uid)) {
        r->type = OCD_RES_WEB_ERR; r->err_code = OCW_ERR_AUTH_INVALID_TOKEN; return r;
    }
    const char *code = j->token ? j->token : "";
    int ok = 0;
    sqlite3_stmt *st = NULL;
    if (j->scope == OCD_SEC_CONFIRM_TOTP) {
        /* The new secret's first code: proof the authenticator has it. */
        uint8_t sealed[OCD_TOTP_SEALED_LEN], secret[OCD_TOTP_SECRET_LEN];
        int have = 0;
        sqlite3_prepare_v2(db, "SELECT secret FROM local_totp WHERE user_id=? AND confirmed_at_ms IS NULL;",
                           -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_bytes(st, 0) == (int)sizeof sealed) {
            memcpy(sealed, sqlite3_column_blob(st, 0), sizeof sealed);
            have = 1;
        }
        sqlite3_finalize(st);
        uint64_t matched = 0;
        if (have && w->have_factor_key && ocd_factor_open(w->factor_key, uid, sealed, sizeof sealed, secret) == 0) {
            ok = ocd_totp_verify(secret, sizeof secret, code, now / 1000u, 0, &matched);
            ocx_e2e_wipe(secret, sizeof secret);
        }
        char *codes = NULL;
        if (ok) {
            sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
            sqlite3_prepare_v2(db, "UPDATE local_totp SET confirmed_at_ms=?, last_step=? "
                                   "WHERE user_id=? AND confirmed_at_ms IS NULL;", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)now);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)matched);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)uid);
            ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
            sqlite3_finalize(st);
            if (ok) codes = new_recovery_codes(db, uid);
            sqlite3_exec(db, ok && codes ? "COMMIT;" : "ROLLBACK;", NULL, NULL, NULL);
            if (ok && !codes) { r->type = OCD_RES_WEB_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }
        }
        if (ok) {
            ocd_ratelimit_reset(w->step_rl, key);
            ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "auth.step_on", uid, 0, NULL, 1, "step=totp");
            r->type = OCD_RES_WEB_OK;
            r->user_id = uid;
            r->body = (uint8_t *)codes;
            r->body_len = strlen(codes);
            return r;
        }
    } else if (j->scope == OCD_SEC_PASSKEY_ASK) {
        /* A code first: a password alone does not add a way past the step. */
        ok = strlen(code) == OCD_TOTP_DIGITS ? check_totp(w, uid, code) : spend_recovery(db, uid, code);
        if (ok == 1) {
            ocd_ratelimit_reset(w->step_rl, key);
            r->type = OCD_RES_WEB_OK;
            r->user_id = uid;
            r->step_pw = OCD_SEC_PASSKEY_ASK;
            r->pk_creds = passkeys_for(db, uid, j->wa_rp);
            return r;
        }
    } else if (j->scope == OCD_SEC_PASSKEY_ADD) {
        uint8_t cd[2048], att[4096];
        long cl = j->wa_cd ? ocd_base64url_decode(j->wa_cd, strlen(j->wa_cd), cd, sizeof cd) : -1;
        long al = j->wa_att ? ocd_base64url_decode(j->wa_att, strlen(j->wa_att), att, sizeof att) : -1;
        ocd_wa_cred cr;
        if (cl > 0 && al > 0 && has_second_step(db, uid) &&
            ocd_webauthn_register(cd, (size_t)cl, att, (size_t)al, j->wa_challenge, j->wa_origin, j->wa_rp, &cr) == OCD_WA_OK) {
            sqlite3_prepare_v2(db, "INSERT INTO webauthn_credentials(user_id, cred_id, cose_key, sign_count, rp_id, "
                                   "created_at_ms) VALUES(?,?,?,?,?,?);", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
            sqlite3_bind_blob (st, 2, cr.cred_id, (int)cr.cred_len, SQLITE_TRANSIENT);
            sqlite3_bind_blob (st, 3, cr.cose, (int)cr.cose_len, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)cr.count);
            sqlite3_bind_text (st, 5, j->wa_rp, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 6, (sqlite3_int64)now);
            ok = sqlite3_step(st) == SQLITE_DONE;   /* a credential already here is refused by its id */
            sqlite3_finalize(st);
        }
        if (ok == 1) {
            ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "auth.passkey_added", uid, 0, NULL, 1, NULL);
            r->type = OCD_RES_WEB_OK;
            r->user_id = uid;
            r->step_pw = OCD_SEC_PASSKEY_ADD;
            return r;
        }
    } else if (j->scope == OCD_SEC_TURN_OFF) {
        ok = strlen(code) == OCD_TOTP_DIGITS ? check_totp(w, uid, code) : spend_recovery(db, uid, code);
        if (ok == 1) {
            static const char *const DEL[] = { "DELETE FROM local_totp WHERE user_id=?;",
                                               "DELETE FROM local_recovery WHERE user_id=?;",
                                               "DELETE FROM webauthn_credentials WHERE user_id=?;" };
            for (int i = 0; i < 3; i++) {
                sqlite3_prepare_v2(db, DEL[i], -1, &st, NULL);
                sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
                sqlite3_step(st);
                sqlite3_finalize(st);
            }
            ocd_ratelimit_reset(w->step_rl, key);
            ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "auth.step_off", uid, 0, NULL, 1, NULL);
            r->type = OCD_RES_WEB_OK;
            r->user_id = uid;
            return r;
        }
    }
    ocd_ratelimit_record(w->step_rl, key, now);
    ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "auth.failed", uid, 0, NULL, 0,
                ok < 0 ? "step=totp reason=factor-key" : "step=code");
    r->type = OCD_RES_WEB_ERR;
    r->err_code = ok < 0 ? OCW_ERR_INTERNAL : OCW_ERR_AUTH_INVALID_TOKEN;
    return r;
}

/* Change your local password (AUTH.md §2). Like a sign-in, it passes through a
 * reader, which fetches the credential and its version, and the auth pool, which
 * checks the old password and derives the new one; it comes back here CHECKED.
 * The new one is stored only if the credential is still the version the old one
 * was checked against -- one statement, so no other change can land between
 * the test and the write. A non-local (OIDC) account, a wrong old password, or a
 * change that another beat to it is FORBIDDEN. On success the self ack echoes
 * the unchanged display name. Write.
 *
 * An administrator's reset of a local account (AUTH.md §2): a one-time link,
 * good for a day, on which its person sets a new password. Who may reset whom
 * is who may remove whom; a removed account may be reset, for its return. */
ocd_dbres *ocd_dbw_process_reset_credential(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    uint8_t actor_role = OCW_ROLE_MEMBER, target_role = OCW_ROLE_MEMBER;
    if (!ocd_dbw_user_role(db, j->user_id, &actor_role) || !ocd_dbw_user_role(db, j->target_user_id, &target_role) ||
        !ocd_role_can_manage_members(actor_role) ||
        (target_role != OCW_ROLE_MEMBER && actor_role != OCW_ROLE_OWNER)) {
        ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "credential.reset.denied", j->user_id, j->target_user_id, NULL, 0, NULL);
        r->type = OCD_RES_USER_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    /* Only an account with a password here: a provider's is the provider's. */
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE id=? AND subject LIKE 'local:%';", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->target_user_id);
    int local = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    if (!local) { r->type = OCD_RES_USER_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r; }
    uint8_t tok[32], hash[OCD_SHA256_LEN];
    char hex[65];
    if (ocd_rand_bytes(tok, sizeof tok) != 0 || ocd_sha256(tok, sizeof tok, hash) != 0) {
        r->type = OCD_RES_USER_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
    }
    for (size_t i = 0; i < sizeof tok; i++) snprintf(hex + 2 * i, 3, "%02x", tok[i]);
    ocx_e2e_wipe(tok, sizeof tok);
    uint64_t now = dbw_now_ms();
    sqlite3_prepare_v2(db,
        "INSERT INTO credential_resets(token_hash, user_id, created_by, created_at_ms, expires_at_ms, clear_factors) "
        "VALUES(?,?,?,?,?,?);", -1, &st, NULL);
    sqlite3_bind_blob (st, 1, hash, sizeof hash, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->target_user_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)now);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)(now + RESET_TTL_MS));
    sqlite3_bind_int  (st, 6, j->scope == 1);
    int ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok || !(r->body = (uint8_t *)strdup(hex))) {
        ocx_e2e_wipe(hex, sizeof hex);
        r->type = OCD_RES_USER_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
    }
    ocx_e2e_wipe(hex, sizeof hex);
    r->body_len = 64;
    ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "credential.reset.issue", j->user_id, j->target_user_id, NULL, 1,
                j->scope == 1 ? "clear_factors=1" : NULL);
    r->type = OCD_RES_CREDENTIAL_RESET;
    r->user_id = j->target_user_id;
    return r;
}

/* Sign one of the asker's own sessions out (REQ-182): its row goes -- the
 * delete is scoped to the asker, so another's session id does nothing -- and
 * the list comes back without it; its connection closes (`revoked_session`). */
ocd_dbres *ocd_dbw_process_revoke_session(sqlite3 *db, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "DELETE FROM sessions WHERE id=? AND user_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->target_user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    int gone = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
    sqlite3_finalize(st);
    if (gone) ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "session.revoke", j->user_id, 0, "one", 1, NULL);
    ocd_dbres *r = ocd_dbw_process_list_sessions(db, j);
    if (r && gone) { r->user_id = j->user_id; r->revoked_session = j->target_user_id; }
    return r;
}

/* Sessions in use since their last mark (REQ-181): seen now. One statement per
 * batch, which the net loop sends at most hourly per connection. */
ocd_dbres *ocd_dbw_process_sessions_seen(sqlite3 *db, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "UPDATE sessions SET last_seen_ms=? WHERE id=?;", -1, &st, NULL);
    uint64_t now = dbw_now_ms();
    for (uint16_t i = 0; i < j->n_grp_uids; i++) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)now);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->grp_uids[i]);
        sqlite3_step(st);
        sqlite3_reset(st);
    }
    sqlite3_finalize(st);
    /* Each one's member was active today (REQ-043): the net loop sends this at
     * least once in every UTC day a connection is used. */
    st = NULL;
    if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO user_active_days(user_id, day) "
                               "SELECT user_id, ? FROM sessions WHERE id=?;", -1, &st, NULL) == SQLITE_OK) {
        for (uint16_t i = 0; i < j->n_grp_uids; i++) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)(now / 86400000ull));
            sqlite3_bind_int64(st, 2, (sqlite3_int64)j->grp_uids[i]);
            sqlite3_step(st);
            sqlite3_reset(st);
        }
        sqlite3_finalize(st);
    }
    return NULL;
}

/* The live reset a link's token names: its account and whether it clears the
 * second step. 1, or 0 if there is none -- unknown, spent or past its day. */
static int reset_lookup(sqlite3 *db, const char *hex, uint8_t hash[OCD_SHA256_LEN], uint64_t *uid, int *clear) {
    uint8_t tok[32];
    if (!hex || strlen(hex) != 64) return 0;
    for (int i = 0; i < 32; i++) {
        unsigned v;
        if (sscanf(hex + 2 * i, "%2x", &v) != 1) return 0;
        tok[i] = (uint8_t)v;
    }
    if (ocd_sha256(tok, sizeof tok, hash) != 0) return 0;
    ocx_e2e_wipe(tok, sizeof tok);
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT user_id, clear_factors FROM credential_resets "
                           "WHERE token_hash=? AND consumed_at_ms IS NULL AND expires_at_ms > ?;", -1, &st, NULL);
    sqlite3_bind_blob(st, 1, hash, OCD_SHA256_LEN, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
    int found = sqlite3_step(st) == SQLITE_ROW;
    if (found) { *uid = (uint64_t)sqlite3_column_int64(st, 0); *clear = sqlite3_column_int(st, 1); }
    sqlite3_finalize(st);
    return found;
}

/* The reset page (AUTH.md §2): the link's token and a new password. The token is
 * checked, the password derived on the auth pool -- no old one to check -- and
 * then, the token still unspent, stored: a new version, every session revoked,
 * the second step cleared if the reset said so. */
ocd_dbres *ocd_dbw_process_reset_redeem(ocd_dbwriter *w, const ocd_job *j) {
    sqlite3 *db = w->db;
    uint8_t hash[OCD_SHA256_LEN];
    uint64_t uid = 0;
    int clear = 0;
    ocd_dbres *r = NULL;
    int live = reset_lookup(db, j->token, hash, &uid, &clear) && !ocd_dbw_user_disabled(db, uid);
    if (j->auth_stage == OCD_AUTH_STAGE_NEW) {
        /* The one rule the page cannot apply: whose account this is is known
         * only here, from the token. A local account's new password may not be
         * built on its username, as at sign-up and on a change (AUTH.md §2);
         * refused, the token is not spent and nothing is hashed. */
        if (live && j->pf_new_pw && j->pf_new_pw[0]) {
            char subject[256] = "";
            sqlite3_stmt *sq = NULL;
            sqlite3_prepare_v2(db, "SELECT subject FROM users WHERE id=?;", -1, &sq, NULL);
            sqlite3_bind_int64(sq, 1, (sqlite3_int64)uid);
            if (sqlite3_step(sq) == SQLITE_ROW && sqlite3_column_text(sq, 0))
                snprintf(subject, sizeof subject, "%s", (const char *)sqlite3_column_text(sq, 0));
            sqlite3_finalize(sq);
            if (strncmp(subject, "local:", 6) == 0) {
                char norm[OCD_PW_NORM_MAX];
                ocd_pw_verdict pv = ocd_pw_check(j->pf_new_pw, subject + 6, NULL, norm, sizeof norm);
                ocx_e2e_wipe(norm, sizeof norm);
                if (pv == OCD_PW_PERSONAL) {
                    if (!(r = calloc(1, sizeof *r))) return NULL;
                    r->conn_id = j->conn_id;
                    r->type = OCD_RES_WEB_ERR; r->pw_verdict = pv;
                    return r;
                }
            }
        }
        ocd_auth_check *chk = live && j->pf_new_pw && j->pf_new_pw[0] ? calloc(1, sizeof *chk) : NULL;
        if (chk && ocd_rand_bytes(chk->new_salt, sizeof chk->new_salt) == 0) {
            chk->new_password = j->pf_new_pw;
            chk->new_pwlen = strlen(j->pf_new_pw);
            chk->new_mem = w->pw_mem;
            chk->owner = (ocd_job *)j;
            ((ocd_job *)j)->auth_stage = OCD_AUTH_STAGE_READ;
            ocd_authpool_submit(w->auth, chk);
            w->auth_deferred = 1;
            return NULL;
        }
        free(chk);
        if (!(r = calloc(1, sizeof *r))) return NULL;
        r->conn_id = j->conn_id;
        r->type = OCD_RES_WEB_ERR; r->err_code = live ? OCW_ERR_INTERNAL : OCW_ERR_AUTH_INVALID_TOKEN;
        return r;
    }
    if (!(r = calloc(1, sizeof *r))) return NULL;
    r->conn_id = j->conn_id;
    if (!live || j->auth_ok != 1 || !j->pw_derived) {
        r->type = OCD_RES_WEB_ERR; r->err_code = live ? OCW_ERR_INTERNAL : OCW_ERR_AUTH_INVALID_TOKEN; return r;
    }
    uint64_t version = next_credential_version(db), now = dbw_now_ms();
    sqlite3_stmt *st = NULL;
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    sqlite3_prepare_v2(db, "UPDATE credential_resets SET consumed_at_ms=? WHERE token_hash=? AND consumed_at_ms IS NULL;",
                       -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)now);
    sqlite3_bind_blob(st, 2, hash, sizeof hash, SQLITE_STATIC);
    int ok = version && sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
    sqlite3_finalize(st);
    if (ok) {
        sqlite3_prepare_v2(db,
            "INSERT INTO local_credentials(user_id, salt, kdf, hash, updated_at_ms, version) VALUES(?,?,?,?,?,?) "
            "ON CONFLICT(user_id) DO UPDATE SET salt=excluded.salt, kdf=excluded.kdf, "
            " hash=excluded.hash, updated_at_ms=excluded.updated_at_ms, version=excluded.version;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        sqlite3_bind_blob (st, 2, j->pw_salt, OCD_PW_SALT_LEN, SQLITE_TRANSIENT);
        char kdf[OCD_PW_KDF_MAX];
        ocd_pw_kdf_format(j->pw_mem, kdf);
        sqlite3_bind_text (st, 3, kdf, -1, SQLITE_TRANSIENT);
        sqlite3_bind_blob (st, 4, j->pw_hash, OCD_PW_HASH_LEN, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)now);
        sqlite3_bind_int64(st, 6, (sqlite3_int64)version);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
    }
    static const char *const WIPE[] = { "DELETE FROM sessions WHERE user_id=?;",
                                        "DELETE FROM local_totp WHERE user_id=?;",
                                        "DELETE FROM local_recovery WHERE user_id=?;",
                                        "DELETE FROM webauthn_credentials WHERE user_id=?;" };
    for (int i = 0; ok && i < (clear ? 4 : 1); i++) {
        sqlite3_prepare_v2(db, WIPE[i], -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
    }
    sqlite3_exec(db, ok ? "COMMIT;" : "ROLLBACK;", NULL, NULL, NULL);
    if (!ok) { r->type = OCD_RES_WEB_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }
    ocd_dbw_audit_actor(db, OCD_AUDIT_ACCOUNT, "credential.reset", uid, 0, NULL, 1, clear ? "via=browser clear_factors=1" : "via=browser");
    r->type = OCD_RES_WEB_OK;
    r->user_id = uid;
    r->revoked = 1;   /* every device signs in again, with the new password */
    return r;
}

/* An AUTH job, from a frame or the daemon's pages; a page's refusal is a page's. */
ocd_dbres *ocd_dbw_process_auth(ocd_dbwriter *w, const ocd_job *j) {
    ocd_dbres *r = process_auth_job(w, j);
    if (r && j->web && r->type == OCD_RES_AUTH_ERR) r->type = OCD_RES_WEB_ERR;
    return r;
}

/* Revoke sessions (REQ-182): the presented token (scope THIS) or all of the
 * user's sessions (scope ALL). The THIS delete is scoped to the authenticated
 * user, so a leaked token still can't revoke another user's session. */
ocd_dbres *ocd_dbw_process_logout(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;

    sqlite3_stmt *st = NULL;
    if (j->scope == OCW_LOGOUT_ALL) {
        sqlite3_prepare_v2(db, "DELETE FROM sessions WHERE user_id=?;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    } else {
        uint8_t hash[OCD_SHA256_LEN];
        if (j->token_len != OCW_SESSION_TOKEN_LEN ||
            ocd_sha256(j->token, j->token_len, hash) != 0) {
            r->type = OCD_RES_LOGOUT_ERR; r->err_code = OCW_ERR_AUTH_INVALID_TOKEN; return r;
        }
        sqlite3_prepare_v2(db,
            "DELETE FROM sessions WHERE token_hash=? AND user_id=?;", -1, &st, NULL);
        /* TRANSIENT: `hash` is block-scoped and would dangle at sqlite3_step()
         * (below, outside this block) under SQLITE_STATIC — copy it now. */
        sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    }
    sqlite3_step(st);
    sqlite3_finalize(st);
    ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "session.revoke", j->user_id, 0,
                j->scope == OCW_LOGOUT_ALL ? "all" : "this", 1, NULL);
    r->type = OCD_RES_LOGOUT_OK;
    r->revoked = j->scope == OCW_LOGOUT_ALL;
    return r;
}

/* Redeem an invite (pre-auth): create the local account with the invite's role,
 * single-use-consume the token, and mint a session — the redeeming client is now
 * authenticated (result is an AUTH_OK). Any failure is a non-disclosing
 * AUTH_INVALID_TOKEN. */
static ocd_dbres *process_redeem_job(ocd_dbwriter *w, const ocd_job *j);

/* A sign-up from the pages is a guess at an invitation like any other, so its
 * source is limited as a sign-in's is; a refusal is the page's. */
ocd_dbres *ocd_dbw_process_redeem(ocd_dbwriter *w, const ocd_job *j) {
    int limited = 0;
    if (j->web && j->source[0] && ocd_ratelimit_blocked(w->source_rl, src_key(j->source), dbw_now_ms()))
        limited = OCW_ERR_AUTH_RATE_LIMITED;
    else if (j->web && j->source[0] && w->signup_rl &&
             ocd_ratelimit_blocked(w->signup_rl, src_key(j->source), dbw_now_ms()))
        limited = OCW_ERR_SIGNUP_LIMITED;
    if (limited) {
        ocd_dbres *r = calloc(1, sizeof *r);
        if (!r) return NULL;
        r->conn_id = j->conn_id;
        r->type = OCD_RES_WEB_ERR; r->err_code = limited;
        return r;
    }
    ocd_dbres *r = process_redeem_job(w, j);
    if (r && j->web && r->type == OCD_RES_AUTH_ERR) {
        r->type = OCD_RES_WEB_ERR;
        if (r->err_code == OCW_ERR_AUTH_INVALID_TOKEN && j->source[0])
            ocd_ratelimit_record(w->source_rl, src_key(j->source), dbw_now_ms());
    } else if (r && j->web && j->source[0] && w->signup_rl && r->type != OCD_RES_WEB_ERR) {
        ocd_ratelimit_record(w->signup_rl, src_key(j->source), dbw_now_ms());   /* an account made */
    }
    return r;
}

static ocd_dbres *process_redeem_job(ocd_dbwriter *w, const ocd_job *j) {
    sqlite3 *db = w->db;
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;

    /* A bearer invite makes a LOCAL account. Where local accounts are off, it would
     * be the phishable credential the provider is there to remove (AUTH.md §8.4). */
    if (!(w->auth_methods & OCW_AUTH_LOCAL)) {
        r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_REQUIRED; return r;
    }
    /* Sign-up happens on the daemon's pages (AUTH.md §8.10); nothing else
     * makes this job. */
    if (!j->web) {
        r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_SOURCE_UNAVAILABLE; return r;
    }
    uint8_t hash[OCD_SHA256_LEN];
    sqlite3_stmt *st = NULL;
    uint8_t role = OCW_ROLE_MEMBER; uint64_t expiry = 0; int consumed = 1, found = 0;
    /* NULL created_by is the first-run setup token (REQ-024, mint_invite's own
     * created_by==0 -> NULL convention) — the signal that this redemption is an
     * owner bootstrap, not an ordinary invite; role alone can't tell them apart,
     * since an owner may also invite another owner at an ordinary role. */
    uint64_t created_by = 0;
    int uses = 1, used = 0;
    /* A demo workspace's visitor (AUTH.md §8.12): central's signed
     * word, under its published keys, for this workspace, for a member, once.
     * Its id is kept as a spent invite (the hash of "demo-invite:<jti>", which
     * no 32-byte token can match), so a restart does not make it new again. */
    ocd_jwt_invite di = { 0 };
    if (j->demo_invite) {
        if (!ocd_dbw_demo || !w->oidc_issuer || !w->oidc_audience) {
            r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_INVALID_TOKEN; return r;
        }
        pthread_mutex_lock(&w->keys_mu);
        ocd_jwt_result vr = w->oidc_keyset_pem
            ? ocd_jwt_verify_demo_invite(j->token, j->token_len, w->oidc_keyset_pem, strlen(w->oidc_keyset_pem) + 1,
                                        w->oidc_issuer, w->oidc_audience, dbw_now_ms() / 1000u, &di)
            : OCD_JWT_E_KEY;
        pthread_mutex_unlock(&w->keys_mu);
        char key[OCD_JWT_MAX_SHORT + 16];
        snprintf(key, sizeof key, "demo-invite:%s", di.jti);
        if (vr != OCD_JWT_OK || ocd_sha256(key, strlen(key), hash) != 0) {
            r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_INVALID_TOKEN; return r;
        }
        sqlite3_prepare_v2(db, "SELECT 1 FROM invites WHERE token_hash=?;", -1, &st, NULL);
        sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_STATIC);
        int spent = sqlite3_step(st) == SQLITE_ROW;
        sqlite3_finalize(st);
        if (spent) { r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_INVALID_TOKEN; return r; }
        role = OCW_ROLE_MEMBER; created_by = UINT64_MAX;   /* nobody here invited them */
    } else {
    if (j->token_len != OCW_INVITE_TOKEN_LEN) {
        r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_INVALID_TOKEN; return r;
    }
    if (ocd_sha256((const uint8_t *)j->token, j->token_len, hash) != 0) {
        r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_INVALID_TOKEN; return r;
    }
    sqlite3_prepare_v2(db,
        "SELECT role, expires_at_ms, consumed_at_ms, created_by, uses, used FROM invites "
        "WHERE token_hash=? AND email IS NULL;",
        -1, &st, NULL);
    sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
        role       = ocd_dbw_role_to_u8((const char *)sqlite3_column_text(st, 0));
        expiry     = (uint64_t)sqlite3_column_int64(st, 1);
        consumed   = sqlite3_column_type(st, 2) != SQLITE_NULL;
        created_by = sqlite3_column_type(st, 3) != SQLITE_NULL
                     ? (uint64_t)sqlite3_column_int64(st, 3) : 0;
        uses       = sqlite3_column_int(st, 4);
        used       = sqlite3_column_int(st, 5);
        found = 1;
    }
    sqlite3_finalize(st);
    if (!found || consumed || (expiry != 0 && dbw_now_ms() >= expiry)) {
        r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_INVALID_TOKEN; return r;
    }
    }
    /* A setup token makes an owner only for a workspace with none who can sign
     * in: one printed before the first owner signed up makes no second. */
    if (!created_by && ocd_dbw_count_active_owners(db) > 0) {
        ocd_dbw_spend_setup_tokens(db);
        r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_INVALID_TOKEN; return r;
    }

    /* The username must be free — register_local is INSERT-OR-IGNORE, so a
     * collision would silently map to the existing account without setting the
     * new password. Reject rather than hijack. */
    const char *user = j->username ? j->username : "";
    const char *pass = j->password ? j->password : "";
    char subject[256];
    size_t sublen = ocd_dbw_local_subject(subject, sizeof subject, user, strlen(user));
    if (sublen == 0 || strlen(pass) == 0) {
        r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_INVALID_TOKEN; return r;
    }
    sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE subject=?;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, subject, (int)sublen, SQLITE_TRANSIENT);
    int taken = (sqlite3_step(st) == SQLITE_ROW);
    sqlite3_finalize(st);
    if (taken) { r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_AUTH_INVALID_TOKEN; return r; }

    /* A demo visitor may not take the name of someone who runs the demo: an
     * owner's or an admin's, ignoring case and the spaces around it (AUTH.md
     * §8.12). The invite is not spent. */
    if (j->demo_invite && j->display) {
        sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE role IN ('owner','admin') "
                               "AND lower(trim(display_name)) = lower(trim(?));", -1, &st, NULL);
        sqlite3_bind_text(st, 1, j->display, -1, SQLITE_TRANSIENT);
        int reserved = sqlite3_step(st) == SQLITE_ROW;
        sqlite3_finalize(st);
        if (reserved) { r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_GROUP_HANDLE_TAKEN; return r; }
    }

    /* Registered-user cap (AUTH.md §2): a redeem that would create a new member is
     * refused once the workspace is at its limit. */
    if (ocd_dbw_user_slots_full(db, subject, sublen, w->max_users)) {
        r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_USER_LIMIT; return r;
    }

    uint64_t uid = register_local(db, user, strlen(user), pass, strlen(pass), role, j->mem_kib ? j->mem_kib : w->pw_mem);
    if (uid == 0) { r->type = OCD_RES_AUTH_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }

    if (j->demo_invite) {
        /* Spent at once, as a consumed member invite of one use. */
        sqlite3_prepare_v2(db, "INSERT INTO invites(token_hash, created_by, role, expires_at_ms, consumed_at_ms, uses, used, "
                               "created_at_ms) VALUES(?, NULL, 'member', ?, ?, 1, 1, ?3);", -1, &st, NULL);
        sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_STATIC);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)(di.exp * 1000u));
        sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
        sqlite3_step(st);
        sqlite3_finalize(st);
        /* The name the visitor gave, in place of the username made from it. */
        if (j->display && j->display[0]) {
            sqlite3_prepare_v2(db, "UPDATE users SET display_name=? WHERE id=?;", -1, &st, NULL);
            sqlite3_bind_text(st, 1, j->display, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)uid);
            sqlite3_step(st);
            sqlite3_finalize(st);
        }
        /* Entering the demo is agreeing to its terms; this entry is when. */
        ocd_dbw_audit_log(db, OCD_AUDIT_ACCOUNT, "user.demo_join", 0, NULL, uid, user, 1, "via=browser terms=accepted");
        return web_finish(w, j, r, uid);
    }
    /* Take one use; the last one consumes the invite (REQ-026). The single
     * writer thread makes this atomic with the account creation above. */
    int last = uses != 0 && used + 1 >= uses;
    sqlite3_prepare_v2(db, "UPDATE invites SET used=used+1, consumed_at_ms=COALESCE(?,consumed_at_ms) "
                           "WHERE token_hash=?;", -1, &st, NULL);
    if (last) sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
    else      sqlite3_bind_null(st, 1);
    sqlite3_bind_blob(st, 2, hash, sizeof hash, SQLITE_STATIC);
    sqlite3_step(st);
    sqlite3_finalize(st);

    /* From the sign-up page: the account is made, and the person goes on
     * signed in, with an ID token like a sign-in's. Two distinct actions
     * (REQ-251), not one "invite consumed": a bootstrap has no inviting actor
     * to name (mint_invite's created_by is NULL), an ordinary invite always does. */
    mark_invited(db, uid, created_by);
    if (created_by) ocd_dbw_audit_actor(db, OCD_AUDIT_ACCOUNT, "invite.redeem", uid, 0, NULL, 1, "via=browser");
    else            ocd_dbw_audit_log(db, OCD_AUDIT_ACCOUNT, "user.bootstrap", 0, NULL, uid, user, 1, "via=browser");
    return web_finish(w, j, r, uid);
}

/* The caller's own live sessions (REQ-182). Expired rows are excluded: you cannot
 * revoke what is already dead, and listing them would pad the view with rows that do
 * nothing. Tokens are never selected — only their hashes exist. */
ocd_dbres *ocd_dbw_process_list_sessions(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_SESSION_LIST;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT id, created_at_ms, COALESCE(last_seen_ms,0), expires_at_ms, "
        "       COALESCE(device_label,'') FROM sessions "
        " WHERE user_id=?1 AND expires_at_ms > ?2 "
        " ORDER BY COALESCE(last_seen_ms, created_at_ms) DESC LIMIT ?3;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
    sqlite3_bind_int64(st, 3, (sqlite3_int64)OCW_MAX_SESSIONS);
    ocw_session_entry *arr = calloc(OCW_MAX_SESSIONS, sizeof *arr);
    size_t n = 0;
    while (arr && n < OCW_MAX_SESSIONS && sqlite3_step(st) == SQLITE_ROW) {
        arr[n].session_id = (uint64_t)sqlite3_column_int64(st, 0);
        arr[n].created_at = (uint64_t)sqlite3_column_int64(st, 1);
        arr[n].last_seen  = (uint64_t)sqlite3_column_int64(st, 2);
        arr[n].expires_at = (uint64_t)sqlite3_column_int64(st, 3);
        /* j->message_id carries the asking connection's session id. */
        arr[n].current    = (arr[n].session_id == j->message_id) ? 1 : 0;
        const unsigned char *lb = sqlite3_column_text(st, 4);
        char *cp = strdup(lb ? (const char *)lb : "");
        arr[n].device_label.ptr = (const uint8_t *)cp;
        arr[n].device_label.len = cp ? strlen(cp) : 0;
        n++;
    }
    sqlite3_finalize(st);
    r->sessions = arr; r->n_sessions = n;
    return r;
}

/* The workspace's own profile fields, in position order, onto `r`: the
 * PROFILE_FIELDS a change answers, or the sign-in that tells them. */
void ocd_dbw_load_profile_fields(sqlite3 *db, ocd_dbres *r) {
    r->pfd = calloc(OCW_MAX_PROFILE_FIELDS, sizeof *r->pfd);
    if (!r->pfd) return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT id, CASE kind WHEN 'link' THEN 1 WHEN 'date' THEN 2 WHEN 'person' THEN 3 ELSE 0 END, "
                               "position, label, section FROM profile_fields "
                               "ORDER BY position, id LIMIT ?1;", -1, &st, NULL) != SQLITE_OK) return;
    sqlite3_bind_int(st, 1, (int)OCW_MAX_PROFILE_FIELDS);
    while (r->n_pfd < OCW_MAX_PROFILE_FIELDS && sqlite3_step(st) == SQLITE_ROW) {
        struct ocd_pfd_row *f = &r->pfd[r->n_pfd++];
        f->id       = (uint64_t)sqlite3_column_int64(st, 0);
        f->kind     = (uint8_t)sqlite3_column_int(st, 1);
        f->position = (uint16_t)sqlite3_column_int(st, 2);
        const unsigned char *l = sqlite3_column_text(st, 3);
        snprintf(f->label, sizeof f->label, "%s", l ? (const char *)l : "");
        const unsigned char *sc = sqlite3_column_text(st, 4);
        snprintf(f->section, sizeof f->section, "%s", sc ? (const char *)sc : "");
    }
    sqlite3_finalize(st);
}

/* The pause's end instant for `uid`, ENFORCED ON READ: a stamp that has passed
 * reads as 0, so nobody — the push worker, the net thread, the user's own client
 * — needs a sweep or a clock of their own to agree that it is over (REQ-278,
 * the pattern migration 0027 proved for status expiry). */
uint64_t ocd_dbw_snooze_until(sqlite3 *db, uint64_t uid) {
    sqlite3_stmt *st = NULL;
    uint64_t until = 0;
    sqlite3_prepare_v2(db, "SELECT dnd_until_ms FROM users WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    if (sqlite3_step(st) == SQLITE_ROW) until = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return (until && until <= dbw_now_ms()) ? 0 : until;
}

/* Store the new password a check derived, against the version that was checked
 * -- one statement, so no other change can land between the test and the
 * write -- and revoke every session of the user but `keep_session` (0: all),
 * since each was opened with the old password (REQ-182). 0, or -1 with `err`
 * FORBIDDEN (changed meanwhile) or INTERNAL. */
static int store_new_password(sqlite3 *db, const ocd_job *j, uint64_t uid, uint64_t keep_session,
                              uint16_t *err) {
    *err = OCW_ERR_INTERNAL;
    if (!j->pw_derived) return -1;
    uint64_t version = next_credential_version(db);
    if (!version) return -1;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "UPDATE local_credentials SET salt=?, kdf=?, hash=?, updated_at_ms=?, version=? "
        "WHERE user_id=? AND version=?;", -1, &st, NULL);
    sqlite3_bind_blob (st, 1, j->pw_salt, OCD_PW_SALT_LEN, SQLITE_TRANSIENT);
    char kdf[OCD_PW_KDF_MAX];
    ocd_pw_kdf_format(j->pw_mem, kdf);
    sqlite3_bind_text (st, 2, kdf, -1, SQLITE_TRANSIENT);
    sqlite3_bind_blob (st, 3, j->pw_hash, OCD_PW_HASH_LEN, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
    sqlite3_bind_int64(st, 5, (sqlite3_int64)version);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)uid);
    sqlite3_bind_int64(st, 7, (sqlite3_int64)j->auth_version);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) return -1;
    if (sqlite3_changes(db) != 1) { *err = OCW_ERR_FORBIDDEN; return -1; }
    sqlite3_prepare_v2(db, "DELETE FROM sessions WHERE user_id=? AND id<>?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)keep_session);
    rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? 0 : -1;
}
