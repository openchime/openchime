/* The database writer (dbwriter.h): an owner's and an admin's work -- critical
 * alerts, usage, the audit log's queries, storage status, the workspace's first
 * run and demo content, and the instance's own identity, TLS state and
 * enrollment. */

#include "ocd/dbwriter.priv.h"

#define ALERTS_KEEP 100   /* rows kept; the oldest that no longer hold go first */

/* At most `max` bytes of `s`, cut back to a UTF-8 boundary. */
int ocd_dbw_utf8_prefix_len(const char *s, int max) {
    int n = (int)strlen(s);
    if (n <= max) return n;
    n = max;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    return n;
}

/* A managed workspace's welcome in #general, written the one time the channel
 * is created: the existing topic and description columns, nothing authored and
 * nobody posing as the workspace. A #general that exists already -- made by an
 * earlier boot, or edited since -- is not touched. */
ocd_dbres *ocd_dbw_process_welcome_general(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_OK;
    const char *name = (j->ch_name && j->ch_name[0]) ? j->ch_name : NULL;
    int nl = name ? ocd_dbw_utf8_prefix_len(name, 64) : 0;
    char topic[OCW_MAX_TOPIC + 1], descr[OCW_MAX_DESCRIPTION + 1];
    if (name) {
        snprintf(topic, sizeof topic, "Everyone in %.*s is here. Say hello.", nl, name);
        snprintf(descr, sizeof descr,
                 "Welcome to %.*s. Everyone who joins the workspace is a member of #general, "
                 "so it is the place for news and questions meant for all. Invite people "
                 "from the workspace menu, and start a channel for each team or topic.",
                 nl, name);
    } else {
        snprintf(topic, sizeof topic, "Everyone in the workspace is here. Say hello.");
        snprintf(descr, sizeof descr,
                 "Welcome. Everyone who joins the workspace is a member of #general, so it "
                 "is the place for news and questions meant for all. Invite people from the "
                 "workspace menu, and start a channel for each team or topic.");
    }
    sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT OR IGNORE INTO channels(id,kind,name,is_public,created_at_ms) "
        "VALUES(?, 'channel', 'general', 1, ?);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, OCD_DEFAULT_CHANNEL);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    int created = rc == SQLITE_DONE && sqlite3_changes(db) == 1;
    if (created) {
        sqlite3_prepare_v2(db, "UPDATE channels SET topic=?, description=? WHERE id=?;",
                           -1, &st, NULL);
        sqlite3_bind_text(st, 1, topic, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, descr, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 3, OCD_DEFAULT_CHANNEL);
        created = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
    }
    sqlite3_exec(db, created ? "COMMIT;" : "ROLLBACK;", NULL, NULL, NULL);
    r->channel_id = created ? OCD_DEFAULT_CHANNEL : 0;
    return r;
}

/* The counts, and to whom: every owner and admin, by their role now -- the net
 * thread sends it to whichever of their connections are open. */
static ocd_dbres *alerts_summary(sqlite3 *db) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_ALERTS_SUMMARY;
    r->alerts_admin = 1;
    ocd_dbw_alerts_counts(db, &r->alerts_unacked, &r->alerts_current);
    sqlite3_stmt *st = NULL;
    size_t cap = 0;
    sqlite3_prepare_v2(db, "SELECT id FROM users WHERE role IN ('owner','admin') AND disabled=0;", -1, &st, NULL);
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (r->n_members == cap) {
            size_t nc = cap ? cap * 2 : 8;
            uint64_t *m = realloc(r->members, nc * sizeof *m);
            if (!m) break;
            r->members = m; cap = nc;
        }
        r->members[r->n_members++] = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return r;
}

/* At most `cap` bytes of `s`, cut before a UTF-8 continuation byte. */
static size_t utf8_cut(const char *s, size_t cap) {
    size_t n = strlen(s);
    if (n <= cap) return n;
    while (cap > 0 && ((unsigned char)s[cap] & 0xC0) == 0x80) cap--;
    return cap;
}

