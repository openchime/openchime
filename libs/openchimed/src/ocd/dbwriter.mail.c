/*
 * Mail into the workspace, on the writer (docs/details/EMAIL.md §10): a channel's
 * and a person's address, made, renewed and turned off; the posts mail makes; and
 * conversations by email with somebody outside (REQ-414), whose messages go out
 * through the outbox.
 */
#include "ocd/dbwriter.priv.h"
#include "ocd/auth.h"
#include "ocd/emailmsg.h"
#include "ocd/mailaddr.h"

#include <ctype.h>

#define GRACE_MS 86400000ull            /* an address renewed is still good for a day */
#define EXTERNAL_MAX      20            /* conversations one person has started */
#define EXTERNAL_PER_DAY  50            /* emails one person's messages make in a day */

static sqlite3_stmt *prep(sqlite3 *db, const char *sql) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); return NULL; }
    return st;
}
static int64_t num(sqlite3 *db, const char *sql, int64_t a, int64_t b) {
    sqlite3_stmt *st = prep(db, sql);
    int64_t v = 0;
    if (!st) return 0;
    if (sqlite3_bind_parameter_count(st) >= 1) sqlite3_bind_int64(st, 1, a);
    if (sqlite3_bind_parameter_count(st) >= 2) sqlite3_bind_int64(st, 2, b);
    if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return v;
}
static int run(sqlite3 *db, const char *sql, int64_t a, int64_t b, int64_t c) {
    sqlite3_stmt *st = prep(db, sql);
    if (!st) return -1;
    const int64_t v[3] = { a, b, c };
    for (int i = 0; i < 3 && i < sqlite3_bind_parameter_count(st); i++) sqlite3_bind_int64(st, i + 1, v[i]);
    int rc = sqlite3_step(st) == SQLITE_DONE ? 0 : -1;
    sqlite3_finalize(st);
    return rc;
}

/* --- addresses (REQ-177, REQ-409, REQ-411) ------------------------------------------------------ */

/* A new address of `kind` for the channel or the person: its token in `token`. 0, or -1. */
static int make(sqlite3 *db, int kind, uint64_t channel, uint64_t user, uint64_t by, int policy, const char *allow, char token[OCD_MAIL_TOKEN_LEN + 1]) {
    uint8_t nonce[OCD_MAIL_NONCE_LEN], hash[32];
    if (ocd_rand_bytes(nonce, sizeof nonce) != 0 || ocd_mailaddr_token(nonce, token) != 0) return -1;
    ocd_mailaddr_hash(token, hash);
    sqlite3_stmt *st = prep(db, "INSERT INTO mail_addresses(kind, channel_id, user_id, nonce, token_hash, policy, allow, created_by, created_at_ms) "
                                "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9);");
    if (!st) return -1;
    sqlite3_bind_int(st, 1, kind);
    if (channel) sqlite3_bind_int64(st, 2, (sqlite3_int64)channel);
    if (user) sqlite3_bind_int64(st, 3, (sqlite3_int64)user);
    sqlite3_bind_blob(st, 4, nonce, sizeof nonce, SQLITE_STATIC);
    sqlite3_bind_blob(st, 5, hash, sizeof hash, SQLITE_STATIC);
    sqlite3_bind_int(st, 6, policy);
    sqlite3_bind_text(st, 7, allow ? allow : "", -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 8, (sqlite3_int64)by);
    sqlite3_bind_int64(st, 9, (sqlite3_int64)dbw_now_ms());
    int rc = sqlite3_step(st) == SQLITE_DONE ? 0 : -1;
    sqlite3_finalize(st);
    return rc;
}

/* A list of who may write, as it is kept: addresses and "@domain"s, ", " between.
 * 0, or -1 when one of them is neither. */
