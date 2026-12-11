/* Reminders for oneself, another person or a channel, once or repeating
 * (REQ-283): kept by their creator, posted by the workspace's own sender when
 * due, and moved on to their next time in the creator's time zone. */
#include "ocd/dbwriter.priv.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *const REPEAT[] = { "none", "daily", "weekdays", "weekly", "monthly" };

static uint8_t repeat_of(const char *s) {
    for (uint8_t i = 0; i < 5; i++) if (s && !strcmp(s, REPEAT[i])) return i;
    return OCW_REPEAT_NONE;
}

static int days_in(int year, int mon) {   /* mon 0-11 */
    static const int d[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    return mon == 1 && leap ? 29 : d[mon];
}

uint64_t ocd_dbw_reminder_next(uint64_t at, uint8_t repeat, int tz_min, int anchor_day) {
    if (repeat == OCW_REPEAT_NONE || repeat > OCW_REPEAT_MONTHLY) return at;
    int64_t local = (int64_t)(at / 1000) + (int64_t)tz_min * 60;
    time_t t = (time_t)local;
    struct tm tv;
    if (!gmtime_r(&t, &tv)) return at;
    if (repeat == OCW_REPEAT_DAILY) tv.tm_mday += 1;
    else if (repeat == OCW_REPEAT_WEEKLY) tv.tm_mday += 7;
    else if (repeat == OCW_REPEAT_WEEKDAYS) {
        int add = tv.tm_wday == 5 ? 3 : tv.tm_wday == 6 ? 2 : 1;   /* Friday and Saturday: on to Monday */
        tv.tm_mday += add;
    } else {
        tv.tm_mon += 1;
        if (tv.tm_mon > 11) { tv.tm_mon = 0; tv.tm_year += 1; }
        int dim = days_in(tv.tm_year + 1900, tv.tm_mon);
        tv.tm_mday = anchor_day > dim ? dim : anchor_day;
    }
    tv.tm_isdst = 0;
    int64_t next = (int64_t)timegm(&tv) - (int64_t)tz_min * 60;
    return (uint64_t)next * 1000 + at % 1000;
}

static int tz_of(sqlite3 *db, uint64_t uid) {
    sqlite3_stmt *st = NULL;
    int tz = 0;
    if (sqlite3_prepare_v2(db, "SELECT tz_offset_min FROM users WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        if (sqlite3_step(st) == SQLITE_ROW) tz = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    return tz;
}

/* Someone a reminder may go to: a person of the workspace, not removed, not
 * its own sender. */
static int person_ok(sqlite3 *db, uint64_t uid) {
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE id=?1 AND disabled=0 AND is_system=0;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        ok = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return ok;
}

/* A channel the creator may post in: there, not archived, and theirs or public.
 * Checked without the post path's joining a public channel on the way. */
static int channel_ok(sqlite3 *db, uint64_t cid, uint64_t creator) {
    uint8_t is_public = 0;
    if (!cid || !ocd_dbw_channel_exists(db, cid, &is_public) || ocd_dbw_channel_is_archived(db, cid)) return 0;
    return ocd_dbw_is_member(db, cid, creator) || is_public;
}

/* The creator's reminders, soonest first, into `r`. */
static void load_list(sqlite3 *db, uint64_t creator, ocd_dbres *r) {
    r->type = OCD_RES_REMINDERS;
    r->user_id = creator;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT id, target_user_id, target_channel_id, message_id, next_at_ms, repeat, text "
                               "FROM reminders WHERE creator_id=?1 ORDER BY next_at_ms, id LIMIT ?2;", -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)creator);
    sqlite3_bind_int(st, 2, (int)OCW_MAX_REMINDERS);
    r->rem_rows = calloc(OCW_MAX_REMINDERS, sizeof *r->rem_rows);
    while (r->rem_rows && r->n_rem_rows < OCW_MAX_REMINDERS && sqlite3_step(st) == SQLITE_ROW) {
        struct ocd_reminder_row *e = &r->rem_rows[r->n_rem_rows];
        e->id = (uint64_t)sqlite3_column_int64(st, 0);
        e->target_user = (uint64_t)sqlite3_column_int64(st, 1);
        e->target_channel = (uint64_t)sqlite3_column_int64(st, 2);
        e->message_id = (uint64_t)sqlite3_column_int64(st, 3);
        e->next_at = (uint64_t)sqlite3_column_int64(st, 4);
        e->repeat = repeat_of((const char *)sqlite3_column_text(st, 5));
        const unsigned char *t = sqlite3_column_text(st, 6);
        e->text = strdup(t ? (const char *)t : "");
        r->n_rem_rows++;
    }
    sqlite3_finalize(st);
}

static ocd_dbres *refuse(ocd_dbres *r, uint16_t code) {
    r->type = OCD_RES_REMINDER_ERR; r->err_code = code; return r;
}

ocd_dbres *ocd_dbw_process_set_reminder(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    uint64_t creator = j->user_id, id = j->message_id;
    if (j->rem_op == OCW_REMINDER_LIST) { load_list(db, creator, r); return r; }
    sqlite3_stmt *st = NULL;
    if (id) {   /* only one's own */
        int mine = 0;
        if (sqlite3_prepare_v2(db, "SELECT 1 FROM reminders WHERE id=?1 AND creator_id=?2;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)creator);
            mine = sqlite3_step(st) == SQLITE_ROW;
        }
        sqlite3_finalize(st);
        if (!mine) return refuse(r, OCW_ERR_INVALID_REMINDER);
    }
    if (j->rem_op == OCW_REMINDER_DELETE) {
        if (!id) return refuse(r, OCW_ERR_INVALID_REMINDER);
        if (sqlite3_prepare_v2(db, "DELETE FROM reminders WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        load_list(db, creator, r);
        return r;
    }
    if (j->rem_op != OCW_REMINDER_SET) return refuse(r, OCW_ERR_INVALID_REMINDER);
    /* Exactly one target: a person (oneself included) or a channel one may post in. */
    size_t tl = j->rem_text ? strlen(j->rem_text) : 0;
    if (!tl || tl > OCW_REMINDER_TEXT_MAX || !j->rem_at || j->rem_repeat > OCW_REPEAT_MONTHLY ||
        (!!j->rem_user) == (!!j->rem_channel))
        return refuse(r, OCW_ERR_INVALID_REMINDER);
    if (j->rem_user && !person_ok(db, j->rem_user)) return refuse(r, OCW_ERR_INVALID_REMINDER);
    if (j->rem_channel && !channel_ok(db, j->rem_channel, creator)) return refuse(r, OCW_ERR_INVALID_REMINDER);
    if (j->rem_message) {   /* about a message the creator can read */
        uint64_t cid = 0;
        if (sqlite3_prepare_v2(db, "SELECT channel_id FROM messages WHERE id=?1 AND deleted_at_ms IS NULL;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->rem_message);
            if (sqlite3_step(st) == SQLITE_ROW) cid = (uint64_t)sqlite3_column_int64(st, 0);
        }
        sqlite3_finalize(st);
        if (!cid || !ocd_dbw_channel_read_access(db, cid, creator)) return refuse(r, OCW_ERR_INVALID_REMINDER);
    }
    if (!id) {   /* the cap, on adding */
        int64_t n = 0;
        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM reminders WHERE creator_id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)creator);
            if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
        }
        sqlite3_finalize(st);
        if (n >= (int64_t)OCW_MAX_REMINDERS) return refuse(r, OCW_ERR_INVALID_REMINDER);
    }
    /* The day of the month a monthly one keeps, in the creator's own zone. */
    int tz = tz_of(db, creator);
    time_t lt = (time_t)((int64_t)(j->rem_at / 1000) + (int64_t)tz * 60);
    struct tm tv;
    int anchor = gmtime_r(&lt, &tv) ? tv.tm_mday : 1;
    if (sqlite3_prepare_v2(db, id
            ? "UPDATE reminders SET target_user_id=?2, target_channel_id=?3, text=?4, message_id=?5, next_at_ms=?6, "
              "repeat=?7, anchor_day=?8 WHERE id=?1;"
            : "INSERT INTO reminders(creator_id, target_user_id, target_channel_id, text, message_id, next_at_ms, "
              "repeat, anchor_day, created_at_ms) VALUES(?9, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?10);", -1, &st, NULL) == SQLITE_OK) {
        if (id) sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->rem_user);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->rem_channel);
        sqlite3_bind_text(st, 4, j->rem_text, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)j->rem_message);
        sqlite3_bind_int64(st, 6, (sqlite3_int64)j->rem_at);
        sqlite3_bind_text(st, 7, REPEAT[j->rem_repeat], -1, SQLITE_STATIC);
        sqlite3_bind_int(st, 8, anchor);
        if (!id) {
            sqlite3_bind_int64(st, 9, (sqlite3_int64)creator);
            sqlite3_bind_int64(st, 10, (sqlite3_int64)dbw_now_ms());
        }
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    load_list(db, creator, r);
    return r;
}

