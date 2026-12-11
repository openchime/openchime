/* The workspace's linkifiers (MARKDOWN.md §4): an owner's or an admin's to
 * add, change, reorder and delete, checked before they are kept so every client
 * can apply them; the whole list told to everyone on a change. */
#include "ocd/dbwriter.priv.h"
#include "oct/richtext.h"

#include <stdlib.h>
#include <string.h>

void ocd_dbw_load_linkifiers(sqlite3 *db, ocd_dbres *r) {
    r->lk_rows = calloc(OCW_MAX_LINKIFIERS, sizeof *r->lk_rows);
    if (!r->lk_rows) return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT id, position, pattern, address FROM linkifiers ORDER BY position, id LIMIT ?1;",
                           -1, &st, NULL) != SQLITE_OK) return;
    sqlite3_bind_int(st, 1, (int)OCW_MAX_LINKIFIERS);
    while (r->n_lk_rows < OCW_MAX_LINKIFIERS && sqlite3_step(st) == SQLITE_ROW) {
        struct ocd_linkifier_row *l = &r->lk_rows[r->n_lk_rows++];
        l->id = (uint64_t)sqlite3_column_int64(st, 0);
        l->position = (uint16_t)sqlite3_column_int(st, 1);
        const unsigned char *p = sqlite3_column_text(st, 2), *a = sqlite3_column_text(st, 3);
        l->pattern = strdup(p ? (const char *)p : "");
        l->address = strdup(a ? (const char *)a : "");
    }
    sqlite3_finalize(st);
}

static ocd_dbres *refuse(ocd_dbres *r, uint16_t code) { r->type = OCD_RES_LINKIFIER_ERR; r->err_code = code; return r; }

static int64_t one(sqlite3 *db, const char *sql, int64_t a) {
    sqlite3_stmt *st = NULL;
    int64_t v = -1;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, a);
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return v;
}

ocd_dbres *ocd_dbw_process_set_linkifier(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    if (!ocd_dbw_actor_manages(db, j->user_id)) return refuse(r, OCW_ERR_FORBIDDEN);
    uint64_t id = j->message_id;
    if (id && one(db, "SELECT COUNT(*) FROM linkifiers WHERE id=?1;", (int64_t)id) != 1)
        return refuse(r, OCW_ERR_INVALID_LINKIFIER);
    sqlite3_stmt *st = NULL;
    if (j->lk_op == 1) {
        if (!id) return refuse(r, OCW_ERR_INVALID_LINKIFIER);
        if (sqlite3_prepare_v2(db, "DELETE FROM linkifiers WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "linkifier.delete", j->user_id, id, NULL, 1, NULL);
    } else if (j->lk_op == 0) {
        char why[160];
        if (!oct_linkifier_check(j->lk_pattern, j->lk_address, why, sizeof why)) return refuse(r, OCW_ERR_INVALID_LINKIFIER);
        if (!id && one(db, "SELECT COUNT(*) FROM linkifiers WHERE ?1=?1;", 0) >= (int64_t)OCW_MAX_LINKIFIERS)
            return refuse(r, OCW_ERR_INVALID_LINKIFIER);
        int64_t pos = j->lk_position;
        if (!id && !pos) pos = one(db, "SELECT COALESCE(MAX(position),0)+1 FROM linkifiers WHERE ?1=?1;", 0);
        if (sqlite3_prepare_v2(db, id
                ? "UPDATE linkifiers SET pattern=?2, address=?3, position=CASE WHEN ?4>0 THEN ?4 ELSE position END WHERE id=?1;"
                : "INSERT INTO linkifiers(pattern, address, position, created_at_ms) VALUES(?2, ?3, ?4, ?5);",
                -1, &st, NULL) == SQLITE_OK) {
            if (id) sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
            sqlite3_bind_text(st, 2, j->lk_pattern, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 3, j->lk_address, -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 4, pos);
            if (!id) sqlite3_bind_int64(st, 5, (sqlite3_int64)dbw_now_ms());
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, id ? "linkifier.change" : "linkifier.add", j->user_id, id, j->lk_pattern, 1, NULL);
    } else return refuse(r, OCW_ERR_INVALID_LINKIFIER);
    r->type = OCD_RES_LINKIFIERS;
    r->ch_fanout = 1;   /* every client applies them */
    ocd_dbw_load_linkifiers(db, r);
    return r;
}
