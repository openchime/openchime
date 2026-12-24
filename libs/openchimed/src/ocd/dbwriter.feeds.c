/* The DB writer (dbwriter.h): a channel's RSS and Atom feeds (REQ-403). Its
 * managers, admins and owners add and remove them; every member reads the
 * list. The net loop asks for the feeds whose time has come; the feed worker
 * (feed_worker.h) fetches each and hands back what it found, whose new items
 * are posted here under the feed's title, as the workspace's notices are. */

#include "ocd/activity.h"
#include "ocd/dbwriter.priv.h"


static ocd_dbres *feed_res(const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    r->channel_id = j->channel_id;
    return r;
}

static ocd_dbres *feed_err(ocd_dbres *r, uint16_t code) {
    r->type = OCD_RES_FEED_ERR;
    r->err_code = code;
    return r;
}

/* The channel's feeds into `r`, in the order they were added. */
static void feeds_load(sqlite3 *db, uint64_t channel_id, ocd_dbres *r) {
    r->type = OCD_RES_CHANNEL_FEEDS;
    r->channel_id = channel_id;
    r->feeds = calloc(OCW_MAX_CHANNEL_FEEDS, sizeof *r->feeds);
    if (!r->feeds) return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT id, url, title, COALESCE(added_by,0), paused, last_ok_ms FROM channel_feeds "
                               "WHERE channel_id=?1 ORDER BY id LIMIT ?2;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    sqlite3_bind_int  (st, 2, (int)OCW_MAX_CHANNEL_FEEDS);
    while (r->n_feeds < OCW_MAX_CHANNEL_FEEDS && sqlite3_step(st) == SQLITE_ROW) {
        struct ocd_feed_row *f = &r->feeds[r->n_feeds++];
        const unsigned char *u = sqlite3_column_text(st, 1), *t = sqlite3_column_text(st, 2);
        f->id = (uint64_t)sqlite3_column_int64(st, 0);
        f->url = strdup(u ? (const char *)u : "");
        f->title = strdup(t ? (const char *)t : "");
        f->added_by = (uint64_t)sqlite3_column_int64(st, 3);
        f->paused = (uint8_t)(sqlite3_column_int(st, 4) != 0);
        f->last_ok_ms = (uint64_t)sqlite3_column_int64(st, 5);
    }
    sqlite3_finalize(st);
}

ocd_dbres *ocd_dbw_process_list_channel_feeds(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = feed_res(j);
    if (!r) return NULL;
    if (!ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) return feed_err(r, OCW_ERR_NOT_A_MEMBER);
    feeds_load(db, j->channel_id, r);
    return r;
}

/* An address a feed can be: http or https with a host, at most
 * OCW_FEED_URL_MAX bytes, nothing in it below a space. Whether the host is
 * public, and reachable, is the fetcher's to decide (unfurl.h), as it resolves
 * it at each fetch. */
static int feed_url_ok(const char *u) {
    if (!u) return 0;
    size_t n = strlen(u);
    if (n == 0 || n > OCW_FEED_URL_MAX) return 0;
    for (size_t i = 0; i < n; i++) if ((unsigned char)u[i] <= 0x20 || u[i] == 0x7F) return 0;
    size_t at = !strncasecmp(u, "https://", 8) ? 8 : !strncasecmp(u, "http://", 7) ? 7 : 0;
    if (!at) return 0;
    /* The authority: no user part, and a host before any port, path, query or fragment. */
    size_t end = at + strcspn(u + at, "/?#");
    if (memchr(u + at, '@', end - at)) return 0;
    size_t host = strcspn(u + at, ":/?#");
    return host > 0;
}

static int64_t feeds_count(sqlite3 *db, uint64_t channel_id) {
    sqlite3_stmt *st = NULL;
    int64_t n = 0;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM channel_feeds WHERE channel_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
        if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return n;
}