static int list_of(const char *in, char *out, size_t cap) {
    char buf[OCW_MAIL_ALLOW_MAX + 1], *save = NULL;
    size_t o = 0;
    out[0] = '\0';
    if (strlen(in) > OCW_MAIL_ALLOW_MAX) return -1;
    snprintf(buf, sizeof buf, "%s", in);
    for (char *a = strtok_r(buf, ", \n\t;", &save); a; a = strtok_r(NULL, ", \n\t;", &save)) {
        char probe[300];
        snprintf(probe, sizeof probe, "%s%s", a[0] == '@' ? "x" : "", a);
        if (!ocd_email_address_ok(probe)) return -1;
        int n = snprintf(out + o, cap - o, "%s%s", o ? ", " : "", a);
        if (n < 0 || (size_t)n >= cap - o) return -1;
        o += (size_t)n;
    }
    return 0;
}

/* The address that stands for the channel, or for `uid` when `cid` is 0, into the result. */
static void show(sqlite3 *db, uint64_t cid, uint64_t uid, ocd_dbres *r) {
    r->type = OCD_RES_MAIL_ADDRESS;
    r->channel_id = cid;
    r->mail_policy = cid ? OCD_MAIL_FROM_ANYONE : OCD_MAIL_FROM_ME;
    sqlite3_stmt *st = prep(db, cid ? "SELECT nonce, policy, allow FROM mail_addresses WHERE kind=0 AND channel_id=?1 AND retired_at_ms=0 ORDER BY id DESC LIMIT 1;"
                                    : "SELECT nonce, policy, allow FROM mail_addresses WHERE kind=1 AND user_id=?1 AND retired_at_ms=0 ORDER BY id DESC LIMIT 1;");
    if (!st) return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)(cid ? cid : uid));
    if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_bytes(st, 0) == OCD_MAIL_NONCE_LEN) {
        char token[OCD_MAIL_TOKEN_LEN + 1];
        if (ocd_mailaddr_token(sqlite3_column_blob(st, 0), token) == 0) ocd_mailaddr_write(token, r->mail_address, sizeof r->mail_address);
        r->mail_on = 1;
        r->mail_policy = (uint8_t)sqlite3_column_int(st, 1);
        const char *a = (const char *)sqlite3_column_text(st, 2);
        r->mail_allow = strdup(a ? a : "");
    }
    sqlite3_finalize(st);
}

