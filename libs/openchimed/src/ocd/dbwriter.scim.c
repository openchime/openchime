/* The database writer (dbwriter.h): SCIM provisioning (scim.h, AUTH.md §8.14).
 *
 * An identity provider's account is a users row like any, its subject
 * `scim:<address>` and its address the userName, with no password and no
 * identity: the first sign-in whose provider verified that address binds an
 * identity to it (oidc_admit), as an invitation bound to an address admits
 * one. Deactivating is removing a member (ocd_dbw_deactivate_user); bringing
 * back is enabling one. Owners and admins are out of SCIM's reach, and so are
 * agents and the workspace's own system account, which it never lists. */

#include "ocd/dbwriter.priv.h"
#include "ocd/scim.h"

#include <ctype.h>

#define SCIM_SUBJECT "scim:"

/* A user's columns as SCIM shows them. */
typedef struct {
    uint64_t id, created_ms;
    char subject[OCD_SCIM_FIELD + 8], email[OCD_SCIM_FIELD], name[OCD_SCIM_FIELD], external_id[OCD_SCIM_FIELD];
    uint8_t role;
    int disabled;
} scim_user;

static const char USER_COLS[] =
    "SELECT id, subject, COALESCE(email,''), COALESCE(display_name,''), role, disabled, "
    "COALESCE(scim_external_id,''), created_at_ms FROM users ";
static const char HUMAN[] = "kind='human' AND is_system=0";

static void col_str(sqlite3_stmt *st, int i, char *out, size_t cap) {
    const char *s = (const char *)sqlite3_column_text(st, i);
    snprintf(out, cap, "%s", s ? s : "");
}

static void read_user(sqlite3_stmt *st, scim_user *u) {
    u->id = (uint64_t)sqlite3_column_int64(st, 0);
    col_str(st, 1, u->subject, sizeof u->subject);
    col_str(st, 2, u->email, sizeof u->email);
    col_str(st, 3, u->name, sizeof u->name);
    u->role = ocd_dbw_role_to_u8((const char *)sqlite3_column_text(st, 4));
    u->disabled = sqlite3_column_int(st, 5);
    col_str(st, 6, u->external_id, sizeof u->external_id);
    u->created_ms = (uint64_t)sqlite3_column_int64(st, 7);
}

static int load_user(sqlite3 *db, uint64_t id, scim_user *u) {
    char sql[400];
    snprintf(sql, sizeof sql, "%sWHERE id=? AND %s;", USER_COLS, HUMAN);
    sqlite3_stmt *st = NULL;
    int found = 0;
    sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
    if (sqlite3_step(st) == SQLITE_ROW) { read_user(st, u); found = 1; }
    sqlite3_finalize(st);
    return found;
}

/* userName: the address, or for an account with none, the name it signs in with. */
static void row_of(const scim_user *u, ocd_scim_row *row) {
    row->id = u->id;
    row->user_name = u->email[0] ? u->email
                   : !strncmp(u->subject, "local:", 6) ? u->subject + 6 : u->subject;
    row->display_name = u->name;
    row->email = u->email;
    row->external_id = u->external_id;
    row->active = !u->disabled;
    row->created_ms = u->created_ms;
}

static ocd_dbres *answer(ocd_dbres *r, int status, ocd_scim_buf *b) {
    r->type = OCD_RES_SCIM;
    r->scim_status = (uint16_t)status;
    if (b && !b->failed && b->p) { r->body = (uint8_t *)b->p; r->body_len = b->len; b->p = NULL; }
    else if (b && b->failed) { r->scim_status = 500; }
    ocd_scim_buf_free(b);
    return r;
}

static ocd_dbres *fail(ocd_dbres *r, int status, const char *type, const char *detail) {
    ocd_scim_buf b = { 0 };
    ocd_scim_error_json(&b, status, type, detail);
    return answer(r, status, &b);
}

static ocd_dbres *one(ocd_dbres *r, int status, const scim_user *u) {
    ocd_scim_buf b = { 0 };
    ocd_scim_row row;
    row_of(u, &row);
    ocd_scim_user_json(&b, &row);
    return answer(r, status, &b);
}

/* Another human account with this address, or 0. */
static uint64_t address_taken(sqlite3 *db, const char *addr, uint64_t except) {
    sqlite3_stmt *st = NULL;
    uint64_t id = 0;
    char sql[300];
    snprintf(sql, sizeof sql, "SELECT id FROM users WHERE (lower(email)=lower(?1) OR subject=?2) AND id<>?3 AND %s LIMIT 1;", HUMAN);
    char subject[OCD_SCIM_FIELD + 8];
    snprintf(subject, sizeof subject, SCIM_SUBJECT "%s", addr);
    sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    sqlite3_bind_text(st, 1, addr, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, subject, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)except);
    if (sqlite3_step(st) == SQLITE_ROW) id = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return id;
}

