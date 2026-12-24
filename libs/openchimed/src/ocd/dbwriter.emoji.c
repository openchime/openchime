/* The database writer (dbwriter.h): the workspace's custom emoji. */

#include "ocd/dbwriter.priv.h"
#include "ocd/config.h"
#include "ocd/webapi.h"

/* Custom emoji (REQ-072).
 *
 * The catalogue is small and is answered whole: a partial one means a message whose
 * emoji renders on one client and not another, which is worse than a slightly larger
 * frame. The name is the identity (`:shipit:` must mean one image workspace-wide),
 * lowercased and validated here rather than trusted — a name with a colon in it would
 * be unparseable in a message body, and one with an uppercase letter would make
 * `:Shipit:` and `:shipit:` two different emoji.
 */
static int emoji_name_ok(const char *n, char *out, size_t cap) {
    if (!n || !n[0]) return 0;
    size_t at = 0;
    for (const char *p = n; *p; p++) {
        char c = *p;
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        int ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '+';
        if (!ok) return 0;
        if (at + 1 >= cap) return 0;
        out[at++] = c;
    }
    out[at] = '\0';
    return at > 0;
}

static void owh_emoji(sqlite3 *db, const char *subtype, const char *name, const char *old, const char *names);

/* Is `name` an old name some emoji keeps? */
static int emoji_alias_taken(sqlite3 *db, const char *name) {
    sqlite3_stmt *st = NULL;
    int yes = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM custom_emoji_aliases WHERE alias=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
        yes = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return yes;
}

static int64_t emoji_count(sqlite3 *db, const char *sql, const char *arg) {
    sqlite3_stmt *st = NULL;
    int64_t n = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        if (arg) sqlite3_bind_text(st, 1, arg, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return n;
}

static void build_emoji_list(sqlite3 *db, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT name, attachment_id, created_by, created_at_ms FROM custom_emoji ORDER BY name LIMIT ?;",
        -1, &st, NULL);
    sqlite3_bind_int(st, 1, (int)OCW_MAX_CUSTOM_EMOJI);
    size_t cap = 16, n = 0;
    ocd_emoji_row *arr = malloc(cap * sizeof *arr);
    while (arr && sqlite3_step(st) == SQLITE_ROW) {
        if (n == cap) { cap *= 2; ocd_emoji_row *g = realloc(arr, cap * sizeof *arr); if (!g) break; arr = g; }
        memset(&arr[n], 0, sizeof arr[n]);
        arr[n].name          = strdup((const char *)sqlite3_column_text(st, 0));
        arr[n].attachment_id = (uint64_t)sqlite3_column_int64(st, 1);
        arr[n].created_by    = (uint64_t)sqlite3_column_int64(st, 2);
        arr[n].created_at    = (uint64_t)sqlite3_column_int64(st, 3);
        n++;
    }
    sqlite3_finalize(st);
    /* Each one's old names, oldest first (REQ-072). */
    for (size_t i = 0; i < n; i++) {
        if (sqlite3_prepare_v2(db, "SELECT alias FROM custom_emoji_aliases WHERE name=?1 ORDER BY rowid LIMIT ?2;",
                               -1, &st, NULL) != SQLITE_OK) break;
        sqlite3_bind_text(st, 1, arr[i].name ? arr[i].name : "", -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 2, (int)OCW_MAX_EMOJI_ALIASES);
        while (arr[i].n_aliases < OCW_MAX_EMOJI_ALIASES && sqlite3_step(st) == SQLITE_ROW)
            arr[i].aliases[arr[i].n_aliases++] = strdup((const char *)sqlite3_column_text(st, 0));
        sqlite3_finalize(st);
    }
    r->elist = arr;
    r->n_elist = n;
    r->type = OCD_RES_EMOJI_LIST;
}

ocd_dbres *ocd_dbw_process_list_emoji(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    build_emoji_list(db, r);
    return r;
}

