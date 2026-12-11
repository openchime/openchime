/* The database writer (dbwriter.h): search channels (SEARCH-CHANNELS.md). A
 * search channel is a channels row of kind 'search' and a search_channels row
 * holding its query, its scope and its creator. What it shows is never stored:
 * a page of it runs its query (dbwriter.history.c), and a message just posted
 * is asked of each query whose scope could hold it, one row at a time,
 * through the same FTS5 index (ocd_dbw_search_hits). */

#include "ocd/dbwriter.priv.h"

uint8_t ocd_dbw_kind_code(const char *kind) {
    if (kind && !strcmp(kind, "dm")) return OCW_CHANNEL_KIND_DM;
    if (kind && !strcmp(kind, "search")) return OCW_CHANNEL_KIND_SEARCH;
    return OCW_CHANNEL_KIND;
}

int ocd_dbw_search_channel(sqlite3 *db, uint64_t ch, char *query, size_t qcap, int *scope, uint64_t *creator) {
    sqlite3_stmt *st = NULL;
    int found = 0;
    if (sqlite3_prepare_v2(db, "SELECT s.query, s.scope, s.created_by FROM search_channels s JOIN channels c ON c.id=s.channel_id "
                               "WHERE s.channel_id=?1 AND c.kind='search';", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)ch);
        if (sqlite3_step(st) == SQLITE_ROW) {
            found = 1;
            if (query && qcap) snprintf(query, qcap, "%s", sqlite3_column_text(st, 0) ? (const char *)sqlite3_column_text(st, 0) : "");
            if (scope) *scope = sqlite3_column_int(st, 1);
            if (creator) *creator = (uint64_t)sqlite3_column_int64(st, 2);
        }
    }
    sqlite3_finalize(st);
    return found;
}

/* A query a search channel may hold: not blank, within its cap, and one the
 * index reads. The match it is read as into `fts`; 0, or the error. */