static ocd_dbres *list(sqlite3 *db, ocd_dbres *r, const ocd_scim_route *q) {
    if (q->filter < 0) return fail(r, 400, "invalidFilter", "only userName eq \"…\" and externalId eq \"…\" are supported");
    char where[200];
    snprintf(where, sizeof where, "WHERE %s%s", HUMAN,
             q->filter == OCD_SCIM_FILTER_USERNAME ? " AND (lower(email)=lower(?1) OR subject=?2)"
             : q->filter == OCD_SCIM_FILTER_EXTERNAL_ID ? " AND scim_external_id=?1" : "");
    char subject[OCD_SCIM_FIELD + 8];
    snprintf(subject, sizeof subject, "local:%s", q->filter_value);
    char sql[600];
    sqlite3_stmt *st = NULL;
    uint64_t total = 0;
    snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM users %s;", where);
    sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    if (q->filter) { sqlite3_bind_text(st, 1, q->filter_value, -1, SQLITE_STATIC); sqlite3_bind_text(st, 2, subject, -1, SQLITE_STATIC); }
    if (sqlite3_step(st) == SQLITE_ROW) total = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);

    snprintf(sql, sizeof sql, "%s%s ORDER BY id LIMIT ?3 OFFSET ?4;", USER_COLS, where);
    sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    if (q->filter) { sqlite3_bind_text(st, 1, q->filter_value, -1, SQLITE_STATIC); sqlite3_bind_text(st, 2, subject, -1, SQLITE_STATIC); }
    sqlite3_bind_int64(st, 3, (sqlite3_int64)q->count);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)(q->start_index - 1));
    scim_user *page = calloc(q->count ? q->count : 1, sizeof *page);
    uint32_t n = 0;
    while (page && n < q->count && sqlite3_step(st) == SQLITE_ROW) read_user(st, &page[n++]);
    sqlite3_finalize(st);
    if (!page) return fail(r, 500, NULL, "out of memory");
    ocd_scim_buf b = { 0 };
    ocd_scim_list_begin(&b, total, q->start_index, n);
    for (uint32_t i = 0; i < n; i++) {
        ocd_scim_row row;
        row_of(&page[i], &row);
        ocd_scim_list_item(&b, &row, i == 0);
    }
    ocd_scim_list_end(&b);
    free(page);
    return answer(r, 200, &b);
}

static ocd_dbres *create(ocd_dbwriter *w, ocd_dbres *r, const ocd_scim_user *in) {
    sqlite3 *db = w->db;
    if (address_taken(db, in->user_name, 0)) return fail(r, 409, "uniqueness", "an account with that address exists");
    char subject[OCD_SCIM_FIELD + 8];
    snprintf(subject, sizeof subject, SCIM_SUBJECT "%s", in->user_name);
    if (ocd_dbw_user_slots_full(db, subject, strlen(subject), w->max_users))
        return fail(r, 409, NULL, "the workspace is at its member limit");
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "INSERT INTO users(subject, email, display_name, created_at_ms, scim_external_id, disabled) "
                           "VALUES(?,?,?,?,?,?);", -1, &st, NULL);
    sqlite3_bind_text(st, 1, subject, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, in->user_name, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, in->has_display_name && in->display_name[0] ? in->display_name : in->user_name, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
    if (in->has_external_id && in->external_id[0]) sqlite3_bind_text(st, 5, in->external_id, -1, SQLITE_STATIC);
    else sqlite3_bind_null(st, 5);
    sqlite3_bind_int(st, 6, in->has_active && !in->active ? 1 : 0);
    int ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return fail(r, 500, NULL, "the account could not be made");
    uint64_t id = (uint64_t)sqlite3_last_insert_rowid(db);
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "scim.create", 0, id, NULL, 1, NULL);
    scim_user u;
    if (!load_user(db, id, &u)) return fail(r, 500, NULL, "the account could not be read");
    return one(r, 201, &u);
}