ocd_dbres *ocd_dbw_process_mail_address(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    const uint64_t cid = j->channel_id, uid = j->user_id;
    const int kind = cid ? OCD_MAIL_KIND_CHANNEL : OCD_MAIL_KIND_PERSON;
    char allow[OCW_MAIL_ALLOW_MAX + 1] = "", token[OCD_MAIL_TOKEN_LEN + 1];
    r->conn_id = j->conn_id;
    r->user_id = uid;
    r->type = OCD_RES_CHANNEL_ERR;
    r->channel_id = cid;
    if (ocd_dbw_user_not_person(db, uid)) { r->err_code = OCW_ERR_FORBIDDEN; return r; }
    if (cid) {
        /* A channel's, its managers' to see: whoever has it can post there. */
        char ck[16] = "";
        sqlite3_stmt *st = prep(db, "SELECT kind FROM channels WHERE id=?1;");
        if (st) { sqlite3_bind_int64(st, 1, (sqlite3_int64)cid); if (sqlite3_step(st) == SQLITE_ROW) snprintf(ck, sizeof ck, "%s", (const char *)sqlite3_column_text(st, 0)); sqlite3_finalize(st); }
        if (strcmp(ck, "channel") != 0 || !ocd_dbw_channel_read_access(db, cid, uid)) { r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r; }
        if (!ocd_dbw_may_manage_channel(db, cid, uid)) { r->err_code = OCW_ERR_FORBIDDEN; return r; }
        if (j->mail_op != OCW_MAIL_SHOW && j->mail_op != OCW_MAIL_OFF && ocd_dbw_channel_is_archived(db, cid)) { r->err_code = OCW_ERR_CHANNEL_ARCHIVED; return r; }
        if (num(db, "SELECT COUNT(*) FROM external_conversations WHERE channel_id=?1;", (int64_t)cid, 0)) { r->err_code = OCW_ERR_FORBIDDEN; return r; }
    }
    if (j->mail_op == OCW_MAIL_SHOW) { show(db, cid, uid, r); return r; }
    int policy = j->mail_policy, good = cid ? policy <= OCD_MAIL_FROM_LIST : policy == OCD_MAIL_FROM_ANYONE || policy == OCD_MAIL_FROM_ME;
    if (j->mail_op != OCW_MAIL_OFF && (!good || list_of(j->mail_allow ? j->mail_allow : "", allow, sizeof allow) != 0 || (policy == OCD_MAIL_FROM_LIST && !allow[0]))) {
        r->err_code = OCW_ERR_MALFORMED_FRAME; return r;
    }
    const int64_t now = (int64_t)dbw_now_ms(), who = (int64_t)(cid ? cid : uid);
    const char *what = NULL;
    int ok = 1, on = num(db, cid ? "SELECT COUNT(*) FROM mail_addresses WHERE kind=0 AND channel_id=?1 AND retired_at_ms=0;"
                                 : "SELECT COUNT(*) FROM mail_addresses WHERE kind=1 AND user_id=?1 AND retired_at_ms=0;", who, 0) > 0;
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    if (j->mail_op == OCW_MAIL_OFF || j->mail_op == OCW_MAIL_RENEW)
        /* Off stops it now, and one renewed a day ago with it; renewed, the one before has a day. */
        ok = run(db, cid ? "UPDATE mail_addresses SET retired_at_ms=?2 WHERE kind=0 AND channel_id=?1 AND (retired_at_ms=0 OR (?3=1 AND retired_at_ms>?2));"
                         : "UPDATE mail_addresses SET retired_at_ms=?2 WHERE kind=1 AND user_id=?1 AND (retired_at_ms=0 OR (?3=1 AND retired_at_ms>?2));",
                 who, j->mail_op == OCW_MAIL_OFF ? now : now + (int64_t)GRACE_MS, j->mail_op == OCW_MAIL_OFF) == 0;
    if (ok && (j->mail_op == OCW_MAIL_RENEW || (j->mail_op == OCW_MAIL_ON && !on))) {
        ok = make(db, kind, cid, cid ? 0 : uid, uid, policy, allow, token) == 0;
        what = j->mail_op == OCW_MAIL_RENEW ? "renewed" : "on";
    } else if (ok && j->mail_op == OCW_MAIL_ON) {
        sqlite3_stmt *st = prep(db, cid ? "UPDATE mail_addresses SET policy=?2, allow=?3 WHERE kind=0 AND channel_id=?1 AND retired_at_ms=0;"
                                        : "UPDATE mail_addresses SET policy=?2, allow=?3 WHERE kind=1 AND user_id=?1 AND retired_at_ms=0;");
        ok = st != NULL;
        if (st) {
            sqlite3_bind_int64(st, 1, who);
            sqlite3_bind_int(st, 2, policy);
            sqlite3_bind_text(st, 3, allow, -1, SQLITE_STATIC);
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
        }
        what = "senders";
    } else if (j->mail_op == OCW_MAIL_OFF) what = "off";
    if (!ok) { sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL); r->err_code = OCW_ERR_INTERNAL; return r; }
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, cid ? "channel.email" : "user.email_address", uid, cid, NULL, 1, what);
    show(db, cid, uid, r);
    return r;
}

/* --- a conversation with somebody outside (REQ-414) ------------------------------------------------- */