ocd_dbres *ocd_dbw_process_add_emoji(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;

    char name[OCW_EMOJI_NAME_MAX + 1];   /* the name, 48 bytes at most, and its terminator */
    if (!emoji_name_ok(j->ch_name, name, sizeof name)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_MALFORMED_FRAME; return r;
    }
    /* Who may add one is the workspace's configuration
     * (OPENCHIME_CUSTOM_EMOJI_ADD): everyone, or owners and admins. */
    if (ocd_config_get()->custom_emoji_add == 1) {
        uint8_t role = OCW_ROLE_MEMBER;
        if (!ocd_dbw_user_role(db, j->user_id, &role) || role < OCW_ROLE_ADMIN) {
            r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
        }
    }
    /* The image must exist, be finalized, be an image, and be one THIS user
     * uploaded — the same rule as an avatar and for the same reason: an
     * emoji is readable workspace-wide, so the id has to be one the setter was
     * entitled to. */
    sqlite3_stmt *ck = NULL;
    int ok = 0;
    sqlite3_prepare_v2(db,
        "SELECT 1 FROM attachments WHERE id=?1 AND uploader_id=?2 "
        "  AND size > 0 AND mime LIKE 'image/%';", -1, &ck, NULL);
    sqlite3_bind_int64(ck, 1, (sqlite3_int64)j->message_id);
    sqlite3_bind_int64(ck, 2, (sqlite3_int64)j->user_id);
    ok = (sqlite3_step(ck) == SQLITE_ROW);
    sqlite3_finalize(ck);
    if (!ok) { r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_UNKNOWN_ATTACHMENT; return r; }

    sqlite3_stmt *st = NULL;
    /* An old name an emoji keeps (REQ-072) is taken: it already shows that
     * emoji's image in the messages that used it. */
    if (emoji_alias_taken(db, name)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_CHANNEL_EXISTS; return r;
    }
    /* At most OCW_MAX_CUSTOM_EMOJI: the list sends that many, and one past it
     * would be kept where no picker could ever show it. */
    {
        sqlite3_stmt *cq = NULL;
        int have = 0;
        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM custom_emoji;", -1, &cq, NULL) == SQLITE_OK &&
            sqlite3_step(cq) == SQLITE_ROW) have = sqlite3_column_int(cq, 0);
        sqlite3_finalize(cq);
        if (have >= (int)OCW_MAX_CUSTOM_EMOJI) { r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_EMOJI_LIMIT; return r; }
    }
    /* INSERT, not upsert: silently replacing an existing emoji changes what every
     * message already containing that shortcode means. A rename keeps the old
     * name as an alias (RENAME_EMOJI). */
    sqlite3_prepare_v2(db,
        "INSERT INTO custom_emoji(name, attachment_id, created_by, created_at_ms) "
        "VALUES(?1, ?2, ?3, ?4);", -1, &st, NULL);
    sqlite3_bind_text (st, 1, name, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->message_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_CHANNEL_EXISTS; return r;
    }
    owh_emoji(db, "add", name, NULL, NULL);
    build_emoji_list(db, r);
    r->ch_fanout = 1;          /* everyone's picker should learn about it */
    return r;
}

/* emoji_changed, Slack's (WEBHOOKS.md): `subtype` "add" (`name` and its
 * image), "rename" (`old` to `name`, its image) or "remove" (`names`, a JSON
 * array), to whoever takes it. The image's address is the workspace's
 * (OPENCHIME_EMAIL_LINKS) when it is set, else its path. */
static void owh_emoji(sqlite3 *db, const char *subtype, const char *name, const char *old, const char *names) {
    size_t n = 0;
    uint64_t *ids = ocd_dbw_owh_wanted(db, 0, "emoji_changed", &n);
    if (!n) { free(ids); return; }
    char ets[32];
    ocd_dbw_owh_event_ts(ets);
    owh_sb b = { 0 };
    ocd_dbw_sb_fmt(&b, "{\"type\":\"emoji_changed\",\"subtype\":\"%s\"", subtype);
    if (names) {
        ocd_dbw_sb_str(&b, ",\"names\":");
        ocd_dbw_sb_str(&b, names);
    } else {
        long long file = 0;
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, "SELECT attachment_id FROM custom_emoji WHERE name=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) file = sqlite3_column_int64(st, 0);
        }
        sqlite3_finalize(st);
        const char *links = ocd_config_get()->email.links;
        char url[400];
        snprintf(url, sizeof url, "%s" OCD_WEBAPI_FILE_PATH "F%lld", links && !strncmp(links, "https://", 8) ? links : "", file);
        if (old) {
            ocd_dbw_sb_str(&b, ",\"old_name\":");
            ocd_dbw_sb_jstr(&b, old);
            ocd_dbw_sb_str(&b, ",\"new_name\":");
        } else ocd_dbw_sb_str(&b, ",\"name\":");
        ocd_dbw_sb_jstr(&b, name);
        ocd_dbw_sb_str(&b, ",\"value\":");
        ocd_dbw_sb_jstr(&b, url);
    }
    ocd_dbw_sb_fmt(&b, ",\"event_ts\":\"%s\"}", ets);
    if (!b.bad) ocd_dbw_owh_queue(db, ids, n, b.p);
    free(b.p);
    free(ids);
}