static uint16_t query_check(sqlite3 *db, const char *q, size_t n, char *fts, size_t cap) {
    if (!q || n == 0 || n > OCW_SEARCH_QUERY_MAX || memchr(q, '\0', n)) return OCW_ERR_SEARCH_QUERY;
    if (ocd_dbw_build_fts_query(db, q, n, fts, cap) == 0) return OCW_ERR_SEARCH_QUERY;
    sqlite3_stmt *st = NULL;
    int ok = sqlite3_prepare_v2(db, "SELECT 1 FROM messages_fts WHERE messages_fts MATCH ?1 LIMIT 1;", -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_text(st, 1, fts, -1, SQLITE_STATIC);
        int rc = sqlite3_step(st);
        ok = rc == SQLITE_ROW || rc == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    return ok ? 0 : OCW_ERR_SEARCH_QUERY;
}

static int load_member_ids(sqlite3 *db, uint64_t ch, uint64_t **out, size_t *n) {
    *out = NULL; *n = 0;
    sqlite3_stmt *st = NULL;
    size_t cap = 0;
    if (sqlite3_prepare_v2(db, "SELECT user_id FROM channel_members WHERE channel_id=?1;", -1, &st, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)ch);
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (*n == cap) {
            size_t nc = cap ? cap * 2 : 8;
            uint64_t *g = realloc(*out, nc * sizeof *g);
            if (!g) break;
            *out = g; cap = nc;
        }
        (*out)[(*n)++] = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return 0;
}

/* The result's search channel: its row as CHANNEL_INFO tells it, its query,
 * and the members to tell. */
static void fill_result(sqlite3 *db, ocd_dbres *r, uint64_t ch, uint64_t actor) {
    char q[OCW_SEARCH_QUERY_MAX + 1];
    int scope = 0;
    uint64_t creator = 0;
    r->type = OCD_RES_SEARCH_CHANNEL;
    ocd_dbw_load_channel_info(db, ch, actor, r);
    if (ocd_dbw_search_channel(db, ch, q, sizeof q, &scope, &creator)) {
        r->sc_query = strdup(q);
        r->sc_scope = (uint8_t)scope;
        r->sc_creator = creator;
    }
    load_member_ids(db, ch, &r->members, &r->n_members);
}

ocd_dbres *ocd_dbw_process_create_search_channel(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_CHANNEL_ERR;
    char fts[1024];
    uint16_t bad = query_check(db, (const char *)j->body, j->body_len, fts, sizeof fts);
    if (!bad && j->sc_scope != OCW_SEARCH_SCOPE_PUBLIC && j->sc_scope != OCW_SEARCH_SCOPE_PERSONAL) bad = OCW_ERR_SEARCH_QUERY;
    if (!bad && (ocd_dbw_user_is_visitor(db, j->user_id) || !ocd_dbw_user_kind_is(db, j->user_id, "human"))) bad = OCW_ERR_FORBIDDEN;
    if (bad) { r->err_code = bad; return r; }
    sqlite3_stmt *st = NULL;
    int held = 0;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM search_channels WHERE created_by=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        if (sqlite3_step(st) == SQLITE_ROW) held = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st); st = NULL;
    if (held >= (int)OCW_MAX_SEARCH_CHANNELS) { r->err_code = OCW_ERR_SEARCH_LIMIT; return r; }
    /* Its name, or its query when none is given. */
    char name[OCW_MAX_CHANNEL_NAME + 1];
    const char *src = j->ch_name && j->ch_name[0] ? j->ch_name : (const char *)j->body;
    size_t srcn = j->ch_name && j->ch_name[0] ? strlen(j->ch_name) : j->body_len;
    size_t nn = srcn < OCW_MAX_CHANNEL_NAME ? srcn : (size_t)ocd_dbw_utf8_prefix_len(src, OCW_MAX_CHANNEL_NAME);
    memcpy(name, src, nn);
    name[nn] = '\0';
    uint64_t now = dbw_now_ms();
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) { r->err_code = OCW_ERR_INTERNAL; return r; }
    int ok = sqlite3_prepare_v2(db, "INSERT INTO channels(kind, name, is_public, created_at_ms, created_by) "
                                    "VALUES('search', ?1, 0, ?2, ?3);", -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)now);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st); st = NULL;
    uint64_t ch = ok ? (uint64_t)sqlite3_last_insert_rowid(db) : 0;
    if (ok) {
        ok = sqlite3_prepare_v2(db, "INSERT INTO search_channels(channel_id, query, scope, created_by, created_at_ms) "
                                    "VALUES(?1, ?2, ?3, ?4, ?5);", -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)ch);
            sqlite3_bind_text(st, 2, (const char *)j->body, (int)j->body_len, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 3, j->sc_scope);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)j->user_id);
            sqlite3_bind_int64(st, 5, (sqlite3_int64)now);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st); st = NULL;
    }
    if (ok) {
        sqlite3_int64 v[3] = { (sqlite3_int64)ch, (sqlite3_int64)j->user_id, (sqlite3_int64)now };
        ok = ocd_dbw_call_exec(db, "INSERT INTO channel_members(channel_id, user_id, joined_at_ms) VALUES(?1, ?2, ?3);",
                               3, v, 0, NULL) == 0;
    }
    if (!ok || sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        r->err_code = OCW_ERR_INTERNAL;
        return r;
    }
    fill_result(db, r, ch, j->user_id);
    return r;
}

ocd_dbres *ocd_dbw_process_set_search_query(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_CHANNEL_ERR;
    uint64_t creator = 0;
    if (!ocd_dbw_search_channel(db, j->channel_id, NULL, 0, NULL, &creator) || !ocd_dbw_is_member(db, j->channel_id, j->user_id)) {
        r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r;
    }
    if (creator != j->user_id) { r->err_code = OCW_ERR_FORBIDDEN; return r; }
    char fts[1024];
    uint16_t bad = query_check(db, (const char *)j->body, j->body_len, fts, sizeof fts);
    if (bad) { r->err_code = bad; return r; }
    sqlite3_stmt *st = NULL;
    int ok = sqlite3_prepare_v2(db, "UPDATE search_channels SET query=?2 WHERE channel_id=?1;", -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
        sqlite3_bind_text(st, 2, (const char *)j->body, (int)j->body_len, SQLITE_TRANSIENT);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    if (!ok) { r->err_code = OCW_ERR_INTERNAL; return r; }
    /* Everyone in it sees why what it shows changed. */
    char *who = ocd_dbw_audit_name_of(db, j->user_id);
    size_t cap = j->body_len + 200;
    char *note = malloc(cap);
    if (note) {
        int n = snprintf(note, cap, "@%s changed this channel's search to \"%.*s\".", who ? who : "someone",
                         (int)j->body_len, (const char *)j->body);
        if (n > 0) ocd_dbw_notice_post(db, j->channel_id, note, (size_t)n < cap ? (size_t)n : cap - 1);
    }
    free(note);
    free(who);
    fill_result(db, r, j->channel_id, j->user_id);
    return r;
}

/* Whether channel `ch` is within a search channel's scope: a public channel
 * for any; for a personal one, also what its creator may read. Never an
 * encrypted DM, whose words the daemon does not hold, nor a call's chat. */
static int in_scope(sqlite3 *db, uint64_t ch, int scope, uint64_t creator) {
    sqlite3_stmt *st = NULL;
    int yes = 0;
    if (sqlite3_prepare_v2(db, "SELECT kind, is_public, e2e, call_id IS NOT NULL FROM channels WHERE id=?1;", -1, &st, NULL) != SQLITE_OK)
        return 0;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)ch);
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *k = (const char *)sqlite3_column_text(st, 0);
        int pub = sqlite3_column_int(st, 1), e2e = sqlite3_column_int(st, 2), call = sqlite3_column_int(st, 3);
        if (k && !e2e && !call) {
            if (!strcmp(k, "channel") && pub) yes = 1;
            else if (scope == OCW_SEARCH_SCOPE_PERSONAL && (!strcmp(k, "channel") || !strcmp(k, "dm")))
                yes = ocd_dbw_is_member(db, ch, creator);
        }
    }
    sqlite3_finalize(st);
    return yes;
}