ocd_dbres *ocd_dbw_process_mail_open(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    char to[OCD_EMAIL_ADDRESS_MAX] = "", name[OCW_MAX_CHANNEL_NAME + 1], token[OCD_MAIL_TOKEN_LEN + 1];
    r->conn_id = j->conn_id;
    r->type = OCD_RES_CHANNEL_ERR;
    for (size_t i = 0; j->email && j->email[i] && i + 1 < sizeof to; i++) { to[i] = (char)tolower((unsigned char)j->email[i]); to[i + 1] = '\0'; }
    if (!ocd_email_address_ok(to) || !j->email || strlen(j->email) >= sizeof to) { r->err_code = OCW_ERR_MALFORMED_FRAME; return r; }
    if (!ocd_config_get()->mail.external || ocd_config_get()->email.provider == OCD_EMAIL_NONE || ocd_dbw_user_not_person(db, j->user_id)) { r->err_code = OCW_ERR_FORBIDDEN; return r; }
    /* With no way for an answer to come back, there is no conversation. */
    char probe[300];
    if (ocd_mailaddr_write("x", probe, sizeof probe) != 0) { r->err_code = OCW_ERR_FORBIDDEN; return r; }
    uint64_t cid = 0;
    sqlite3_stmt *st = prep(db, "SELECT e.channel_id FROM external_conversations e JOIN channels c ON c.id=e.channel_id "
                                "WHERE e.address=?1 AND e.started_by=?2 AND c.archived_at_ms IS NULL ORDER BY e.channel_id DESC LIMIT 1;");
    if (st) {
        sqlite3_bind_text(st, 1, to, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
        if (sqlite3_step(st) == SQLITE_ROW) cid = (uint64_t)sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    if (!cid) {
        if (num(db, "SELECT COUNT(*) FROM external_conversations e JOIN channels c ON c.id=e.channel_id WHERE e.started_by=?1 AND c.archived_at_ms IS NULL;",
                (int64_t)j->user_id, 0) >= EXTERNAL_MAX) { r->err_code = OCW_ERR_SEND_RATE_LIMITED; return r; }
        /* A private channel like any other, named for who it is with. */
        char base[40];
        size_t n = 0;
        for (const char *p = to; *p && *p != '@' && n < 30; p++) if (isalnum((unsigned char)*p) || *p == '-') base[n++] = *p; else if (n && base[n - 1] != '-') base[n++] = '-';
        while (n && base[n - 1] == '-') n--;
        base[n] = '\0';
        ocd_dbres *c = NULL;
        ocd_job *cj = ocd_job_new(OCD_JOB_CREATE_CHANNEL, 0);
        char topic[OCD_EMAIL_ADDRESS_MAX + 16];
        snprintf(topic, sizeof topic, "Email with %s", to);
        if (!cj) { r->err_code = OCW_ERR_INTERNAL; return r; }
        cj->user_id = j->user_id;
        cj->ch_topic = strdup(topic);
        for (int k = 1; k < 100 && !cid; k++) {
            if (k == 1) snprintf(name, sizeof name, "email-%s", base[0] ? base : "guest"); else snprintf(name, sizeof name, "email-%s-%d", base[0] ? base : "guest", k);
            free(cj->ch_name);
            cj->ch_name = strdup(name);
            c = ocd_dbw_process_create_channel(db, cj);
            if (c && c->type == OCD_RES_CHANNEL_INFO) cid = c->channel_id;
            else if (!c || c->err_code != OCW_ERR_CHANNEL_EXISTS) k = 100;
            if (c && !cid) r->err_code = c->err_code;
            ocd_dbres_free(c);
        }
        ocd_job_free(cj);
        if (!cid) { if (!r->err_code) r->err_code = OCW_ERR_INTERNAL; return r; }
        int ok = make(db, OCD_MAIL_KIND_REPLY, cid, 0, j->user_id, OCD_MAIL_FROM_ANYONE, "", token) == 0;
        if (ok && (st = prep(db, "INSERT INTO external_conversations(channel_id, address, started_by, created_at_ms) VALUES(?1, ?2, ?3, ?4);"))) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
            sqlite3_bind_text(st, 2, to, -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
        }
        if (!ok) { run(db, "DELETE FROM channels WHERE id=?1;", (int64_t)cid, 0, 0); r->err_code = OCW_ERR_INTERNAL; return r; }
        ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "channel.email_outside", j->user_id, cid, NULL, 1, to);
    }
    r->type = OCD_RES_CHANNEL_INFO;
    ocd_dbw_load_channel_info(db, cid, j->user_id, r);
    return r;
}

int ocd_dbw_external_of(sqlite3 *db, uint64_t channel_id, char *address, size_t cap) {
    sqlite3_stmt *st = prep(db, "SELECT address FROM external_conversations WHERE channel_id=?1;");
    int is = 0;
    if (cap) address[0] = '\0';
    if (!st) return 0;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    if (sqlite3_step(st) == SQLITE_ROW) { is = 1; snprintf(address, cap, "%s", (const char *)sqlite3_column_text(st, 0)); }
    sqlite3_finalize(st);
    return is;
}

int ocd_dbw_external_may(sqlite3 *db, uint64_t channel_id, uint64_t user_id) {
    char to[OCD_EMAIL_ADDRESS_MAX];
    if (!ocd_dbw_external_of(db, channel_id, to, sizeof to)) return 1;
    return num(db, "SELECT COUNT(*) FROM email_outbox WHERE kind='" OCD_EMAIL_EXTERNAL "' AND user_id=?1 AND created_at_ms>?2;",
               (int64_t)user_id, (int64_t)dbw_now_ms() - 86400000ll) < EXTERNAL_PER_DAY;
}

/* A message somebody here wrote in one: owed to the person outside, inside the
 * caller's transaction. Its text is in it, which no other email's is (REQ-369). */
int ocd_dbw_external_send(sqlite3 *db, uint64_t channel_id, uint64_t author_id, const void *body, size_t len) {
    char to[OCD_EMAIL_ADDRESS_MAX], token[OCD_MAIL_TOKEN_LEN + 1] = "", reply[300] = "";
    if (!ocd_dbw_external_of(db, channel_id, to, sizeof to)) return 0;
    sqlite3_stmt *st = prep(db, "SELECT nonce FROM mail_addresses WHERE kind=2 AND channel_id=?1 AND retired_at_ms=0 ORDER BY id DESC LIMIT 1;");
    if (st) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
        if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_bytes(st, 0) == OCD_MAIL_NONCE_LEN) ocd_mailaddr_token(sqlite3_column_blob(st, 0), token);
        sqlite3_finalize(st);
    }
    if (token[0]) ocd_mailaddr_write(token, reply, sizeof reply);
    char *text = strndup(body, len), *who = ocd_dbw_audit_name_of(db, author_id);
    ocd_email_buf b = { 0 };
    ocd_email_put(&b, "\"from\":");
    ocd_email_put_name(&b, who && who[0] ? who : "someone");
    ocd_email_put(&b, ",\"replyTo\":");
    ocd_email_put_name(&b, reply);
    ocd_email_put(&b, ",\"text\":");
    ocd_email_put_text(&b, text ? text : "");
    int owed = 0;
    if (!b.bad && text) {
        if (ocd_dbw_email_queue(db, OCD_EMAIL_EXTERNAL, NULL, author_id, to, b.p) == 0) owed = 1;
        else {
            char said[OCD_EMAIL_ADDRESS_MAX + 80];
            int n = snprintf(said, sizeof said, "Not emailed: %s takes no email from this workspace.", to);
            ocd_dbw_notice_post(db, channel_id, said, (size_t)n);
        }
    }
    free(b.p); free(text); free(who);
    return owed;
}