/* Raise: again on the entry that still holds for this key, else a new one; an
 * acknowledged entry that holds stays acknowledged -- the failure is known --
 * until it stops and comes back. Then the oldest that no longer hold go, down to
 * ALERTS_KEEP. Clear: the entry stops holding; nothing to say if none did. */
ocd_dbres *ocd_dbw_process_alert(sqlite3 *db, const ocd_job *j) {
    const char *key = j->alert_key ? j->alert_key : "";
    uint64_t now = dbw_now_ms();
    sqlite3_stmt *st = NULL;
    if (j->type == OCD_JOB_ALERT_CLEAR) {
        sqlite3_prepare_v2(db, "UPDATE alerts SET current=0, cleared_ms=?2 WHERE key=?1 AND current=1;", -1, &st, NULL);
        sqlite3_bind_text(st, 1, key, (int)utf8_cut(key, OCW_MAX_ALERT_KEY), SQLITE_STATIC);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)now);
        sqlite3_step(st);
        sqlite3_finalize(st);
        return sqlite3_changes(db) ? alerts_summary(db) : NULL;
    }
    const char *msg = j->alert_message ? j->alert_message : "";
    sqlite3_prepare_v2(db, "UPDATE alerts SET message=?2, last_ms=?3, count=count+1 WHERE key=?1 AND current=1;",
                       -1, &st, NULL);
    sqlite3_bind_text(st, 1, key, (int)utf8_cut(key, OCW_MAX_ALERT_KEY), SQLITE_STATIC);
    sqlite3_bind_text(st, 2, msg, (int)utf8_cut(msg, OCW_MAX_ALERT_MESSAGE), SQLITE_STATIC);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)now);
    sqlite3_step(st);
    sqlite3_finalize(st);
    if (sqlite3_changes(db) == 0) {
        sqlite3_prepare_v2(db, "INSERT INTO alerts(key, message, first_ms, last_ms) VALUES(?1, ?2, ?3, ?3);",
                           -1, &st, NULL);
        sqlite3_bind_text(st, 1, key, (int)utf8_cut(key, OCW_MAX_ALERT_KEY), SQLITE_STATIC);
        sqlite3_bind_text(st, 2, msg, (int)utf8_cut(msg, OCW_MAX_ALERT_MESSAGE), SQLITE_STATIC);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)now);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    sqlite3_prepare_v2(db, "DELETE FROM alerts WHERE id IN (SELECT id FROM alerts WHERE current=0 "
                           "ORDER BY last_ms ASC, id ASC LIMIT max(0, (SELECT COUNT(*) FROM alerts) - ?1));",
                       -1, &st, NULL);
    sqlite3_bind_int(st, 1, ALERTS_KEEP);
    sqlite3_step(st);
    sqlite3_finalize(st);
    return alerts_summary(db);
}

/* The entries, newest first, for an owner or admin -- the role read now, so a
 * demotion takes effect at once. Read. */
