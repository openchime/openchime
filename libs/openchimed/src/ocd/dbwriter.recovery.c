/* Files a delete detached, kept OPENCHIME_FILE_RECOVERY_DAYS (REQ-052): those
 * a person may restore -- their own uploads, files they deleted, or any for an
 * owner or admin, in channels they can read -- and one posted again as a new
 * message, through the ordinary send. */
#include "ocd/dbwriter.priv.h"

#include <stdlib.h>
#include <string.h>

#define DAY_MS 86400000ull

/* Detached on or after this, a file is still kept. */
static uint64_t kept_since(void) {
    uint64_t now = dbw_now_ms(), keep = (uint64_t)ocd_config_get()->file_recovery_days * DAY_MS;
    return keep ? (now > keep ? now - keep : 1) : now + 1;
}

/* What `?1` may recover, kept since `?2`; `?3` an owner or admin. */
#define RECOVERABLE \
    "FROM attachments a WHERE a.message_id IS NULL AND a.detached_at_ms > 0 AND a.detached_at_ms >= ?2 " \
    "AND a.reclaimed_at_ms = 0 AND (a.uploader_id = ?1 OR a.detached_by = ?1 OR ?3) "

ocd_dbres *ocd_dbw_process_list_deleted_files(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_DELETED_FILES;
    int manages = ocd_dbw_actor_manages(db, j->user_id);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT a.id, a.channel_id, a.filename, a.size, a.detached_at_ms, a.detached_by, a.uploader_id "
                               RECOVERABLE "ORDER BY a.detached_at_ms DESC, a.id DESC LIMIT ?4;", -1, &st, NULL) != SQLITE_OK)
        return r;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)kept_since());
    sqlite3_bind_int(st, 3, manages);
    sqlite3_bind_int(st, 4, (int)OCW_MAX_DELETED_FILES * 2);
    r->df_rows = calloc(OCW_MAX_DELETED_FILES, sizeof *r->df_rows);
    while (r->df_rows && r->n_df_rows < OCW_MAX_DELETED_FILES && sqlite3_step(st) == SQLITE_ROW) {
        uint64_t cid = (uint64_t)sqlite3_column_int64(st, 1);
        if (!ocd_dbw_channel_read_access(db, cid, j->user_id)) continue;   /* only where they can read */
        struct ocd_deleted_file *f = &r->df_rows[r->n_df_rows];
        f->id = (uint64_t)sqlite3_column_int64(st, 0);
        f->channel_id = cid;
        const unsigned char *n = sqlite3_column_text(st, 2);
        f->name = strdup(n ? (const char *)n : "");
        f->size = (uint64_t)sqlite3_column_int64(st, 3);
        f->deleted_at = (uint64_t)sqlite3_column_int64(st, 4);
        f->deleted_by = (uint64_t)sqlite3_column_int64(st, 5);
        f->uploader = (uint64_t)sqlite3_column_int64(st, 6);
        r->n_df_rows++;
    }
    sqlite3_finalize(st);
    return r;
}

ocd_dbres *ocd_dbw_process_restore_file(sqlite3 *db, const ocd_job *j) {
    uint64_t aid = j->attachment_id, cid = 0;
    int manages = ocd_dbw_actor_manages(db, j->user_id);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT a.channel_id " RECOVERABLE "AND a.id = ?4;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)kept_since());
        sqlite3_bind_int(st, 3, manages);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)aid);
        if (sqlite3_step(st) == SQLITE_ROW) cid = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    if (!cid || !ocd_dbw_channel_read_access(db, cid, j->user_id)) {
        ocd_dbres *r = calloc(1, sizeof *r);
        if (r) { r->conn_id = j->conn_id; r->type = OCD_RES_RESTORE_FILE_ERR; r->err_code = OCW_ERR_UNKNOWN_ATTACHMENT; }
        return r;
    }
    /* Posted as the person restoring it, as any message is: the send's own
     * checks (may post here, not archived) hold. */
    ocd_job *s = ocd_job_new(OCD_JOB_SEND, j->conn_id);
    if (!s) return NULL;
    s->user_id = j->user_id;
    s->channel_id = cid;
    for (size_t k = 0; k < OCD_IDEM_LEN; k++) s->idem[k] = (uint8_t)((aid >> ((k % 8) * 8)) ^ k ^ 0xA5);
    s->attach_ids[0] = aid;
    s->n_attach = 1;
    ocd_dbw_link_any_uploader(1);
    ocd_dbres *r = ocd_dbw_process_send(db, s);
    ocd_dbw_link_any_uploader(0);
    ocd_job_free(s);
    return r;
}
