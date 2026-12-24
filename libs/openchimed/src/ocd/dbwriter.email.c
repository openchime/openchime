/*
 * The email the daemon owes (docs/details/EMAIL.md): each person's settings,
 * what makes a mail due -- a mention or a DM unread after their delay, their
 * digest's time, a sign-in on a new device, an invitation -- and the outbox it
 * is written into, in the transaction that owes it. The outbox's worker
 * (email.h) sends; here is recorded what came of it.
 */
#include "ocd/dbwriter.priv.h"
#include "ocd/auth.h"          /* ocd_rand_bytes */
#include "ocd/emailmsg.h"
#include "oct/notify.h"

#include <ctype.h>

#define DAY_MS 86400000ll

/* --- one statement ------------------------------------------------------------------ */

static sqlite3_stmt *prep(sqlite3 *db, const char *sql) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); return NULL; }
    return st;
}
static int64_t num(sqlite3 *db, const char *sql, int64_t a, int64_t b) {
    sqlite3_stmt *st = prep(db, sql);
    int64_t v = 0;
    if (!st) return 0;
    if (sqlite3_bind_parameter_count(st) >= 1) sqlite3_bind_int64(st, 1, (sqlite3_int64)a);
    if (sqlite3_bind_parameter_count(st) >= 2) sqlite3_bind_int64(st, 2, (sqlite3_int64)b);
    if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return v;
}
static void run(sqlite3 *db, const char *sql, int64_t a, int64_t b, int64_t c, int64_t d) {
    sqlite3_stmt *st = prep(db, sql);
    if (!st) return;
    const int64_t v[4] = { a, b, c, d };
    for (int i = 0; i < 4 && i < sqlite3_bind_parameter_count(st); i++) sqlite3_bind_int64(st, i + 1, (sqlite3_int64)v[i]);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

/* --- the three levels (ARCH-125) ------------------------------------------------------- */

unsigned ocd_dbw_email_levels(void) {
    const ocd_config *c = ocd_config_get();
    unsigned l = 0;
    if (c->email.provider != OCD_EMAIL_NONE) l |= OCW_EMAIL_PROVIDER;
    if (c->email.mentions) l |= OCW_EMAIL_WS_MENTIONS;
    if (c->email.digest)   l |= OCW_EMAIL_WS_DIGEST;
    return l;
}

/* A person's settings, what they never chose being the workspace's default. */
void ocd_dbw_email_prefs(sqlite3 *db, uint64_t uid, ocw_email_prefs *out) {
    const ocd_config *c = ocd_config_get();
    memset(out, 0, sizeof *out);
    out->levels = (uint8_t)ocd_dbw_email_levels();
    out->mentions = 1;
    out->delay_min = (uint16_t)c->email.delay_min;
    out->digest_days = (uint8_t)c->email.digest_days;
    out->digest_min = (uint16_t)c->email.digest_min;
    out->new_signin = 1;
    sqlite3_stmt *st = prep(db, "SELECT email_mentions, email_delay_min, email_digest, email_digest_days, email_digest_min, email_signin "
                                "FROM users WHERE id=?1;");
    if (!st) return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    if (sqlite3_step(st) == SQLITE_ROW) {
        #define SET(i, f, T) do { if (sqlite3_column_type(st, i) != SQLITE_NULL) out->f = (T)sqlite3_column_int(st, i); } while (0)
        SET(0, mentions, uint8_t); SET(1, delay_min, uint16_t); SET(2, digest, uint8_t);
        SET(3, digest_days, uint8_t); SET(4, digest_min, uint16_t); SET(5, new_signin, uint8_t);
        #undef SET
    }
    sqlite3_finalize(st);
}

ocd_dbres *ocd_dbw_process_set_email_prefs(sqlite3 *db, const ocd_job *j) {
    const ocw_email_prefs *p = &j->email_prefs;
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    if ((p->delay_min != 10 && p->delay_min != 30 && p->delay_min != 60 && p->delay_min != 240) ||
        !(p->digest_days & 0x7F) || (p->digest_days & 0x80) || p->digest_min >= 1440) {
        r->type = OCD_RES_NOTIFY_ERR; r->err_code = OCW_ERR_MALFORMED_FRAME; return r;
    }
    int was = (int)num(db, "SELECT COALESCE(email_digest,0) FROM users WHERE id=?1;", (int64_t)j->user_id, 0);
    sqlite3_stmt *st = prep(db, "UPDATE users SET email_mentions=?2, email_delay_min=?3, email_digest=?4, email_digest_days=?5, "
                                "email_digest_min=?6, email_signin=?7 WHERE id=?1;");
    if (st) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        const int v[6] = { p->mentions != 0, p->delay_min, p->digest != 0, p->digest_days, p->digest_min, p->new_signin != 0 };
        for (int i = 0; i < 6; i++) sqlite3_bind_int(st, i + 2, v[i]);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    /* A digest covers what comes after it was turned on. */
    if (p->digest && !was) run(db, "UPDATE users SET email_digest_last_ms=?2 WHERE id=?1;", (int64_t)j->user_id, (int64_t)dbw_now_ms(), 0, 0);
    /* Turned on by the person: an address that had unsubscribed may be mailed again. */
    if (p->mentions || p->digest) {
        char to[OCD_EMAIL_ADDRESS_MAX];
        if (ocd_dbw_email_address(db, j->user_id, to, sizeof to) && (st = prep(db, "UPDATE email_recipients SET stopped_at_ms=0 WHERE address=?1;"))) {
            sqlite3_bind_text(st, 1, to, -1, SQLITE_TRANSIENT);
            sqlite3_step(st);
            sqlite3_finalize(st);
        }
    }
    r->type = OCD_RES_EMAIL_PREFS;
    ocd_dbw_email_prefs(db, j->user_id, &r->email_prefs);
    return r;
}

/* The address mail for `uid` goes to: 1 and it in `out`, lower-cased. */
int ocd_dbw_email_address(sqlite3 *db, uint64_t uid, char *out, size_t cap) {
    sqlite3_stmt *st = prep(db, "SELECT COALESCE(NULLIF(u.email,''), (SELECT i.email FROM user_identities i WHERE i.user_id=u.id AND i.email<>'' "
                                "ORDER BY i.last_login_ms DESC LIMIT 1)) FROM users u WHERE u.id=?1 AND u.disabled=0;");
    int ok = 0;
    if (!st) return 0;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *e = (const char *)sqlite3_column_text(st, 0);
        if (e && strlen(e) < cap && ocd_email_address_ok(e)) {
            size_t i = 0;
            for (; e[i]; i++) out[i] = (char)tolower((unsigned char)e[i]);
            out[i] = '\0';
            ok = 1;
        }
    }
    sqlite3_finalize(st);
    return ok;
}