ocd_dbres *ocd_dbw_process_alerts_list(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    uint8_t role = OCW_ROLE_MEMBER;
    if (!ocd_dbw_user_role(db, j->user_id, &role) || !ocd_role_can_manage_members(role)) {
        r->type = OCD_RES_ALERTS_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    r->type = OCD_RES_ALERTS;
    r->alert_rows = calloc(OCW_MAX_ALERTS, sizeof *r->alert_rows);
    if (!r->alert_rows) { r->type = OCD_RES_ALERTS_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT id, first_ms, last_ms, count, current, acked_ms IS NOT NULL, key, message "
                           "FROM alerts ORDER BY last_ms DESC, id DESC LIMIT ?1;", -1, &st, NULL);
    sqlite3_bind_int(st, 1, OCW_MAX_ALERTS);
    while (sqlite3_step(st) == SQLITE_ROW && r->n_alert_rows < OCW_MAX_ALERTS) {
        struct ocd_alert_row *a = &r->alert_rows[r->n_alert_rows++];
        a->id = (uint64_t)sqlite3_column_int64(st, 0);
        a->first_ms = (uint64_t)sqlite3_column_int64(st, 1);
        a->last_ms = (uint64_t)sqlite3_column_int64(st, 2);
        a->count = (uint32_t)sqlite3_column_int(st, 3);
        a->current = (uint8_t)sqlite3_column_int(st, 4);
        a->acked = (uint8_t)sqlite3_column_int(st, 5);
        const char *k = (const char *)sqlite3_column_text(st, 6), *m = (const char *)sqlite3_column_text(st, 7);
        snprintf(a->key, sizeof a->key, "%.*s", (int)utf8_cut(k ? k : "", OCW_MAX_ALERT_KEY), k ? k : "");
        snprintf(a->message, sizeof a->message, "%.*s", (int)utf8_cut(m ? m : "", OCW_MAX_ALERT_MESSAGE), m ? m : "");
    }
    sqlite3_finalize(st);
    return r;
}

/* Acknowledged by an owner or admin: one entry, or every one (0). Audited, and
 * every owner and admin connected is told the new counts. Write. */
ocd_dbres *ocd_dbw_process_alert_ack(sqlite3 *db, const ocd_job *j) {
    uint8_t role = OCW_ROLE_MEMBER;
    if (!ocd_dbw_user_role(db, j->user_id, &role) || !ocd_role_can_manage_members(role)) {
        ocd_dbres *r = calloc(1, sizeof *r);
        if (!r) return NULL;
        r->conn_id = j->conn_id;
        r->type = OCD_RES_ALERTS_ERR; r->err_code = OCW_ERR_FORBIDDEN;
        return r;
    }
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "UPDATE alerts SET acked_ms=?1, acked_by=?2 "
                           "WHERE acked_ms IS NULL AND (?3 = 0 OR id = ?3);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)j->alert_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
    int n = sqlite3_changes(db);
    if (n) {
        char detail[48];
        snprintf(detail, sizeof detail, "entries=%d", n);
        ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "alert.ack", j->user_id, j->alert_id, NULL, 1, detail);
    }
    return alerts_summary(db);
}

/* A demo workspace's sample content (AUTH.md §8.12), written once, at its
 * first start: what the demo is, in #general, and two more channels with a
 * little in each, by "OpenChime Demo" -- an account nobody signs in as (no
 * credential, removed), so nobody can edit its messages, and only a moderator
 * delete them. A workspace that has it already is left alone. */