/* PUT (`replace`, the body says it all) or PATCH (only what it names). */
static ocd_dbres *update(ocd_dbwriter *w, ocd_dbres *r, scim_user *u, const ocd_scim_user *in, int replace) {
    sqlite3 *db = w->db;
    if (u->role != OCW_ROLE_MEMBER) return fail(r, 403, NULL, "owners and admins are not managed by SCIM");
    int changed = 0;
    sqlite3_stmt *st = NULL;
    if (in->has_user_name && strcmp(in->user_name, u->email)) {
        if (address_taken(db, in->user_name, u->id)) return fail(r, 409, "uniqueness", "an account with that address exists");
        /* Not yet signed in: the address it waits for moves with it. */
        int pending = !strncmp(u->subject, SCIM_SUBJECT, sizeof SCIM_SUBJECT - 1);
        char subject[OCD_SCIM_FIELD + 8];
        snprintf(subject, sizeof subject, SCIM_SUBJECT "%s", in->user_name);
        sqlite3_prepare_v2(db, pending ? "UPDATE users SET email=?2, subject=?3 WHERE id=?1;"
                                       : "UPDATE users SET email=?2 WHERE id=?1;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)u->id);
        sqlite3_bind_text(st, 2, in->user_name, -1, SQLITE_STATIC);
        if (pending) sqlite3_bind_text(st, 3, subject, -1, SQLITE_STATIC);
        sqlite3_step(st); sqlite3_finalize(st);
        changed = 1;
    }
    if (in->has_display_name && in->display_name[0] && strcmp(in->display_name, u->name)) {
        sqlite3_prepare_v2(db, "UPDATE users SET display_name=?2 WHERE id=?1;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)u->id);
        sqlite3_bind_text(st, 2, in->display_name, -1, SQLITE_STATIC);
        sqlite3_step(st); sqlite3_finalize(st);
        changed = 1;
    }
    if ((in->has_external_id || replace) && strcmp(in->external_id, u->external_id)) {
        sqlite3_prepare_v2(db, "UPDATE users SET scim_external_id=?2 WHERE id=?1;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)u->id);
        if (in->external_id[0]) sqlite3_bind_text(st, 2, in->external_id, -1, SQLITE_STATIC);
        else sqlite3_bind_null(st, 2);
        sqlite3_step(st); sqlite3_finalize(st);
        changed = 1;
    }
    if (changed) ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "scim.update", 0, u->id, NULL, 1, NULL);
    /* active: a PUT that does not say is active. */
    int want = in->has_active ? in->active : replace ? 1 : !u->disabled;
    if (!want && !u->disabled) {
        ocd_dbw_deactivate_user(db, u->id, 0, "scim.deactivate");
        r->scim_fanout = 1; r->user_id = u->id; r->role = u->role; r->disabled = 1;
    } else if (want && u->disabled) {
        if (ocd_dbw_user_slots_full(db, "", 0, w->max_users)) return fail(r, 409, NULL, "the workspace is at its member limit");
        sqlite3_prepare_v2(db, "UPDATE users SET disabled=0 WHERE id=?1;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)u->id);
        sqlite3_step(st); sqlite3_finalize(st);
        ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "scim.activate", 0, u->id, NULL, 1, NULL);
        r->scim_fanout = 1; r->user_id = u->id; r->role = u->role; r->disabled = 0;
    }
    if (!load_user(db, u->id, u)) return fail(r, 500, NULL, "the account could not be read");
    return one(r, 200, u);
}

ocd_dbres *ocd_dbw_process_scim(ocd_dbwriter *w, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    const ocd_scim_job *s = j->scim;
    if (!s) return fail(r, 500, NULL, "no request");
    const ocd_scim_route *q = &s->route;
    scim_user u;
    switch (q->kind) {
    case OCD_SCIM_CONFIG: case OCD_SCIM_SCHEMAS: case OCD_SCIM_RESOURCE_TYPES: {
        ocd_scim_buf b = { 0 };
        ocd_scim_static_json(&b, q->kind);
        return answer(r, 200, &b);
    }
    case OCD_SCIM_LIST:   return list(w->db, r, q);
    case OCD_SCIM_CREATE: return create(w, r, &s->user);
    default: break;
    }
    if (!q->id || !load_user(w->db, q->id, &u)) return fail(r, 404, NULL, "no such user");
    switch (q->kind) {
    case OCD_SCIM_GET:     return one(r, 200, &u);
    case OCD_SCIM_REPLACE: return update(w, r, &u, &s->user, 1);
    case OCD_SCIM_PATCH:   return update(w, r, &u, &s->user, 0);
    case OCD_SCIM_DELETE: {
        /* Deactivated, never erased: what they said stays (REQ-033). */
        if (u.role != OCW_ROLE_MEMBER) return fail(r, 403, NULL, "owners and admins are not managed by SCIM");
        if (!u.disabled) {
            ocd_dbw_deactivate_user(w->db, u.id, 0, "scim.deactivate");
            r->scim_fanout = 1; r->user_id = u.id; r->role = u.role; r->disabled = 1;
        }
        return answer(r, 204, NULL);
    }
    default: return fail(r, 501, NULL, "not supported");
    }
}

/* At a sign-in whose provider verified `email`: the account SCIM made for that
 * address and nobody has signed in to yet, or 0 (AUTH.md §8.14). */
uint64_t ocd_dbw_scim_pending(sqlite3 *db, const char *email) {
    char subject[OCD_SCIM_FIELD + 8];
    snprintf(subject, sizeof subject, SCIM_SUBJECT "%s", email);
    for (char *p = subject; *p; p++) *p = (char)tolower((unsigned char)*p);
    sqlite3_stmt *st = NULL;
    uint64_t id = 0;
    sqlite3_prepare_v2(db, "SELECT u.id FROM users u WHERE u.subject=?1 AND u.disabled=0 "
                           "AND NOT EXISTS(SELECT 1 FROM user_identities i WHERE i.user_id=u.id);", -1, &st, NULL);
    sqlite3_bind_text(st, 1, subject, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) id = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return id;
}