/* --- the outbox -------------------------------------------------------------------------- */

/* `smtp` alone asks an address first, as central does for its own (REQ-370): 1
 * when mail may go to it; 0 when it may not, its question sent if it was never
 * asked. */
static int agreed(sqlite3 *db, const char *kind, uint64_t uid, const char *to) {
    if (ocd_config_get()->email.provider != OCD_EMAIL_SMTP) return 1;
    int64_t asked = 0, yes = 0, stopped = 0;
    int known = 0;
    sqlite3_stmt *st = prep(db, "SELECT asked_at_ms, confirmed_at_ms, stopped_at_ms FROM email_recipients WHERE address=?1;");
    if (!st) return 0;
    sqlite3_bind_text(st, 1, to, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW) {
        known = 1;
        asked = sqlite3_column_int64(st, 0); yes = sqlite3_column_int64(st, 1); stopped = sqlite3_column_int64(st, 2);
    }
    sqlite3_finalize(st);
    if (known && stopped) return 0;
    if (!strcmp(kind, OCD_EMAIL_EXTERNAL) || yes) return 1;
    /* Asked once; again only a month later, for whoever lost it. */
    if (known && (int64_t)dbw_now_ms() - asked < 30 * DAY_MS) return 0;
    if (ocd_dbw_email_queue(db, OCD_EMAIL_CONFIRM, NULL, uid, to, "") != 0) return 0;
    if ((st = prep(db, "INSERT INTO email_recipients(address, asked_at_ms) VALUES(?1, ?2) ON CONFLICT(address) DO UPDATE SET asked_at_ms=excluded.asked_at_ms;"))) {
        sqlite3_bind_text(st, 1, to, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    return 0;
}

/* A confirm or unsubscribe link followed, its signature checked already. */
ocd_dbres *ocd_dbw_process_email_link(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_OK;
    sqlite3_stmt *st = prep(db, j->mail_what == OCD_EMAIL_LINK_CONFIRM
        ? "INSERT INTO email_recipients(address, confirmed_at_ms) VALUES(?1, ?2) ON CONFLICT(address) DO UPDATE SET confirmed_at_ms=?2, stopped_at_ms=0;"
        : "INSERT INTO email_recipients(address, stopped_at_ms) VALUES(?1, ?2) ON CONFLICT(address) DO UPDATE SET stopped_at_ms=?2;");
    if (st) {
        sqlite3_bind_text(st, 1, j->mail_address, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    /* What waits for an address that stopped does not go. */
    if (j->mail_what == OCD_EMAIL_LINK_STOP && (st = prep(db, "UPDATE email_outbox SET state=2, done_at_ms=?2 WHERE state=0 AND recipient=?1 AND kind<>'" OCD_EMAIL_INVITE "';"))) {
        sqlite3_bind_text(st, 1, j->mail_address, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    return r;
}

int ocd_dbw_email_queue(sqlite3 *db, const char *kind, const char *id, uint64_t uid, const char *to, const char *fields) {
    char made[33];
    if (!id) {
        uint8_t raw[16];
        if (ocd_rand_bytes(raw, sizeof raw) != 0) return -1;
        for (int i = 0; i < 16; i++) snprintf(made + 2 * i, 3, "%02x", raw[i]);
        id = made;
    }
    if (!ocd_email_address_ok(to)) return -1;
    if (strcmp(kind, OCD_EMAIL_INVITE) != 0 && strcmp(kind, OCD_EMAIL_CONFIRM) != 0 && !agreed(db, kind, uid, to)) return -1;
    sqlite3_stmt *st = prep(db, "INSERT OR IGNORE INTO email_outbox(kind, message_id, user_id, recipient, fields, created_at_ms, due_at_ms) "
                                "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?6);");
    if (!st) return -1;
    sqlite3_bind_text(st, 1, kind, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, id, -1, SQLITE_TRANSIENT);
    if (uid) sqlite3_bind_int64(st, 3, (sqlite3_int64)uid);
    sqlite3_bind_text(st, 4, to, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 5, fields, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)dbw_now_ms());
    int ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok ? 0 : -1;
}

/* What became of a row the worker took. */
ocd_dbres *ocd_dbw_process_email_done(sqlite3 *db, const ocd_job *j) {
    run(db, "UPDATE email_outbox SET attempts=?2, state=?3, due_at_ms=?4 WHERE id=?1 AND state=0;",
        (int64_t)j->mail_row, j->mail_attempts, j->mail_state, (int64_t)j->mail_due_ms);
    if (j->mail_state != OCD_EMAIL_STATE_WAITING)
        run(db, "UPDATE email_outbox SET done_at_ms=?2 WHERE id=?1;", (int64_t)j->mail_row, (int64_t)dbw_now_ms(), 0, 0);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (r) r->type = OCD_RES_OK;
    return r;
}

/* Finished rows go after a week, with the storage pass. */
void ocd_dbw_email_prune(sqlite3 *db) {
    run(db, "DELETE FROM email_outbox WHERE state<>0 AND done_at_ms < ?1;", (int64_t)dbw_now_ms() - (int64_t)OCD_EMAIL_KEEP_MS, 0, 0, 0);
    run(db, "DELETE FROM user_devices WHERE last_seen_ms < ?1;", (int64_t)dbw_now_ms() - 400 * DAY_MS, 0, 0, 0);
}

/* --- what is unread ------------------------------------------------------------------------- */

/* Is `uid` in their quiet hours now (REQ-136)? Their own schedule, or the
 * workspace's, read against their own clock, as push reads it. */
static int quiet_now(sqlite3 *db, uint64_t uid) {
    ocd_dbres *s = calloc(1, sizeof *s);
    if (!s) return 0;
    ocd_dbw_fill_schedule(db, uid, s);
    long long lmin = (long long)(dbw_now_ms() / 60000) + s->sc_tz_offset_min;
    int min = (int)(((lmin % 1440) + 1440) % 1440), dow = (int)(((lmin / 1440) + 4) % 7), at = -1;
    for (int i = 0; i < s->sc_n_days; i++) if (s->sc_days[i].weekday == dow) at = i;
    int q = oct_notify_quiet((int)OCW_DND_MODE(s->sc_mode), s->sc_start_min, s->sc_end_min, at >= 0, at >= 0 && s->sc_days[at].enabled,
                             at >= 0 ? s->sc_days[at].start_min : 0, at >= 0 ? s->sc_days[at].end_min : 0, min, dow);
    free(s);
    return q;
}

typedef struct { uint64_t channel, first, last; int count, n_who; uint64_t who[16]; } conv_due;

/* The @mentions of `uid` and the DMs to them that are unread, after message
 * `after` in all, created by `until`; one entry a conversation, at most `cap`.
 * With `windowed`, a mention email's: past what each conversation was mailed
 * for, and not one mailed within the delay (since `mailed_before`). What is
 * muted, or kept quiet now, is left out by the one evaluator. */
static int unread_for(sqlite3 *db, uint64_t uid, int64_t after, int64_t until, int windowed, int64_t mailed_before, conv_due *out, int cap) {
    sqlite3_stmt *st = prep(db,
        "SELECT m.id, m.channel_id, m.author_id, "
        "  CASE WHEN COALESCE(np.muted_until_ms,0)>0 AND np.muted_until_ms<=?6 THEN 0 ELSE COALESCE(np.muted,0) END, "
        "  COALESCE(np.level, u.notify_default), "
        "  EXISTS(SELECT 1 FROM muted_users mu WHERE mu.user_id=?1 AND mu.muted_id=m.author_id), "
        "  EXISTS(SELECT 1 FROM priority_people pp WHERE pp.user_id=?1 AND pp.person_id=m.author_id), u.dnd_until_ms>?6 "
        "FROM channel_members cm JOIN channels c ON c.id=cm.channel_id JOIN users u ON u.id=cm.user_id "
        "JOIN messages m ON m.channel_id=cm.channel_id AND m.id>?2 "
        "LEFT JOIN notification_prefs np ON np.user_id=cm.user_id AND np.channel_id=cm.channel_id "
        "LEFT JOIN email_conversations ec ON ec.user_id=cm.user_id AND ec.channel_id=cm.channel_id "
        "WHERE cm.user_id=?1 AND c.archived_at_ms IS NULL AND c.e2e=0 AND c.call_id IS NULL "
        "  AND m.created_at_ms<=?3 AND m.author_id<>?1 AND m.deleted_at_ms IS NULL AND m.kind=0 "
        "  AND (c.kind='dm' OR EXISTS(SELECT 1 FROM mentions mn WHERE mn.message_id=m.id AND mn.user_id=?1 AND mn.kind IN (0,5))) "
        "  AND (?4=0 OR (m.id>COALESCE(ec.message_id,0) AND COALESCE(ec.mailed_at_ms,0)<=?5)) "
        "  AND m.id > CASE WHEN m.parent_id IS NULL OR m.also_channel=1 "
        "       THEN COALESCE((SELECT dc.message_id FROM delivery_cursors dc WHERE dc.user_id=?1 AND dc.channel_id=m.channel_id),0) "
        "       ELSE COALESCE((SELECT tr.last_read_reply_id FROM thread_reads tr WHERE tr.user_id=?1 AND tr.root_id=m.parent_id),0) END "
        "  AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id=?1 AND wm.message_id=m.id) "
        "  AND" OCD_SQL_ABOVE_FLOOR("?1", "m.id") " "
        "ORDER BY m.channel_id, m.id LIMIT 2000;");
    int n = 0;
    if (!st) return 0;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)after);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)until);
    sqlite3_bind_int(st, 4, windowed);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)mailed_before);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)dbw_now_ms());
    int quiet = windowed && quiet_now(db, uid);
    while (sqlite3_step(st) == SQLITE_ROW) {
        uint64_t id = (uint64_t)sqlite3_column_int64(st, 0), ch = (uint64_t)sqlite3_column_int64(st, 1), by = (uint64_t)sqlite3_column_int64(st, 2);
        if (!oct_notify_decide(0, sqlite3_column_int(st, 3), sqlite3_column_int(st, 5), sqlite3_column_int(st, 6),
                               (unsigned)sqlite3_column_int(st, 4), 1, 0, 0, quiet, windowed && sqlite3_column_int(st, 7))) continue;
        conv_due *c = n && out[n - 1].channel == ch ? &out[n - 1] : NULL;
        if (!c) {
            if (n == cap) break;
            c = &out[n++];
            memset(c, 0, sizeof *c);
            c->channel = ch;
            c->first = id;
        }
        c->last = id;
        c->count++;
        int k = 0;
        while (k < c->n_who && c->who[k] != by) k++;
        if (k == c->n_who && k < (int)(sizeof c->who / sizeof c->who[0])) c->who[c->n_who++] = by;
    }
    sqlite3_finalize(st);
    return n;
}