ocd_dbres *ocd_dbw_process_seed_demo(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_OK;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE subject='demo:openchime';", -1, &st, NULL);
    int have = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    if (have) return r;

    const char *ws = j->ch_name && j->ch_name[0] ? j->ch_name : "this workspace";
    int wl = ocd_dbw_utf8_prefix_len(ws, 64);
    uint64_t now = dbw_now_ms();
    sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
    sqlite3_prepare_v2(db, "INSERT INTO users(subject, display_name, role, created_at_ms, disabled) "
                           "VALUES('demo:openchime', 'OpenChime Demo', 'member', ?, 1);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)now);
    int ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    uint64_t author = (uint64_t)sqlite3_last_insert_rowid(db);

    static const struct { const char *name, *topic, *descr; } CH[] = {
        { "general", "The public demo of OpenChime. Everything here is erased every night.",
          "This is a public demo: everyone who signs up can read and post here. It is reset every night "
          "at midnight UTC, and some things have daily limits so the demo stays usable for everyone." },
        { "random", "Anything at all.", "Say hello, try a reaction, start a thread." },
        { "feedback", "Tell us what you think.", "What worked, what didn't, what you would want. We read it." },
    };
    uint64_t cid[3] = { OCD_DEFAULT_CHANNEL, 0, 0 };
    for (int i = 0; ok && i < 3; i++) {
        if (i == 0)
            sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO channels(id,kind,name,is_public,created_at_ms) "
                                   "VALUES(1,'channel','general',1,?);", -1, &st, NULL);
        else
            sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO channels(kind,name,is_public,created_at_ms) "
                                   "VALUES('channel',?,1,?);", -1, &st, NULL);
        if (i == 0) sqlite3_bind_int64(st, 1, (sqlite3_int64)now);
        else { sqlite3_bind_text(st, 1, CH[i].name, -1, SQLITE_STATIC); sqlite3_bind_int64(st, 2, (sqlite3_int64)now); }
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
        sqlite3_prepare_v2(db, "SELECT id FROM channels WHERE kind='channel' AND name=?;", -1, &st, NULL);
        sqlite3_bind_text(st, 1, CH[i].name, -1, SQLITE_STATIC);
        if (ok && sqlite3_step(st) == SQLITE_ROW) cid[i] = (uint64_t)sqlite3_column_int64(st, 0);
        else ok = 0;
        sqlite3_finalize(st);
        sqlite3_prepare_v2(db, "UPDATE channels SET topic=?, description=? WHERE id=?;", -1, &st, NULL);
        sqlite3_bind_text(st, 1, CH[i].topic, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, CH[i].descr, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)cid[i]);
        if (ok) ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
    }
    char welcome[512];
    snprintf(welcome, sizeof welcome,
             "Welcome to %.*s, the public demo of OpenChime. Post, react, start a thread, share a file "
             "or start a call: everything works, within a few daily limits. Anyone who signs up sees what "
             "you write here, and it is all erased every night.", wl, ws);
    const struct { int ch; const char *body; } MSG[] = {
        { 0, welcome },
        { 0, "Try the read-aloud and voice input from the composer, and the summary of a channel from its menu." },
        { 0, "Please be kind: this is a shared space, and the people here are trying it out like you." },
        { 1, "This is #random. Anything goes, within reason." },
        { 2, "What did you like, and what was missing? Say so here." },
    };
    for (size_t i = 0; ok && i < sizeof MSG / sizeof *MSG; i++) {
        sqlite3_prepare_v2(db, "INSERT INTO messages(channel_id, author_id, body, created_at_ms) VALUES(?,?,?,?);",
                           -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cid[MSG[i].ch]);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)author);
        sqlite3_bind_text(st, 3, MSG[i].body, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)(now - (sizeof MSG / sizeof *MSG - i) * 60000u));
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
    }
    sqlite3_exec(db, ok ? "COMMIT;" : "ROLLBACK;", NULL, NULL, NULL);
    if (!ok) return r;                    /* channel_id 0: not written */
    r->channel_id = OCD_DEFAULT_CHANNEL;   /* written now */
    return r;
}

/* Load the persisted TLS identity (ARCH-66b); result cert_pem/key_pem are NULL
 * when none is stored yet (first run). */
ocd_dbres *ocd_dbw_process_load_identity(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_IDENTITY;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT cert_pem, key_pem FROM ident.server_identity WHERE id=1;", -1, &st, NULL);
    if (sqlite3_step(st) == SQLITE_ROW) {
        r->cert_pem = strdup((const char *)sqlite3_column_text(st, 0));
        r->key_pem  = strdup((const char *)sqlite3_column_text(st, 1));
    }
    sqlite3_finalize(st);
    return r;
}

static char *col_dup(sqlite3_stmt *st, int i) {
    const unsigned char *t = sqlite3_column_text(st, i);
    return t ? strdup((const char *)t) : NULL;
}

/* The kept ACME account and CA-issued certificate (migration 0049). */
ocd_dbres *ocd_dbw_process_load_tls_state(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_TLS_STATE;
    ocd_tls_state *s = r->tls_state = calloc(1, sizeof *s);
    if (!s) return r;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT directory_url, account_key_pem, account_url FROM ident.acme_account WHERE id=1;", -1, &st, NULL);
    if (sqlite3_step(st) == SQLITE_ROW) {
        s->acme_directory = col_dup(st, 0); s->acme_key_pem = col_dup(st, 1); s->acme_url = col_dup(st, 2);
    }
    sqlite3_finalize(st); st = NULL;
    sqlite3_prepare_v2(db, "SELECT source, names, chain_pem, key_pem, issued_at_ms, not_after_ms "
                           "FROM ident.tls_certificate WHERE id=1;", -1, &st, NULL);
    if (sqlite3_step(st) == SQLITE_ROW) {
        s->source = col_dup(st, 0); s->names = col_dup(st, 1); s->chain_pem = col_dup(st, 2); s->key_pem = col_dup(st, 3);
        s->issued_ms = (uint64_t)sqlite3_column_int64(st, 4); s->not_after_ms = (uint64_t)sqlite3_column_int64(st, 5);
    }
    sqlite3_finalize(st);
    return r;
}