ocd_dbres *ocd_dbw_process_set_channel_feed(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = feed_res(j);
    if (!r) return NULL;
    /* A channel, not a DM, that they may manage. */
    sqlite3_stmt *st = NULL;
    int is_channel = 0;
    if (sqlite3_prepare_v2(db, "SELECT kind='channel' FROM channels WHERE id=?1 AND call_id IS NULL;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
        if (sqlite3_step(st) == SQLITE_ROW) is_channel = sqlite3_column_int(st, 0);
        else { sqlite3_finalize(st); return feed_err(r, OCW_ERR_UNKNOWN_CHANNEL); }
    }
    sqlite3_finalize(st);
    if (!is_channel || !ocd_dbw_channel_read_access(db, j->channel_id, j->user_id) ||
        !ocd_dbw_may_manage_channel(db, j->channel_id, j->user_id))
        return feed_err(r, OCW_ERR_FORBIDDEN);
    char what[OCW_FEED_URL_MAX + 32];
    if (j->feed_op == OCW_FEED_ADD) {
        if (!feed_url_ok(j->feed_url)) return feed_err(r, OCW_ERR_FEED_INVALID);
        if (feeds_count(db, j->channel_id) >= (int64_t)OCW_MAX_CHANNEL_FEEDS) return feed_err(r, OCW_ERR_FEED_LIMIT);
        int ok = 0;
        if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO channel_feeds(channel_id, url, added_by, added_at_ms) "
                                   "VALUES(?1, ?2, ?3, ?4);", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
            sqlite3_bind_text (st, 2, j->feed_url, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
            ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
        }
        sqlite3_finalize(st);
        if (!ok) return feed_err(r, OCW_ERR_FEED_INVALID);   /* already followed */
        snprintf(what, sizeof what, "added %s", j->feed_url);
    } else if (j->feed_op == OCW_FEED_REMOVE) {
        char *url = NULL;
        if (sqlite3_prepare_v2(db, "SELECT url FROM channel_feeds WHERE id=?1 AND channel_id=?2;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->feed_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
            if (sqlite3_step(st) == SQLITE_ROW) url = strdup((const char *)sqlite3_column_text(st, 0));
        }
        sqlite3_finalize(st);
        if (!url) return feed_err(r, OCW_ERR_FEED_INVALID);
        if (sqlite3_prepare_v2(db, "DELETE FROM channel_feeds WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->feed_id);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        snprintf(what, sizeof what, "removed %s", url);
        free(url);
    } else {
        return feed_err(r, OCW_ERR_FEED_INVALID);
    }
    ocd_dbw_audit_actor_in(db, OCD_AUDIT_ADMIN, "channel.feed", j->user_id, j->channel_id, 0, what, 1, NULL);
    if (ocd_config_get()->notice_channel_changes) {
        char *who = ocd_dbw_audit_name_of(db, j->user_id);
        ocd_dbw_notice_channel(db, j->channel_id, "@%s %s the feed %s.", who ? who : "someone",
                               j->feed_op == OCW_FEED_ADD ? "added" : "removed", what + (j->feed_op == OCW_FEED_ADD ? 6 : 8));
        free(who);
    }
    feeds_load(db, j->channel_id, r);
    r->ch_fanout = 1;
    ocd_dbw_load_members(db, j->channel_id, r);
    return r;
}

ocd_dbres *ocd_dbw_process_feeds_due(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = feed_res(j);
    if (!r) return NULL;
    r->type = OCD_RES_FEEDS_DUE;
    int limit = j->feed_limit ? j->feed_limit : 8;
    int mins = ocd_config_get()->feed_interval_min;
    if (mins < 5 || mins > 1440) mins = 15;
    uint64_t now = dbw_now_ms(), every = (uint64_t)mins * 60000u;
    r->feed_due = calloc((size_t)limit, sizeof *r->feed_due);
    if (!r->feed_due) return r;
    sqlite3_stmt *st = NULL;
    /* Not paused, its time come, in an unarchived channel; the longest waiting first. */
    if (sqlite3_prepare_v2(db,
            "SELECT f.id, f.url, f.etag, f.last_modified, f.last_item_id FROM channel_feeds f "
            "  JOIN channels c ON c.id = f.channel_id "
            " WHERE f.paused=0 AND c.archived_at_ms IS NULL AND (f.last_polled_ms = 0 OR f.last_polled_ms <= ?1) "
            " ORDER BY f.last_polled_ms, f.id LIMIT ?2;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return r;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)(now > every ? now - every : 0));
    sqlite3_bind_int  (st, 2, limit);
    while ((int)r->n_feed_due < limit && sqlite3_step(st) == SQLITE_ROW) {
        struct ocd_feed_due_row *d = &r->feed_due[r->n_feed_due++];
        d->id = (uint64_t)sqlite3_column_int64(st, 0);
        d->url = strdup((const char *)sqlite3_column_text(st, 1));
        d->etag = strdup((const char *)sqlite3_column_text(st, 2));
        d->last_modified = strdup((const char *)sqlite3_column_text(st, 3));
        d->last_item = strdup((const char *)sqlite3_column_text(st, 4));
    }
    sqlite3_finalize(st);
    /* Taken: not due again until a whole interval from now, whatever the fetch does. */
    for (size_t i = 0; i < r->n_feed_due; i++) {
        if (sqlite3_prepare_v2(db, "UPDATE channel_feeds SET last_polled_ms=?2 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)r->feed_due[i].id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)now);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
    }
    /* When the next feed is due, for the activity (activity.h): an interval after its last poll. */
    st = NULL;                                  /* the statements above are finalized */
    uint64_t next = 0;
    if (ocd_activity_on() && sqlite3_prepare_v2(db,
            "SELECT MIN(f.last_polled_ms) FROM channel_feeds f JOIN channels c ON c.id = f.channel_id "
            " WHERE f.paused=0 AND c.archived_at_ms IS NULL;", -1, &st, NULL) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL) {
        uint64_t last = (uint64_t)sqlite3_column_int64(st, 0);
        next = last ? last + every : now;
    }
    sqlite3_finalize(st);
    ocd_activity_wake_at(OCD_WAKE_FEEDS, next);
    return r;
}

ocd_dbres *ocd_dbw_process_feed_store(sqlite3 *db, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    uint64_t cid = 0;
    int failures = 0, paused = 0;
    char *title = NULL, *url = NULL;
    if (sqlite3_prepare_v2(db, "SELECT channel_id, failures, paused, title, url FROM channel_feeds WHERE id=?1;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->feed_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            cid = (uint64_t)sqlite3_column_int64(st, 0);
            failures = sqlite3_column_int(st, 1);
            paused = sqlite3_column_int(st, 2);
            title = strdup((const char *)sqlite3_column_text(st, 3));
            url = strdup((const char *)sqlite3_column_text(st, 4));
        }
    }
    sqlite3_finalize(st);
    if (!cid || paused) { free(title); free(url); return NULL; }   /* removed, or paused, meanwhile */
    int changed = 0;                    /* the list as members see it */
    uint64_t now = dbw_now_ms();
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    if (j->feed_outcome == OCD_FEED_FAILED) {
        failures++;
        int stop = failures >= OCD_FEED_FAILURES_MAX;
        if (sqlite3_prepare_v2(db, "UPDATE channel_feeds SET failures=?2, paused=?3 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->feed_id);
            sqlite3_bind_int  (st, 2, failures);
            sqlite3_bind_int  (st, 3, stop);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        if (stop) {
            ocd_dbw_notice_channel(db, cid, "The feed %s could not be fetched %d times in a row, so it is paused. "
                                   "Remove it and add it again to start it.", title && title[0] ? title : url, OCD_FEED_FAILURES_MAX);
            changed = 1;
        }
    } else {
        const char *nt = j->feed_title && j->feed_title[0] ? j->feed_title : NULL;
        if (nt && (!title || strcmp(title, nt))) changed = 1;
        if (sqlite3_prepare_v2(db, "UPDATE channel_feeds SET failures=0, last_ok_ms=?2, "
                                   " etag=CASE WHEN ?3 IS NULL THEN etag ELSE ?3 END, "
                                   " last_modified=CASE WHEN ?4 IS NULL THEN last_modified ELSE ?4 END, "
                                   " title=CASE WHEN ?5 IS NULL THEN title ELSE ?5 END, "
                                   " last_item_id=CASE WHEN ?6 IS NULL OR ?6='' THEN last_item_id ELSE ?6 END "
                                   "WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->feed_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)now);
            if (j->feed_etag) sqlite3_bind_text(st, 3, j->feed_etag, -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 3);
            if (j->feed_lm) sqlite3_bind_text(st, 4, j->feed_lm, -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 4);
            if (nt) sqlite3_bind_text(st, 5, nt, -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 5);
            if (j->feed_last_item) sqlite3_bind_text(st, 6, j->feed_last_item, -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 6);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        if (failures) changed = 1;      /* it answers again */
        /* The new items, oldest first, under the feed's title; an archived channel takes none. */
        const char *name = nt ? nt : title && title[0] ? title : url;
        if (j->feed_outcome == OCD_FEED_OK && !ocd_dbw_channel_is_archived(db, cid)) {
            for (int i = 0; j->feed_posts && i < j->feed_n_posts; i++)
                if (j->feed_posts[i]) ocd_dbw_notice_post_as(db, cid, name, j->feed_posts[i], strlen(j->feed_posts[i]));
            if (j->feed_more > 0) {
                char more[64];
                int n = snprintf(more, sizeof more, "\xE2\x80\xA6" "and %d more.", j->feed_more);
                if (n > 0) ocd_dbw_notice_post_as(db, cid, name, more, (size_t)n);
            }
        }
    }
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    free(title); free(url);
    if (!changed) return NULL;
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    feeds_load(db, cid, r);
    r->ch_fanout = 1;
    ocd_dbw_load_members(db, cid, r);
    return r;
}