static void put_person(sqlite3 *db, ocd_email_buf *b, uint64_t uid) {
    char *nm = ocd_dbw_audit_name_of(db, uid);
    ocd_email_put_name(b, nm);
    free(nm);
}

/* "conversation":{...},"from":[...],"count":N,"destination":{...} */
static void put_conv(sqlite3 *db, ocd_email_buf *b, uint64_t uid, const conv_due *c) {
    sqlite3_stmt *st = prep(db, "SELECT kind, COALESCE(name,'') FROM channels WHERE id=?1;");
    char name[OCW_MAX_CHANNEL_NAME + 1] = "";
    int dm = 0;
    if (st) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)c->channel);
        if (sqlite3_step(st) == SQLITE_ROW) {
            dm = strcmp((const char *)sqlite3_column_text(st, 0), "dm") == 0;
            snprintf(name, sizeof name, "%s", (const char *)sqlite3_column_text(st, 1));
        }
        sqlite3_finalize(st);
    }
    ocd_email_put(b, dm ? "\"conversation\":{\"kind\":\"dm\",\"id\":\"" : "\"conversation\":{\"kind\":\"channel\",\"id\":\"");
    ocd_email_put_num(b, c->channel);
    if (dm) {
        ocd_email_put(b, "\",\"names\":[");
        int n = 0;
        if ((st = prep(db, "SELECT user_id FROM channel_members WHERE channel_id=?1 AND user_id<>?2 ORDER BY user_id LIMIT 50;"))) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)c->channel);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)uid);
            while (sqlite3_step(st) == SQLITE_ROW) {
                if (n++) ocd_email_put(b, ",");
                put_person(db, b, (uint64_t)sqlite3_column_int64(st, 0));
            }
            sqlite3_finalize(st);
        }
        if (!n) ocd_email_put_name(b, "someone");
        ocd_email_put(b, "]}");
    } else {
        ocd_email_put(b, "\",\"name\":");
        ocd_email_put_name(b, name);
        ocd_email_put(b, "}");
    }
    ocd_email_put(b, ",\"from\":[");
    for (int i = 0; i < c->n_who; i++) { if (i) ocd_email_put(b, ","); put_person(db, b, c->who[i]); }
    ocd_email_put(b, "],\"count\":");
    ocd_email_put_num(b, (uint64_t)c->count);
    ocd_email_put(b, ",\"destination\":{\"conversationId\":\"");
    ocd_email_put_num(b, c->channel);
    ocd_email_put(b, "\",\"messageId\":\"");
    ocd_email_put_num(b, c->first);
    ocd_email_put(b, "\"}");
}