/* Keep what was obtained; nothing is answered (a background worker's write). */
ocd_dbres *ocd_dbw_process_store_tls(sqlite3 *db, const ocd_job *j) {
    const ocd_tls_state *s = j->tls_state;
    if (!s) return NULL;
    sqlite3_stmt *st = NULL;
    if (j->type == OCD_JOB_STORE_ACME_ACCOUNT) {
        sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO ident.acme_account(id,directory_url,account_key_pem,account_url,created_at_ms) "
                               "VALUES(1,?,?,?,?);", -1, &st, NULL);
        sqlite3_bind_text(st, 1, s->acme_directory ? s->acme_directory : "", -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, s->acme_key_pem ? s->acme_key_pem : "", -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 3, s->acme_url ? s->acme_url : "", -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
    } else {
        sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO ident.tls_certificate(id,source,names,chain_pem,key_pem,issued_at_ms,not_after_ms) "
                               "VALUES(1,?,?,?,?,?,?);", -1, &st, NULL);
        sqlite3_bind_text(st, 1, s->source ? s->source : "", -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, s->names ? s->names : "", -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 3, s->chain_pem ? s->chain_pem : "", -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 4, s->key_pem ? s->key_pem : "", -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)s->issued_ms);
        sqlite3_bind_int64(st, 6, (sqlite3_int64)s->not_after_ms);
    }
    if (sqlite3_step(st) != SQLITE_DONE)
        fprintf(stderr, "openchimed: could not keep the TLS certificate: %s\n", sqlite3_errmsg(db));
    sqlite3_finalize(st);
    return NULL;
}

/* Persist the TLS identity so a database restored onto a new box keeps the same
 * trusted certificate. */
ocd_dbres *ocd_dbw_process_store_identity(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT OR REPLACE INTO ident.server_identity(id,cert_pem,key_pem,created_at_ms) "
        "VALUES(1,?,?,?);", -1, &st, NULL);
    sqlite3_bind_text(st, 1, j->cert_pem ? j->cert_pem : "", -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, j->key_pem ? j->key_pem : "", -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc == SQLITE_DONE) r->type = OCD_RES_OK;
    else { r->err_code = OCW_ERR_INTERNAL; }
    return r;
}

/* Load the persisted enrollment identity (ARCH-84); enroll_present=0 when
 * none is stored yet (first run). */
ocd_dbres *ocd_dbw_process_load_enrollment(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_ENROLLMENT;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT privkey_pem, audience, state FROM ident.enrollment WHERE id=1;", -1, &st, NULL);
    if (sqlite3_step(st) == SQLITE_ROW) {
        r->enroll_privkey  = strdup((const char *)sqlite3_column_text(st, 0));
        r->enroll_audience = strdup((const char *)sqlite3_column_text(st, 1));
        const char *state  = (const char *)sqlite3_column_text(st, 2);
        r->enroll_active   = (state && strcmp(state, "active") == 0);
        r->enroll_present  = 1;
    }
    sqlite3_finalize(st);
    return r;
}

/* Persist the enrollment keypair + audience + state (ARCH-84). */
ocd_dbres *ocd_dbw_process_store_enrollment(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT OR REPLACE INTO ident.enrollment(id,privkey_pem,audience,state,activated_at_ms,created_at_ms) "
        "VALUES(1,?,?,?,?,?);", -1, &st, NULL);
    sqlite3_bind_text(st, 1, j->enroll_privkey  ? j->enroll_privkey  : "", -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, j->enroll_audience ? j->enroll_audience : "", -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, j->enroll_active ? "active" : "pending", -1, SQLITE_STATIC);
    if (j->enroll_active) sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
    else sqlite3_bind_null(st, 4);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)dbw_now_ms());
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (j->enroll_quiet) { free(r); return NULL; }   /* push_result_done queues nothing for NULL */
    if (rc == SQLITE_DONE) r->type = OCD_RES_OK;
    else { r->err_code = OCW_ERR_INTERNAL; }
    return r;
}