/* The reminders due now, posted and moved on (or removed): run from the
 * reminder sweep. Each creator whose list changed gets it again, chained on
 * `out`. */
void ocd_dbw_fire_due_reminders(sqlite3 *db, uint64_t now, ocd_dbres ***tail) {
    typedef struct { uint64_t id, creator, user, channel, at; uint8_t repeat; int anchor; char *text; } due;
    due d[32];
    size_t n = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT id, creator_id, target_user_id, target_channel_id, next_at_ms, repeat, anchor_day, text "
                               "FROM reminders WHERE next_at_ms <= ?1 ORDER BY next_at_ms LIMIT 32;", -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)now);
    while (n < 32 && sqlite3_step(st) == SQLITE_ROW) {
        d[n].id = (uint64_t)sqlite3_column_int64(st, 0);
        d[n].creator = (uint64_t)sqlite3_column_int64(st, 1);
        d[n].user = (uint64_t)sqlite3_column_int64(st, 2);
        d[n].channel = (uint64_t)sqlite3_column_int64(st, 3);
        d[n].at = (uint64_t)sqlite3_column_int64(st, 4);
        d[n].repeat = repeat_of((const char *)sqlite3_column_text(st, 5));
        d[n].anchor = sqlite3_column_int(st, 6);
        const unsigned char *t = sqlite3_column_text(st, 7);
        d[n].text = strdup(t ? (const char *)t : "");
        n++;
    }
    sqlite3_finalize(st);
    for (size_t i = 0; i < n; i++) {
        char who[80] = "someone";
        if (sqlite3_prepare_v2(db, "SELECT display_name FROM users WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)d[i].creator);
            if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0))
                snprintf(who, sizeof who, "%s", (const char *)sqlite3_column_text(st, 0));
        }
        sqlite3_finalize(st);
        /* Still a target that can be reminded, or the creator is told and it goes. */
        int live = d[i].user ? person_ok(db, d[i].user) : channel_ok(db, d[i].channel, d[i].creator);
        if (!live) {
            ocd_dbw_notice_person(db, d[i].creator, d[i].user
                ? "Your reminder \"%.120s\" was removed: the person it was for has left."
                : "Your reminder \"%.120s\" was removed: you can no longer post in its channel.", d[i].text);
        } else if (d[i].user) {
            ocd_dbw_notice_person(db, d[i].user, "Reminder from @%s: %s", who, d[i].text);
        } else {
            ocd_dbw_notice_channel(db, d[i].channel, "Reminder from @%s: %s", who, d[i].text);
        }
        uint64_t next = 0;
        if (live && d[i].repeat != OCW_REPEAT_NONE) {
            int tz = tz_of(db, d[i].creator);
            next = d[i].at;
            do next = ocd_dbw_reminder_next(next, d[i].repeat, tz, d[i].anchor); while (next <= now);
        }
        if (sqlite3_prepare_v2(db, next ? "UPDATE reminders SET next_at_ms=?2 WHERE id=?1;"
                                        : "DELETE FROM reminders WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)d[i].id);
            if (next) sqlite3_bind_int64(st, 2, (sqlite3_int64)next);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        free(d[i].text);
        ocd_dbres *lr = calloc(1, sizeof *lr);
        if (lr) { load_list(db, d[i].creator, lr); **tail = lr; *tail = &lr->next; }
    }
}