/* --- the mention email (REQ-365) --------------------------------------------------------------- */

/* A mention a day past its delay is not worth a mail. */
static int mentions_due(sqlite3 *db, int64_t now) {
    /* Messages of the longest delay and the day after it: theirs are the only
     * ones looked at, so a tick costs a day's traffic and not the history. */
    int64_t after = num(db, "SELECT id FROM messages WHERE created_at_ms<=?1 ORDER BY id DESC LIMIT 1;", now - DAY_MS - 240 * 60000, 0);
    uint64_t who[512];
    int n = 0, queued = 0;
    sqlite3_stmt *st = prep(db, "SELECT DISTINCT mn.user_id FROM mentions mn WHERE mn.message_id>?1 AND mn.user_id IS NOT NULL AND mn.kind IN (0,5) "
                                "UNION SELECT DISTINCT cm.user_id FROM messages m JOIN channels c ON c.id=m.channel_id AND c.kind='dm' "
                                "JOIN channel_members cm ON cm.channel_id=c.id WHERE m.id>?1 AND cm.user_id<>m.author_id;");
    if (!st) return 0;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)after);
    while (n < 512 && sqlite3_step(st) == SQLITE_ROW) who[n++] = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    for (int i = 0; i < n; i++) {
        ocw_email_prefs p;
        char to[OCD_EMAIL_ADDRESS_MAX];
        ocd_dbw_email_prefs(db, who[i], &p);
        if (!p.mentions || !ocd_dbw_email_address(db, who[i], to, sizeof to)) continue;
        int64_t delay = (int64_t)p.delay_min * 60000;
        conv_due c[16];
        int k = unread_for(db, who[i], num(db, "SELECT id FROM messages WHERE created_at_ms<=?1 ORDER BY id DESC LIMIT 1;", now - delay - DAY_MS, 0),
                           now - delay, 1, now - delay, c, 16);
        for (int x = 0; x < k; x++) {
            ocd_email_buf b = { 0 };
            put_conv(db, &b, who[i], &c[x]);
            /* Owed and recorded, or neither: one transaction (the tick's). */
            if (!b.bad && ocd_dbw_email_queue(db, OCD_EMAIL_MENTION, NULL, who[i], to, b.p) == 0) {
                run(db, "INSERT INTO email_conversations(user_id, channel_id, mailed_at_ms, message_id) VALUES(?1, ?2, ?3, ?4) "
                        "ON CONFLICT(user_id, channel_id) DO UPDATE SET mailed_at_ms=excluded.mailed_at_ms, message_id=excluded.message_id;",
                    (int64_t)who[i], (int64_t)c[x].channel, now, (int64_t)c[x].last);
                queued++;
            }
            free(b.p);
        }
    }
    return queued;
}