/* Storage usage for an owner/admin (REQ-214). The authorization check happens on
 * the net thread before this job is submitted; here we only gather. The
 * reclamation counts come from the attachments table's reclaim_reason
 * (migration 0015), which is what makes eviction auditable after the fact
 * without keeping a second, ever-growing log. */
ocd_dbres *ocd_dbw_process_storage_status(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_STORAGE_STATUS;
    r->conn_id = j->conn_id;

    /* Authorization on the CURRENT role, read here rather than trusted from the
     * connection, so a demotion mid-session takes effect at once. */
    uint8_t role = OCW_ROLE_MEMBER;
    if (!ocd_dbw_user_role(db, j->user_id, &role) || !ocd_role_can_manage_members(role)) {
        r->type = OCD_RES_STORAGE_ERR;
        r->err_code = OCW_ERR_FORBIDDEN;
        return r;
    }

    sqlite3_stmt *st = NULL;
    /* Live attachments: those whose bytes are still present. */
    if (sqlite3_prepare_v2(db,
            "SELECT COUNT(*), COALESCE(SUM(size),0) FROM attachments "
            "WHERE reclaimed_at_ms = 0;", -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) {
            r->st_attach_count = (uint64_t)sqlite3_column_int64(st, 0);
            r->st_attach_bytes = (uint64_t)sqlite3_column_int64(st, 1);
        }
        sqlite3_finalize(st);
    }
    st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT reclaim_reason, COUNT(*), MAX(reclaimed_at_ms) FROM attachments "
            "WHERE reclaimed_at_ms > 0 GROUP BY reclaim_reason;", -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            uint64_t n = (uint64_t)sqlite3_column_int64(st, 1);
            uint64_t last = (uint64_t)sqlite3_column_int64(st, 2);
            switch (sqlite3_column_int(st, 0)) {
            case OCD_RECLAIM_ORPHAN:  r->st_rec_orphan  = n; break;
            case OCD_RECLAIM_EXPIRED: r->st_rec_expired = n; break;
            case OCD_RECLAIM_EVICTED: r->st_rec_evicted = n; break;
            default: break;
            }
            if (last > r->st_last_reclaim_ms) r->st_last_reclaim_ms = last;
        }
        sqlite3_finalize(st);
    }
    return r;
}

/* Days since the epoch from a civil date, and back (H. Hinnant's algorithms),
 * for the ISO weeks of the usage figures. */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static int64_t year_of_day(int64_t z) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    return (int64_t)yoe + era * 400 + (m <= 2);
}

/* The ISO week a day falls in, as yyyyww, and the Monday it starts on: the week
 * belongs to the year its Thursday is in (ISO 8601). Day 0, 1970-01-01, was a
 * Thursday. */
uint32_t ocd_usage_iso_week(uint32_t day, uint32_t *monday) {
    int64_t d = (int64_t)day;
    int64_t wd = ((d + 3) % 7 + 7) % 7;              /* Monday 0 .. Sunday 6 */
    int64_t thu = d - wd + 3;
    int64_t y = year_of_day(thu);
    int64_t week = (thu - days_from_civil(y, 1, 1)) / 7 + 1;
    if (monday) *monday = (uint32_t)(d - wd);
    return (uint32_t)(y * 100 + week);
}

/* The workspace's usage for an owner or admin (REQ-043): active members per day
 * and per ISO week, messages posted per day (the workspace's own messages and
 * the call events the daemon writes not counted), and the ten busiest channels -- all counted, nothing anyone wrote
 * read. A private channel's name goes only to someone who is in it. Authorized
 * on the CURRENT role, like the storage report. */