void ocd_dbw_search_hits(sqlite3 *db, ocd_dbres *r, uint64_t mid, uint64_t channel) {
    sqlite3_stmt *st = NULL, *probe = NULL;
    if (sqlite3_prepare_v2(db, "SELECT channel_id, query, scope, created_by FROM search_channels;", -1, &st, NULL) != SQLITE_OK) return;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM messages_fts WHERE messages_fts MATCH ?1 AND rowid=?2;", -1, &probe, NULL) != SQLITE_OK) {
        sqlite3_finalize(st); return;
    }
    size_t cap = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        uint64_t sc = (uint64_t)sqlite3_column_int64(st, 0);
        const char *q = (const char *)sqlite3_column_text(st, 1);
        int scope = sqlite3_column_int(st, 2);
        uint64_t creator = (uint64_t)sqlite3_column_int64(st, 3);
        char fts[1024];
        if (!q || !in_scope(db, channel, scope, creator) || ocd_dbw_build_fts_query(db, q, strlen(q), fts, sizeof fts) == 0) continue;
        /* One indexed row asked: the query's own semantics, the read's. */
        sqlite3_reset(probe);
        sqlite3_bind_text(probe, 1, fts, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(probe, 2, (sqlite3_int64)mid);
        if (sqlite3_step(probe) != SQLITE_ROW) continue;
        if (r->n_sc_hits == cap) {
            size_t nc = cap ? cap * 2 : 4;
            struct ocd_sc_hit *g = realloc(r->sc_hits, nc * sizeof *g);
            if (!g) break;
            r->sc_hits = g; cap = nc;
        }
        struct ocd_sc_hit *h = &r->sc_hits[r->n_sc_hits++];
        memset(h, 0, sizeof *h);
        h->channel_id = sc;
        load_member_ids(db, sc, &h->members, &h->n_members);
    }
    sqlite3_finalize(probe);
    sqlite3_finalize(st);
}

void ocd_dbw_search_list(sqlite3 *db, uint64_t user, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT s.channel_id, s.query, s.scope, s.created_by FROM search_channels s "
                               "JOIN channel_members m ON m.channel_id=s.channel_id WHERE m.user_id=?1 ORDER BY s.channel_id;",
                           -1, &st, NULL) != SQLITE_OK) return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)user);
    size_t cap = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (r->n_sc_hits == cap) {
            size_t nc = cap ? cap * 2 : 4;
            struct ocd_sc_hit *g = realloc(r->sc_hits, nc * sizeof *g);
            if (!g) break;
            r->sc_hits = g; cap = nc;
        }
        struct ocd_sc_hit *h = &r->sc_hits[r->n_sc_hits++];
        memset(h, 0, sizeof *h);
        h->channel_id = (uint64_t)sqlite3_column_int64(st, 0);
        h->query = strdup(sqlite3_column_text(st, 1) ? (const char *)sqlite3_column_text(st, 1) : "");
        h->scope = (uint8_t)sqlite3_column_int(st, 2);
        h->creator = (uint64_t)sqlite3_column_int64(st, 3);
    }
    sqlite3_finalize(st);
}