/* --- the digest (REQ-366) ------------------------------------------------------------------------ */

/* The channels a person starred, from the settings their clients keep
 * (`sidebar.s`, ids in base 36; before it, `sidebar`'s "s:" list). */
static int starred(sqlite3 *db, uint64_t uid, uint64_t *ids, int cap) {
    int n = 0;
    for (int old = 0; old < 2 && !n; old++) {
        sqlite3_stmt *st = prep(db, "SELECT value FROM client_settings WHERE user_id=?1 AND key=?2 ORDER BY updated_ms DESC LIMIT 1;");
        if (!st) return 0;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        sqlite3_bind_text(st, 2, old ? "sidebar" : "sidebar.s", -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const char *v = (const char *)sqlite3_column_text(st, 0);
            if (old && v) { v = strncmp(v, "s:", 2) == 0 ? v : strstr(v, ";s:"); v = v ? strchr(v, ':') + 1 : NULL; }
            while (v && *v && *v != ';' && n < cap) {
                char *e = NULL;
                uint64_t id = strtoull(v, &e, old ? 10 : 36);
                if (e == v) break;
                if (id) ids[n++] = id;
                v = *e == ',' ? e + 1 : NULL;
            }
        }
        sqlite3_finalize(st);
    }
    return n;
}

static int digests_due(sqlite3 *db, int64_t now) {
    typedef struct { uint64_t uid; int days, min, tz; int64_t last; } who;
    who w[256];
    int n = 0, queued = 0;
    const ocd_config *cfg = ocd_config_get();
    sqlite3_stmt *st = prep(db, "SELECT id, COALESCE(email_digest_days,?1), COALESCE(email_digest_min,?2), tz_offset_min, email_digest_last_ms "
                                "FROM users WHERE email_digest=1 AND disabled=0;");
    if (!st) return 0;
    sqlite3_bind_int(st, 1, cfg->email.digest_days);
    sqlite3_bind_int(st, 2, cfg->email.digest_min);
    while (n < 256 && sqlite3_step(st) == SQLITE_ROW)
        w[n++] = (who){ (uint64_t)sqlite3_column_int64(st, 0), sqlite3_column_int(st, 1), sqlite3_column_int(st, 2), sqlite3_column_int(st, 3),
                        sqlite3_column_int64(st, 4) };
    sqlite3_finalize(st);
    for (int i = 0; i < n; i++) {
        int64_t local = now + (int64_t)w[i].tz * 60000, day = local / DAY_MS;
        int dow = (int)((day + 4) % 7);                               /* 1 Jan 1970 was a Thursday */
        int64_t slot = day * DAY_MS + (int64_t)w[i].min * 60000 - (int64_t)w[i].tz * 60000;   /* today's, as an instant */
        if (!((w[i].days >> dow) & 1) || now < slot || w[i].last >= slot) continue;
        /* This slot is done, whatever is in it. */
        run(db, "UPDATE users SET email_digest_last_ms=?2 WHERE id=?1;", (int64_t)w[i].uid, now, 0, 0);
        char to[OCD_EMAIL_ADDRESS_MAX];
        if (!ocd_dbw_email_address(db, w[i].uid, to, sizeof to)) continue;
        int64_t since = w[i].last ? w[i].last : now - DAY_MS;
        int64_t after = num(db, "SELECT id FROM messages WHERE created_at_ms<=?1 ORDER BY id DESC LIMIT 1;", since, 0);
        static conv_due c[50];
        int k = unread_for(db, w[i].uid, after, now, 0, 0, c, 50), entries = k;
        ocd_email_buf b = { 0 };
        ocd_email_put(&b, "\"period\":{\"from\":");
        ocd_email_put_num(&b, (uint64_t)(since / 1000));
        ocd_email_put(&b, ",\"to\":");
        ocd_email_put_num(&b, (uint64_t)(now / 1000));
        ocd_email_put(&b, "},\"conversations\":[");
        for (int x = 0; x < k; x++) { ocd_email_put(&b, x ? ",{" : "{"); put_conv(db, &b, w[i].uid, &c[x]); ocd_email_put(&b, "}"); }
        ocd_email_put(&b, "],\"starred\":[");
        uint64_t ids[50];
        int ns = starred(db, w[i].uid, ids, 50), shown = 0;
        for (int x = 0; x < ns; x++) {
            /* A channel, not a DM -- those are above -- and not a muted one. */
            st = prep(db, "SELECT c.name, COUNT(m.id), MIN(m.id) FROM channels c JOIN channel_members cm ON cm.channel_id=c.id AND cm.user_id=?1 "
                          "JOIN messages m ON m.channel_id=c.id AND m.id>?3 AND m.id>COALESCE((SELECT dc.message_id FROM delivery_cursors dc "
                          "  WHERE dc.user_id=?1 AND dc.channel_id=c.id),0) AND m.author_id<>?1 AND m.deleted_at_ms IS NULL AND m.kind=0 "
                          "  AND (m.parent_id IS NULL OR m.also_channel=1) "
                          "  AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id=?1 AND wm.message_id=m.id) "
                          "  AND" OCD_SQL_ABOVE_FLOOR("?1", "m.id") " "
                          "LEFT JOIN notification_prefs np ON np.user_id=?1 AND np.channel_id=c.id "
                          "WHERE c.id=?2 AND c.kind='channel' AND c.archived_at_ms IS NULL AND COALESCE(np.muted,0)=0 GROUP BY c.id;");
            if (!st) break;
            sqlite3_bind_int64(st, 1, (sqlite3_int64)w[i].uid);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)ids[x]);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)after);
            if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int64(st, 1) > 0) {
                ocd_email_put(&b, shown++ ? ",{\"name\":" : "{\"name\":");
                ocd_email_put_name(&b, (const char *)sqlite3_column_text(st, 0));
                ocd_email_put(&b, ",\"count\":");
                ocd_email_put_num(&b, (uint64_t)sqlite3_column_int64(st, 1));
                ocd_email_put(&b, ",\"destination\":{\"conversationId\":\"");
                ocd_email_put_num(&b, ids[x]);
                ocd_email_put(&b, "\",\"messageId\":\"");
                ocd_email_put_num(&b, (uint64_t)sqlite3_column_int64(st, 2));
                ocd_email_put(&b, "\"}}");
                entries++;
            }
            sqlite3_finalize(st);
        }
        ocd_email_put(&b, "]");
        /* A digest with nothing in it is not sent. */
        if (entries && !b.bad && ocd_dbw_email_queue(db, OCD_EMAIL_DIGEST, NULL, w[i].uid, to, b.p) == 0) queued++;
        free(b.p);
    }
    return queued;
}