ocd_dbres *ocd_dbw_process_usage(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_USAGE;
    r->conn_id = j->conn_id;
    uint8_t role = OCW_ROLE_MEMBER;
    if (!ocd_dbw_user_role(db, j->user_id, &role) || !ocd_role_can_manage_members(role)) {
        r->type = OCD_RES_USAGE_ERR;
        r->err_code = OCW_ERR_FORBIDDEN;
        return r;
    }
    ocd_usage_report *u = calloc(1, sizeof *u);
    if (!u) { r->type = OCD_RES_USAGE_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }
    r->usage = u;
    uint16_t days = j->usage_days;
    if (days < 1) days = 1;
    if (days > OCW_USAGE_MAX_DAYS) days = OCW_USAGE_MAX_DAYS;
    const uint32_t today = (uint32_t)(dbw_now_ms() / 86400000ull);
    const uint32_t first = today - (uint32_t)days + 1;
    u->days = days;
    u->n_days = days;
    for (uint16_t i = 0; i < days; i++) u->day[i].day = first + i;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT day, COUNT(*) FROM user_active_days WHERE day BETWEEN ?1 AND ?2 GROUP BY day;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, first);
        sqlite3_bind_int64(st, 2, today);
        while (sqlite3_step(st) == SQLITE_ROW) {
            int64_t d = sqlite3_column_int64(st, 0);
            if (d >= first && d <= today) u->day[d - first].active = (uint32_t)sqlite3_column_int64(st, 1);
        }
        sqlite3_finalize(st);
    }
    st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT m.created_at_ms / 86400000, COUNT(*) FROM messages m JOIN users u ON u.id = m.author_id"
            " WHERE m.created_at_ms >= ?1 AND m.created_at_ms < ?2 AND u.is_system = 0 AND m.kind = 0"
            " GROUP BY m.created_at_ms / 86400000;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)first * 86400000);
        sqlite3_bind_int64(st, 2, ((sqlite3_int64)today + 1) * 86400000);
        while (sqlite3_step(st) == SQLITE_ROW) {
            int64_t d = sqlite3_column_int64(st, 0);
            if (d >= first && d <= today) u->day[d - first].messages = (uint32_t)sqlite3_column_int64(st, 1);
        }
        sqlite3_finalize(st);
    }
    /* Each ISO week the period touches, its members counted once, over the days
     * of it inside the period. */
    st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(DISTINCT user_id) FROM user_active_days WHERE day BETWEEN ?1 AND ?2;",
                           -1, &st, NULL) == SQLITE_OK) {
        uint32_t d = first;
        while (d <= today && u->n_weeks < OCW_USAGE_MAX_WEEKS) {
            uint32_t monday = 0, wk = ocd_usage_iso_week(d, &monday);
            uint32_t end = monday + 6 < today ? monday + 6 : today;
            sqlite3_bind_int64(st, 1, d);
            sqlite3_bind_int64(st, 2, end);
            uint32_t n = sqlite3_step(st) == SQLITE_ROW ? (uint32_t)sqlite3_column_int64(st, 0) : 0;
            sqlite3_reset(st);
            u->week[u->n_weeks++] = (ocw_usage_week){ wk, n };
            d = end + 1;
        }
        sqlite3_finalize(st);
    }
    /* The busiest channels: channels only, never a DM, by messages in the period. */
    st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT c.id, COALESCE(c.name, ''), c.is_public, COUNT(*) AS n,"
            "  EXISTS (SELECT 1 FROM channel_members cm WHERE cm.channel_id = c.id AND cm.user_id = ?3)"
            " FROM messages m JOIN channels c ON c.id = m.channel_id JOIN users u ON u.id = m.author_id"
            " WHERE c.kind = 'channel' AND m.created_at_ms >= ?1 AND m.created_at_ms < ?2 AND u.is_system = 0"
            "   AND m.kind = 0"
            " GROUP BY c.id ORDER BY n DESC, c.id LIMIT ?4;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)first * 86400000);
        sqlite3_bind_int64(st, 2, ((sqlite3_int64)today + 1) * 86400000);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
        sqlite3_bind_int(st, 4, OCW_USAGE_TOP_CHANNELS);
        while (sqlite3_step(st) == SQLITE_ROW && u->n_channels < OCW_USAGE_TOP_CHANNELS) {
            uint16_t k = u->n_channels++;
            int is_public = sqlite3_column_int(st, 2), member = sqlite3_column_int(st, 4);
            u->ch_id[k] = (uint64_t)sqlite3_column_int64(st, 0);
            u->ch_messages[k] = (uint32_t)sqlite3_column_int64(st, 3);
            u->ch_private[k] = (uint8_t)!is_public;
            if (is_public || member)
                snprintf(u->ch_name[k], sizeof u->ch_name[k], "%s", (const char *)sqlite3_column_text(st, 1));
        }
        sqlite3_finalize(st);
    }
    return r;
}