ocd_dbres *ocd_dbw_process_delete_emoji(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    char name[OCW_EMOJI_NAME_MAX + 1];   /* the name, 48 bytes at most, and its terminator */
    if (!emoji_name_ok(j->ch_name, name, sizeof name)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_MALFORMED_FRAME; return r;
    }
    /* The creator or an admin. A shortcode is workspace-wide, so letting anyone
     * delete one lets anyone break every message that used it. */
    uint8_t role = OCW_ROLE_MEMBER;
    ocd_dbw_user_role(db, j->user_id, &role);
    sqlite3_stmt *st = NULL;
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    /* Its names, the old ones it keeps too, for emoji_changed. */
    owh_sb gone = { 0 };
    ocd_dbw_sb_str(&gone, "[");
    ocd_dbw_sb_jstr(&gone, name);
    if (sqlite3_prepare_v2(db, "SELECT alias FROM custom_emoji_aliases WHERE name=?1 ORDER BY alias;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
        while (sqlite3_step(st) == SQLITE_ROW) {
            ocd_dbw_sb_str(&gone, ",");
            ocd_dbw_sb_jstr(&gone, (const char *)sqlite3_column_text(st, 0));
        }
    }
    sqlite3_finalize(st);
    st = NULL;
    ocd_dbw_sb_str(&gone, "]");
    sqlite3_prepare_v2(db,
        "DELETE FROM custom_emoji_aliases WHERE name IN "
        "  (SELECT name FROM custom_emoji WHERE name=?1 AND (?2 = 1 OR created_by=?3));",
        -1, &st, NULL);
    sqlite3_bind_text (st, 1, name, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int  (st, 2, role >= OCW_ROLE_ADMIN ? 1 : 0);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
    sqlite3_prepare_v2(db,
        "DELETE FROM custom_emoji WHERE name=?1 AND (?2 = 1 OR created_by=?3);",
        -1, &st, NULL);
    sqlite3_bind_text (st, 1, name, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int  (st, 2, role >= OCW_ROLE_ADMIN ? 1 : 0);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
    if (sqlite3_changes(db) == 0) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        free(gone.p);
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    if (!gone.bad) owh_emoji(db, "remove", NULL, NULL, gone.p);
    free(gone.p);
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    build_emoji_list(db, r);
    r->ch_fanout = 1;
    return r;
}

/* Rename a custom emoji (REQ-072): whoever may delete it. The old name becomes
 * an alias of the same image, and the aliases it had follow it, so nothing that
 * used any of them breaks. A name an emoji or an alias holds is taken. */
ocd_dbres *ocd_dbw_process_rename_emoji(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    char from[OCW_EMOJI_NAME_MAX + 1], to[OCW_EMOJI_NAME_MAX + 1];
    if (!emoji_name_ok(j->ch_name, from, sizeof from) || !emoji_name_ok(j->pf_name, to, sizeof to)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_MALFORMED_FRAME; return r;
    }
    uint8_t role = OCW_ROLE_MEMBER;
    ocd_dbw_user_role(db, j->user_id, &role);
    sqlite3_stmt *st = NULL;
    int may = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM custom_emoji WHERE name=?1 AND (?2 = 1 OR created_by=?3);",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text (st, 1, from, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int  (st, 2, role >= OCW_ROLE_ADMIN ? 1 : 0);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
        may = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    if (!may) { r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r; }
    if (strcmp(from, to) == 0) { build_emoji_list(db, r); return r; }   /* nothing to do */
    if (emoji_count(db, "SELECT COUNT(*) FROM custom_emoji WHERE name=?1;", to) || emoji_alias_taken(db, to)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_CHANNEL_EXISTS; return r;
    }
    if (emoji_count(db, "SELECT COUNT(*) FROM custom_emoji_aliases WHERE name=?1;", from) + 1 > OCW_MAX_EMOJI_ALIASES ||
        emoji_count(db, "SELECT COUNT(*) FROM custom_emoji_aliases;", NULL) + 1 > OCW_MAX_EMOJI_ALIASES_TOTAL) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_EMOJI_ALIAS_LIMIT; return r;
    }
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    int ok = 1;
    static const char *const sql[] = {
        "UPDATE custom_emoji SET name=?2 WHERE name=?1;",
        /* The cascade already moved them; said again so it holds without it. */
        "UPDATE custom_emoji_aliases SET name=?2 WHERE name=?1;",
        "INSERT INTO custom_emoji_aliases(alias, name) VALUES(?1, ?2);",
    };
    for (size_t i = 0; ok && i < sizeof sql / sizeof sql[0]; i++) {
        st = NULL;
        if (sqlite3_prepare_v2(db, sql[i], -1, &st, NULL) != SQLITE_OK) { ok = 0; break; }
        sqlite3_bind_text(st, 1, from, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, to, -1, SQLITE_TRANSIENT);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
    }
    if (ok) owh_emoji(db, "rename", to, from, NULL);
    sqlite3_exec(db, ok ? "COMMIT;" : "ROLLBACK;", NULL, NULL, NULL);
    if (!ok) { r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }
    build_emoji_list(db, r);
    r->ch_fanout = 1;          /* every picker and every message follows the name */
    return r;
}