/* On the scheduled messages' tick: what is owed now, written whole or not. */
ocd_dbres *ocd_dbw_process_email_due(sqlite3 *db, const ocd_job *j) {
    (void)j;
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_EMAIL_OWED;
    const ocd_config *c = ocd_config_get();
    if (c->email.provider == OCD_EMAIL_NONE) return r;
    int64_t now = (int64_t)dbw_now_ms();
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    if (c->email.mentions) r->email_owed += (uint32_t)mentions_due(db, now);
    if (c->email.digest)   r->email_owed += (uint32_t)digests_due(db, now);
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    return r;
}

/* --- a sign-in on a new device (REQ-408) ------------------------------------------------------------ */

void ocd_dbw_email_signin(sqlite3 *db, uint64_t uid, const char *device, const char *address) {
    if (!device || !device[0]) return;
    int64_t now = (int64_t)dbw_now_ms(), seen = 0, any = num(db, "SELECT COUNT(*) FROM user_devices WHERE user_id=?1;", (int64_t)uid, 0);
    sqlite3_stmt *st = prep(db, "SELECT last_seen_ms FROM user_devices WHERE user_id=?1 AND label=?2;");
    if (!st) return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    sqlite3_bind_text(st, 2, device, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW) seen = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    if ((st = prep(db, "INSERT INTO user_devices(user_id, label, last_seen_ms) VALUES(?1, ?2, ?3) "
                       "ON CONFLICT(user_id, label) DO UPDATE SET last_seen_ms=excluded.last_seen_ms;"))) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        sqlite3_bind_text(st, 2, device, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)now);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    ocw_email_prefs p;
    char to[OCD_EMAIL_ADDRESS_MAX];
    ocd_dbw_email_prefs(db, uid, &p);
    /* The first device of an account is its making, not news. */
    if ((seen && now - seen < 90 * DAY_MS) || !any || !p.new_signin || ocd_config_get()->email.provider == OCD_EMAIL_NONE ||
        !ocd_dbw_email_address(db, uid, to, sizeof to)) return;
    ocd_email_buf b = { 0 };
    ocd_email_put(&b, "\"device\":");
    ocd_email_put_name(&b, device);
    ocd_email_put(&b, ",\"at\":");
    ocd_email_put_num(&b, (uint64_t)(now / 1000));
    ocd_email_put(&b, ",\"address\":");
    ocd_email_put_name(&b, address && address[0] ? address : "unknown");
    if (!b.bad) ocd_dbw_email_queue(db, OCD_EMAIL_SIGNIN, NULL, uid, to, b.p);
    free(b.p);
}