/* Read a page of the audit log, newest first (REQ-251). Paging is by
 * `audit_before_ms` rather than an offset so a page boundary stays stable while
 * new entries arrive. Authorization is on the CURRENT role, like the storage
 * report, so a demotion takes effect mid-session. */
ocd_dbres *ocd_dbw_process_audit_query(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_AUDIT_PAGE;
    r->conn_id = j->conn_id;

    uint8_t role = OCW_ROLE_MEMBER;
    if (!ocd_dbw_user_role(db, j->user_id, &role) || !ocd_role_can_manage_members(role)) {
        r->type = OCD_RES_AUDIT_ERR;
        r->err_code = OCW_ERR_FORBIDDEN;
        return r;
    }

    uint32_t lim = j->audit_limit ? j->audit_limit : 50;
    if (lim > 200) lim = 200;
    r->audit = calloc(lim, sizeof *r->audit);
    if (!r->audit) { r->type = OCD_RES_AUDIT_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT at_ms, family, action, actor_id, actor_name, target_id, target,"
            " outcome, detail, channel_id FROM audit_log "
            "WHERE (?1 = 0 OR at_ms < ?1) AND (?3 = 0 OR family = ?3) AND (?4 = 0 OR actor_id = ?4)"
            "  AND (?5 = '' OR action = ?5) "
            "ORDER BY at_ms DESC, id DESC LIMIT ?2;",
            -1, &st, NULL) != SQLITE_OK) {
        r->type = OCD_RES_AUDIT_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->audit_before_ms);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)lim);
    /* The filters (PROTOCOL.md AUDIT_QUERY): applied here, so a page holds
     * only matching rows however sparse they are in recent history. */
    sqlite3_bind_int(st, 3, j->audit_family);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)j->audit_actor);
    sqlite3_bind_text(st, 5, j->body ? (const char *)j->body : "", j->body ? (int)j->body_len : 0, SQLITE_TRANSIENT);
    while (sqlite3_step(st) == SQLITE_ROW && r->n_audit < lim) {
        ocd_audit_row *a = &r->audit[r->n_audit];
        a->at_ms     = (uint64_t)sqlite3_column_int64(st, 0);
        a->family    = (uint8_t)sqlite3_column_int(st, 1);
        const char *v;
        v = (const char *)sqlite3_column_text(st, 2); a->action     = v ? strdup(v) : NULL;
        a->actor_id  = (uint64_t)sqlite3_column_int64(st, 3);
        v = (const char *)sqlite3_column_text(st, 4); a->actor_name = v ? strdup(v) : NULL;
        a->target_id = (uint64_t)sqlite3_column_int64(st, 5);
        v = (const char *)sqlite3_column_text(st, 6); a->target     = v ? strdup(v) : NULL;
        a->outcome   = (uint8_t)sqlite3_column_int(st, 7);
        v = (const char *)sqlite3_column_text(st, 8); a->detail     = v ? strdup(v) : NULL;
        a->channel_id = (uint64_t)sqlite3_column_int64(st, 9);   /* NULL reads 0 */
        r->n_audit++;
    }
    sqlite3_finalize(st);
    return r;
}