/* --- the posts ------------------------------------------------------------------------------------------ */

/* Who mail is posted by: one account of the workspace's, with no sign-in, shown on
 * each post under the sender's own name. Not its notices' sender, whose posts count
 * as read by everyone. */
static uint64_t poster(sqlite3 *db) {
    uint64_t id = (uint64_t)num(db, "SELECT id FROM users WHERE subject='system:email';", 0, 0);
    if (id) return id;
    run(db, "INSERT OR IGNORE INTO users(subject, display_name, role, created_at_ms, disabled) VALUES('system:email', 'Email', 'member', ?1, 1);", (int64_t)dbw_now_ms(), 0, 0);
    return (uint64_t)num(db, "SELECT id FROM users WHERE subject='system:email';", 0, 0);
}

ocd_dbres *ocd_dbw_process_mail_post(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    uint64_t cid = 0, owner = 0;
    int kind = 0;
    char name[400];
    r->type = OCD_RES_MAIL_REFUSED;
    r->mail_ticket = j->mail_ticket;
    r->mail_status = OCD_MAIL_NONE;
    /* Asked again here: it may have been turned off since the mail came. */
    sqlite3_stmt *st = prep(db, "SELECT kind, COALESCE(channel_id,0), COALESCE(user_id,0) FROM mail_addresses WHERE token_hash=?1 AND (retired_at_ms=0 OR retired_at_ms>?2);");
    if (!st) { r->mail_status = OCD_MAIL_RETRY; return r; }
    sqlite3_bind_blob(st, 1, j->mail_hash, sizeof j->mail_hash, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
    int found = sqlite3_step(st) == SQLITE_ROW;
    if (found) { kind = sqlite3_column_int(st, 0); cid = (uint64_t)sqlite3_column_int64(st, 1); owner = (uint64_t)sqlite3_column_int64(st, 2); }
    sqlite3_finalize(st);
    if (!found) return r;
    if (kind == OCD_MAIL_KIND_PERSON) {
        /* Their notes to self (REQ-055), made if they never had one. */
        ocd_job *dj = ocd_job_new(OCD_JOB_OPEN_DM, 0);
        ocd_dbres *d = NULL;
        if (dj) { dj->user_id = dj->target_user_id = owner; d = ocd_dbw_process_open_dm(db, dj); }
        if (d && d->type == OCD_RES_CHANNEL_INFO) cid = d->channel_id;
        ocd_dbres_free(d);
        ocd_job_free(dj);
    }
    if (!cid || ocd_dbw_channel_is_archived(db, cid)) return r;
    uint64_t by = poster(db), ts = dbw_now_ms(), mid = 0;
    r->mail_status = OCD_MAIL_RETRY;
    /* A reply says whose address it came from, beside the name they gave. */
    if (kind == OCD_MAIL_KIND_REPLY && strcmp(j->mail_name, j->mail_from) != 0) snprintf(name, sizeof name, "%.120s (%s)", j->mail_name, j->mail_from);
    else snprintf(name, sizeof name, "%.120s", j->mail_name);
    while (name[0] && !ocd_dbw_utf8_prefix_len(name, strlen(name))) name[strlen(name) - 1] = '\0';
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    int ok = by != 0 && (st = prep(db, "INSERT INTO messages(channel_id, author_id, body, created_at_ms, author_name) VALUES(?1, ?2, ?3, ?4, ?5);")) != NULL;
    if (ok) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)by);
        sqlite3_bind_blob(st, 3, j->body ? (const void *)j->body : "", (int)j->body_len, SQLITE_STATIC);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)ts);
        sqlite3_bind_text(st, 5, name, -1, SQLITE_STATIC);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
        mid = (uint64_t)sqlite3_last_insert_rowid(db);
    }
    for (int i = 0; ok && i < j->n_mail_files; i++) {
        const ocd_mail_file *f = &j->mail_files[i];
        ok = (st = prep(db, "INSERT INTO attachments(channel_id, message_id, uploader_id, storage_key, filename, mime, size, created_at_ms, sha256) "
                            "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9);")) != NULL;
        if (!ok) break;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)mid);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)by);
        sqlite3_bind_text(st, 4, f->key, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 5, f->name, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 6, f->mime, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 7, (sqlite3_int64)f->size);
        sqlite3_bind_int64(st, 8, (sqlite3_int64)ts);
        sqlite3_bind_blob(st, 9, f->sha256, sizeof f->sha256, SQLITE_STATIC);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
    }
    if (!ok || sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) { sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL); return r; }
    r->type = OCD_RES_MAIL_POSTED;
    r->mail_status = OCD_MAIL_TAKEN;
    r->message_id = mid;
    r->channel_id = cid;
    r->author_id = by;
    r->author_name = strdup(name);
    r->server_time = ts;
    r->body = malloc(j->body_len ? j->body_len : 1);
    if (r->body) { if (j->body_len) memcpy(r->body, j->body, j->body_len); r->body_len = j->body_len; }
    ocd_dbw_load_message_attachments(db, mid, r->attach, &r->n_attach);
    ocd_dbw_append_action(db, r, mid, cid, 1);
    r->broadcast_stored = ocd_dbw_broadcast_stored(db, mid);
    ocd_dbw_load_members(db, cid, r);
    return r;
}
