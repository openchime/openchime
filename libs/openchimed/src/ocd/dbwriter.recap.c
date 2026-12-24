/* The daily recap (REQ-310): a person's chosen channels summarized once a day
 * at their time, posted as one message into their notes-to-self conversation.
 * Each channel is an ordinary summary request (summary_requests.recap_run);
 * the answers are kept as parts until the last, then posted together. */
#include "ocd/dbwriter.priv.h"
#include "oct/json.h"
#include "ocd/sum_core.h"
#define JSMN_HEADER
#include "jsmn.h"

#define DAY_MS 86400000ll

/* A person's recap as stored. */
static void recap_load(sqlite3 *db, uint64_t uid, ocw_recap *out) {
    memset(out, 0, sizeof *out);
    out->time_min = OCW_RECAP_DEFAULT_TIME;
    out->days = OCW_RECAP_DEFAULT_DAYS;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT recap_time_min, recap_days, recap_tz_min FROM users WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        if (sqlite3_step(st) == SQLITE_ROW) {
            out->time_min = (uint16_t)sqlite3_column_int(st, 0);
            out->days = (uint8_t)sqlite3_column_int(st, 1);
            out->tz_offset_min = (int16_t)sqlite3_column_int(st, 2);
        }
    }
    sqlite3_finalize(st);
    if (sqlite3_prepare_v2(db, "SELECT channel_id FROM recap_channels WHERE user_id=?1 ORDER BY rowid;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        while (out->count < OCW_RECAP_MAX && sqlite3_step(st) == SQLITE_ROW)
            out->channels[out->count++] = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
}

static ocd_dbres *recap_result(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_RECAP;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    recap_load(db, j->user_id, &r->recap);
    return r;
}

/* RECAP_SET: the whole recap replaced. A channel the person cannot read, or one
 * that is not a channel, is refused with the rest kept as it was. */
ocd_dbres *ocd_dbw_process_recap_set(sqlite3 *db, const ocd_job *j) {
    const ocw_recap *in = &j->recap;
    for (uint8_t i = 0; i < in->count; i++) {
        sqlite3_stmt *st = NULL;
        int chan = 0;
        if (sqlite3_prepare_v2(db, "SELECT kind='channel' FROM channels WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)in->channels[i]);
            chan = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0);
        }
        sqlite3_finalize(st);
        if (!chan || !ocd_dbw_channel_read_access(db, in->channels[i], j->user_id)) {
            ocd_dbres *r = calloc(1, sizeof *r);
            if (r) { r->type = OCD_RES_CHANNEL_ERR; r->conn_id = j->conn_id; r->channel_id = in->channels[i];
                     r->err_code = chan ? OCW_ERR_FORBIDDEN : OCW_ERR_INVALID_CHANNEL; }
            return r;
        }
    }
    sqlite3_exec(db, "SAVEPOINT recap;", NULL, NULL, NULL);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "DELETE FROM recap_channels WHERE user_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    for (uint8_t i = 0; i < in->count; i++) {
        if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO recap_channels(user_id, channel_id) VALUES(?1, ?2);", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)in->channels[i]);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
    }
    if (sqlite3_prepare_v2(db, "UPDATE users SET recap_time_min=?2, recap_days=?3, recap_tz_min=?4 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int(st, 2, in->time_min);
        sqlite3_bind_int(st, 3, in->days & 0x7F);
        sqlite3_bind_int(st, 4, in->tz_offset_min);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    sqlite3_exec(db, "RELEASE recap;", NULL, NULL, NULL);
    ocd_dbres *r = recap_result(db, j);
    if (r) r->recap_all = 1;                       /* told to every connection of theirs */
    return r;
}

/* As a connection signs in: what it holds. */
ocd_dbres *ocd_dbw_process_recap_get(sqlite3 *db, const ocd_job *j) { return recap_result(db, j); }

/* The recaps due now: for each person with channels chosen, whose time has come
 * on a chosen day and who has had none yet today (their local day), one summary
 * request per channel with something new since their last recap -- the last
 * 24 hours the first time -- and they can still read. Their last recap is now,
 * whether or not anything was new. */
ocd_dbres *ocd_dbw_process_recap_due(sqlite3 *db, const ocd_job *j) {
    (void)j;
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_RECAP_QUEUED;
    if (ocd_config_get()->summary.mode == OCD_SUMMARY_OFF) return r;
    int64_t now = (int64_t)dbw_now_ms();
    sqlite3_stmt *us = NULL;
    if (sqlite3_prepare_v2(db, "SELECT u.id, u.recap_time_min, u.recap_days, u.recap_tz_min, u.recap_last_ms FROM users u "
                               "WHERE EXISTS (SELECT 1 FROM recap_channels rc WHERE rc.user_id=u.id);", -1, &us, NULL) != SQLITE_OK) {
        sqlite3_finalize(us);
        return r;
    }
    while (sqlite3_step(us) == SQLITE_ROW) {
        uint64_t uid = (uint64_t)sqlite3_column_int64(us, 0);
        int tmin = sqlite3_column_int(us, 1), days = sqlite3_column_int(us, 2), tz = sqlite3_column_int(us, 3);
        int64_t last = sqlite3_column_int64(us, 4);
        int64_t local = now + (int64_t)tz * 60000;
        int64_t day = local >= 0 ? local / DAY_MS : (local - DAY_MS + 1) / DAY_MS;
        int dow = (int)(((day % 7) + 7 + 4) % 7);          /* 1 Jan 1970 was a Thursday */
        int min = (int)((local - day * DAY_MS) / 60000);
        int64_t lastday = -1;
        if (last) { int64_t ll = last + (int64_t)tz * 60000; lastday = ll >= 0 ? ll / DAY_MS : (ll - DAY_MS + 1) / DAY_MS; }
        if (!((days >> dow) & 1) || min < tmin || lastday == day) continue;
        int64_t since = last ? last : now - DAY_MS;
        if (since < now - 7 * DAY_MS) since = now - 7 * DAY_MS;   /* a long gap is a week at most */
        /* The run, then a request for each channel with something new. */
        sqlite3_stmt *st = NULL;
        int64_t run = 0;
        if (sqlite3_prepare_v2(db, "INSERT INTO recap_runs(user_id, pending, created_at_ms) VALUES(?1, 0, ?2);", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
            sqlite3_bind_int64(st, 2, now);
            if (sqlite3_step(st) == SQLITE_DONE) run = sqlite3_last_insert_rowid(db);
        }
        sqlite3_finalize(st);
        int queued = 0;
        sqlite3_stmt *cs = NULL;
        if (run && sqlite3_prepare_v2(db, "SELECT channel_id FROM recap_channels WHERE user_id=?1 ORDER BY rowid;", -1, &cs, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(cs, 1, (sqlite3_int64)uid);
            while (sqlite3_step(cs) == SQLITE_ROW) {
                uint64_t cid = (uint64_t)sqlite3_column_int64(cs, 0);
                if (!ocd_dbw_channel_read_access(db, cid, uid) || !ocd_dbw_is_member(db, cid, uid)) continue;   /* left, or gone */
                int fresh = 0;
                if (sqlite3_prepare_v2(db, "SELECT EXISTS (SELECT 1 FROM messages WHERE channel_id=?1 AND created_at_ms>?2 "
                                           "AND created_at_ms<=?3 AND deleted_at_ms IS NULL);", -1, &st, NULL) == SQLITE_OK) {
                    sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
                    sqlite3_bind_int64(st, 2, since);
                    sqlite3_bind_int64(st, 3, now);
                    fresh = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0);
                }
                sqlite3_finalize(st);
                if (!fresh) continue;
                if (sqlite3_prepare_v2(db, "INSERT INTO summary_requests (conn_id, req_id, user_id, channel_id, scope, start_ms, "
                                           "end_ms, tz_offset_min, created_at_ms, recap_run) VALUES (0,0,?1,?2,?3,?4,?5,?6,?7,?8);",
                                       -1, &st, NULL) == SQLITE_OK) {
                    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
                    sqlite3_bind_int64(st, 2, (sqlite3_int64)cid);
                    sqlite3_bind_int(st, 3, OCW_SUM_RANGE);
                    sqlite3_bind_int64(st, 4, since);
                    sqlite3_bind_int64(st, 5, now);
                    sqlite3_bind_int(st, 6, tz);
                    sqlite3_bind_int64(st, 7, now);
                    sqlite3_bind_int64(st, 8, run);
                    if (sqlite3_step(st) == SQLITE_DONE) queued++;
                }
                sqlite3_finalize(st);
            }
        }
        sqlite3_finalize(cs);
        if (sqlite3_prepare_v2(db, queued ? "UPDATE recap_runs SET pending=?2 WHERE id=?1;" : "DELETE FROM recap_runs WHERE id=?1;",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, run);
            if (queued) sqlite3_bind_int(st, 2, queued);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        if (sqlite3_prepare_v2(db, "UPDATE users SET recap_last_ms=?2 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
            sqlite3_bind_int64(st, 2, now);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        r->recap_queued += queued;
    }
    sqlite3_finalize(us);
    return r;
}

/* ---- the message ---- */

static int skip(const jsmntok_t *t, int i, int n) {
    int end = i + 1;
    if (t[i].type == JSMN_OBJECT) for (int k = 0; k < t[i].size && end < n; k++) end = skip(t, skip(t, end, n), n);
    else if (t[i].type == JSMN_ARRAY) for (int k = 0; k < t[i].size && end < n; k++) end = skip(t, end, n);
    return end;
}
static int key_is(const char *js, const jsmntok_t *t, const char *k) {
    return t->type == JSMN_STRING && (int)strlen(k) == t->end - t->start && !strncmp(js + t->start, k, (size_t)(t->end - t->start));
}
/* The value of `key` in the object at `obj`, or -1. */
static int field(const char *js, const jsmntok_t *t, int obj, int n, const char *key) {
    if (obj < 0 || obj >= n || t[obj].type != JSMN_OBJECT) return -1;
    int i = obj + 1;
    for (int k = 0; k < t[obj].size && i + 1 < n; k++) {
        if (key_is(js, &t[i], key)) return i + 1;
        i = skip(t, i + 1, n);
    }
    return -1;
}
/* A JSON string, unescaped, onto `b`. */
static void put_str(ocd_sum_buf *b, const char *js, const jsmntok_t *t) {
    if (t->type != JSMN_STRING) return;
    for (int i = t->start; i < t->end; i++) {
        char c = js[i];
        if (c != '\\' || i + 1 >= t->end) { ocd_sum_buf_add(b, &c, 1); continue; }
        c = js[++i];
        if (c == 'n') ocd_sum_buf_add(b, " ", 1);
        else if (c == 't') ocd_sum_buf_add(b, " ", 1);
        else if (c == 'u' && i + 4 < t->end) {
            unsigned v = (unsigned)strtoul((char[5]){ js[i + 1], js[i + 2], js[i + 3], js[i + 4], 0 }, NULL, 16);
            i += 4;
            char u[4]; int k = 0;
            if (v < 0x80) u[k++] = (char)v;
            else if (v < 0x800) { u[k++] = (char)(0xC0 | (v >> 6)); u[k++] = (char)(0x80 | (v & 0x3F)); }
            else { u[k++] = (char)(0xE0 | (v >> 12)); u[k++] = (char)(0x80 | ((v >> 6) & 0x3F)); u[k++] = (char)(0x80 | (v & 0x3F)); }
            ocd_sum_buf_add(b, u, (size_t)k);
        } else ocd_sum_buf_add(b, &c, 1);
    }
}
/* A summary as the recap says it: its overview, then each topic's title and text. */
static void put_summary(ocd_sum_buf *b, const char *json) {
    jsmn_parser p;
    size_t len = strlen(json);
    int cap = 4096;
    jsmntok_t *t = malloc((size_t)cap * sizeof *t);
    if (!t) return;
    jsmn_init(&p);
    int n = jsmn_parse(&p, json, len, t, (unsigned)cap);
    int sum = oct_json_well_formed(t, n) == 0 ? field(json, t, 0, n, "summary") : -1;
    if (sum < 0) { ocd_sum_buf_puts(b, "The summary could not be read.\n"); free(t); return; }
    int ov = field(json, t, field(json, t, sum, n, "overview"), n, "text");
    if (ov >= 0) { put_str(b, json, &t[ov]); ocd_sum_buf_puts(b, "\n"); }
    int topics = field(json, t, sum, n, "topics");
    if (topics >= 0 && t[topics].type == JSMN_ARRAY) {
        int i = topics + 1;
        for (int k = 0; k < t[topics].size && i < n; k++) {
            int ti = field(json, t, i, n, "title"), tx = field(json, t, i, n, "text");
            ocd_sum_buf_puts(b, "- ");
            if (ti >= 0) { ocd_sum_buf_puts(b, "**"); put_str(b, json, &t[ti]); ocd_sum_buf_puts(b, "**: "); }
            if (tx >= 0) put_str(b, json, &t[tx]);
            ocd_sum_buf_puts(b, "\n");
            i = skip(t, i, n);
        }
    }
    free(t);
}

/* The notes-to-self conversation of `uid`, made when it is not there yet; its
 * CHANNEL_INFO, for its person's connections, so it is in their sidebar when
 * the recap lands in it (*info; NULL when it could not be had). */
static uint64_t notes_to_self(sqlite3 *db, uint64_t uid, ocd_dbres **info) {
    ocd_job oj;
    memset(&oj, 0, sizeof oj);
    oj.type = OCD_JOB_OPEN_DM;
    oj.user_id = uid;
    oj.target_user_id = uid;
    ocd_dbres *d = ocd_dbw_process_open_dm(db, &oj);
    uint64_t cid = d && d->type == OCD_RES_CHANNEL_INFO ? d->channel_id : 0;
    if (cid) { d->conn_id = 0; d->push_user_id = uid; *info = d; }
    else { ocd_dbres_free(d); *info = NULL; }
    return cid;
}

/* A recap request answered: kept as its part; when it is the run's last, the
 * whole recap posted. The post's result, for the net thread to send, or NULL. */
ocd_dbres *ocd_dbw_recap_answered(sqlite3 *db, int64_t run, uint64_t channel, int ok, const char *body) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO recap_parts(run_id, channel_id, ok, body) VALUES(?1,?2,?3,?4);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, run);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)channel);
        sqlite3_bind_int(st, 3, ok);
        sqlite3_bind_text(st, 4, body ? body : "", -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    int pending = 0;
    uint64_t uid = 0;
    if (sqlite3_prepare_v2(db, "UPDATE recap_runs SET pending=pending-1 WHERE id=?1 RETURNING pending, user_id;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, run);
        if (sqlite3_step(st) == SQLITE_ROW) { pending = sqlite3_column_int(st, 0); uid = (uint64_t)sqlite3_column_int64(st, 1); }
    }
    sqlite3_finalize(st);
    if (!uid || pending > 0) return NULL;
    /* The last: "Daily recap", then each channel by name, in the order chosen. */
    ocd_sum_buf b;
    memset(&b, 0, sizeof b);
    ocd_sum_buf_puts(&b, "**Daily recap**\n");
    if (sqlite3_prepare_v2(db, "SELECT c.name, p.ok, p.body FROM recap_parts p JOIN channels c ON c.id=p.channel_id "
                               "LEFT JOIN recap_channels rc ON rc.user_id=?2 AND rc.channel_id=p.channel_id "
                               "WHERE p.run_id=?1 ORDER BY rc.rowid, c.name;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, run);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)uid);
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char *nm = (const char *)sqlite3_column_text(st, 0);
            const char *pb = (const char *)sqlite3_column_text(st, 2);
            ocd_sum_buf_puts(&b, "\n**#");
            ocd_sum_buf_puts(&b, nm ? nm : "channel");
            ocd_sum_buf_puts(&b, "**\n");
            if (sqlite3_column_int(st, 1)) put_summary(&b, pb ? pb : "");
            else { ocd_sum_buf_puts(&b, "The summary could not be made: "); ocd_sum_buf_puts(&b, pb ? pb : ""); ocd_sum_buf_puts(&b, "\n"); }
        }
    }
    sqlite3_finalize(st);
    if (sqlite3_prepare_v2(db, "DELETE FROM recap_parts WHERE run_id=?1;", -1, &st, NULL) == SQLITE_OK) { sqlite3_bind_int64(st, 1, run); sqlite3_step(st); }
    sqlite3_finalize(st);
    if (sqlite3_prepare_v2(db, "DELETE FROM recap_runs WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) { sqlite3_bind_int64(st, 1, run); sqlite3_step(st); }
    sqlite3_finalize(st);
    ocd_dbres *info = NULL;
    uint64_t cid = notes_to_self(db, uid, &info);
    if (!cid || !b.p) { ocd_sum_buf_free(&b); ocd_dbres_free(info); return NULL; }
    if (b.n > OCW_MAX_BODY_SIZE) b.p[b.n = OCW_MAX_BODY_SIZE] = '\0';
    ocd_job sj;
    memset(&sj, 0, sizeof sj);
    sj.type = OCD_JOB_SEND;
    sj.conn_id = 0;                               /* nobody waits for an ack */
    sj.user_id = uid;
    sj.channel_id = cid;
    sj.body = (uint8_t *)b.p;
    sj.body_len = b.n;
    memcpy(sj.idem, "recap", 5);                  /* one post a run, however often it is swept */
    memcpy(sj.idem + 5, &run, sizeof run);
    ocd_dbres *sent = ocd_dbw_process_send(db, &sj);
    ocd_sum_buf_free(&b);
    if (sent && sent->type != OCD_RES_SEND_OK) { ocd_dbres_free(sent); sent = NULL; }
    /* The conversation first, then the message in it: results in a chain. */
    if (info) { info->next = sent; return info; }
    return sent;
}
