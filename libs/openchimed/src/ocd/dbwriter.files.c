/* The database writer (dbwriter.h): files -- attachments, their previews and
 * exports, and the lists of a workspace's and a channel's files. */

#include "ocd/dbwriter.priv.h"

/* Attachments (REQ-140/141, ARCH-69/70). CREATE mints a pending row (message_id
 * NULL, sha256 NULL) for an upload targeting a channel the caller may post to,
 * and hands back the row id + an opaque storage key so the net thread can open
 * the blob. The blob bytes never touch this thread — only the pointer. Write. */
ocd_dbres *ocd_dbw_process_attach_create(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;

    if (j->att_size > OCW_MAX_ATTACHMENT_SIZE) {
        r->type = OCD_RES_ATTACH_ERR; r->err_code = OCW_ERR_ATTACHMENT_TOO_LARGE;
        return r;
    }
    int acc = ocd_dbw_channel_post_access(db, j->channel_id, j->user_id);
    if (acc == CH_UNKNOWN) { r->type = OCD_RES_ATTACH_ERR; r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r; }
    if (acc == CH_DENIED)  { r->type = OCD_RES_ATTACH_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER;   return r; }
    if (ocd_dbw_workspace_dm(db, j->channel_id)) { r->type = OCD_RES_ATTACH_ERR; r->err_code = OCW_ERR_WORKSPACE_SENDER; return r; }
    if (acc == CH_ARCHIVED){ r->type = OCD_RES_ATTACH_ERR; r->err_code = OCW_ERR_CHANNEL_ARCHIVED; return r; }
    if (ocd_dbw_channel_is_e2e(db, j->channel_id)) { r->type = OCD_RES_ATTACH_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r; }

    /* Idempotent replay, the same contract SEND honours: a known
     * (channel, token) hands back the row the first attempt minted rather than
     * minting a second. The token has always been on the wire and in the job;
     * until migration 0037 nothing read it, so a client that retried after a
     * dropped connection created an orphan pending row for every attempt.
     *
     * The reply is deliberately identical to a first attempt's — same id, same
     * storage key — because the retrying client is one that never heard the
     * first answer, and its next move is to stream the bytes.
     *
     * Scoped to the UPLOADER too, unlike the `sent_messages` map: what comes
     * back here is a key the net loop opens for WRITING, so this must not hand
     * one member the row another member declared (migration 0037). */
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT id, storage_key, size FROM attachments "
        "WHERE channel_id=? AND uploader_id=? AND idem_token=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_bind_blob (st, 3, j->idem, OCD_IDEM_LEN, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
        r->type = OCD_RES_ATTACH_CREATED;
        r->attachment_id = (uint64_t)sqlite3_column_int64(st, 0);
        const unsigned char *k = sqlite3_column_text(st, 1);
        r->storage_key = strdup(k ? (const char *)k : "");
        r->att_size = (uint64_t)sqlite3_column_int64(st, 2);
        r->duplicate = 1;
        sqlite3_finalize(st);
        return r;
    }
    sqlite3_finalize(st);

    sqlite3_prepare_v2(db,
        "INSERT INTO attachments(channel_id, message_id, uploader_id, storage_key, "
        "  filename, mime, size, sha256, created_at_ms, idem_token, alt_text) "
        "VALUES(?, NULL, ?, '', ?, ?, ?, NULL, ?, ?, ?);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_bind_text (st, 3, j->filename ? j->filename : "", -1, SQLITE_STATIC);
    sqlite3_bind_text (st, 4, j->mime ? j->mime : "", -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)j->att_size);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)dbw_now_ms());
    sqlite3_bind_blob (st, 7, j->idem, OCD_IDEM_LEN, SQLITE_STATIC);
    sqlite3_bind_text (st, 8, j->alt ? j->alt : "", -1, SQLITE_STATIC);   /* an image's description */
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { r->type = OCD_RES_ATTACH_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }

    uint64_t aid = (uint64_t)sqlite3_last_insert_rowid(db);
    /* The storage key is 128 random bits in hex — opaque, never on the wire, and
     * never handed out twice. Not the row id: a database restored to an earlier
     * time hands its row ids out again, and a key must always name the same
     * bytes, in the store and in the cache in front of it (blobstore.cache.c). Keys
     * made before this were the row id in hex, and stay as they are. */
    uint8_t rnd[16];
    if (ocd_rand_bytes(rnd, sizeof rnd) != 0) { r->type = OCD_RES_ATTACH_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }
    char key[33];
    for (size_t i = 0; i < sizeof rnd; i++) snprintf(key + 2 * i, 3, "%02x", rnd[i]);
    sqlite3_prepare_v2(db, "UPDATE attachments SET storage_key=? WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_text (st, 1, key, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)aid);
    sqlite3_step(st);
    sqlite3_finalize(st);

    r->type = OCD_RES_ATTACH_CREATED;
    r->attachment_id = aid;
    r->storage_key = strdup(key);
    r->att_size = j->att_size;
    return r;
}

/* FINALIZE records the streamed byte count + digest on UPLOAD_END, verifying the
 * received size matches what UPLOAD_BEGIN declared. A non-NULL sha256 marks the
 * blob complete and thus downloadable; a size mismatch is refused (the net
 * thread discards the partial blob). Only the uploader may finalize, and only a
 * still-pending (unfinalized) row. Write. */
ocd_dbres *ocd_dbw_process_attach_finalize(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->attachment_id = j->attachment_id;

    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT size, uploader_id, sha256, storage_key, mime FROM attachments WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
    int found = sqlite3_step(st) == SQLITE_ROW;
    uint64_t declared = found ? (uint64_t)sqlite3_column_int64(st, 0) : 0;
    uint64_t owner    = found ? (uint64_t)sqlite3_column_int64(st, 1) : 0;
    int already       = found && sqlite3_column_type(st, 2) != SQLITE_NULL;
    /* The key and type ride back so the net loop can have the image previewed
     * (ARCH-137) without asking again. */
    if (found) {
        const char *k = (const char *)sqlite3_column_text(st, 3);
        const char *m = (const char *)sqlite3_column_text(st, 4);
        r->storage_key = strdup(k ? k : "");
        r->mime = strdup(m ? m : "");
    }
    sqlite3_finalize(st);

    if (!found || owner != j->user_id || already) {
        r->type = OCD_RES_ATTACH_ERR; r->err_code = OCW_ERR_UNKNOWN_ATTACHMENT; return r;
    }
    if (j->att_size != declared) {
        r->type = OCD_RES_ATTACH_ERR; r->err_code = OCW_ERR_TRANSFER_PROTOCOL; return r;
    }

    sqlite3_prepare_v2(db, "UPDATE attachments SET sha256=? WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_blob (st, 1, j->att_sha256, 32, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->attachment_id);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { r->type = OCD_RES_ATTACH_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }

    r->type = OCD_RES_ATTACH_OK;
    r->att_size = declared;
    return r;
}

/* Whether `n` bytes at `s` are whole UTF-8 with no NUL: what goes into the
 * text index has to be text. */
static int utf8_whole(const char *s, size_t n) {
    const unsigned char *u = (const unsigned char *)s;
    size_t i = 0;
    while (i < n) {
        unsigned c = u[i];
        size_t k = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        if (c == 0 || k == 0 || i + k > n) return 0;
        uint32_t cp = k == 1 ? c : k == 2 ? (c & 0x1F) : k == 3 ? (c & 0x0F) : (c & 0x07);
        for (size_t q = 1; q < k; q++) {
            if ((u[i + q] & 0xC0) != 0x80) return 0;
            cp = (cp << 6) | (u[i + q] & 0x3F);
        }
        /* Overlong forms, surrogates and past the last code point. */
        if ((k == 2 && cp < 0x80) || (k == 3 && cp < 0x800) || (k == 4 && cp < 0x10000) ||
            (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) return 0;
        i += k;
    }
    return 1;
}

/* ATTACH_MEDIA_SET marks a finalized upload as a video message (REQ-162/164,
 * ARCH-110) and names its poster. Everything checkable is checked here; what is
 * not — whether the bytes really are a VP9 and Opus MP4 of that length — the
 * daemon cannot know without a codec it deliberately does not link, so those are
 * stored as the client's report and the byte cap is the enforced bound.
 *
 * The poster must be the same person's upload to the same channel. That is what
 * makes it readable exactly when its video is: download authorization is the
 * channel read gate on the attachment's own channel (ocd_dbw_process_attach_lookup), and
 * the two share a channel by construction, so no exception to that gate is
 * needed. Write. */
ocd_dbres *ocd_dbw_process_attach_media_set(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->attachment_id = j->attachment_id;
    r->type = OCD_RES_MEDIA_ERR;

    if (j->media_kind == OCW_MEDIA_SNIPPET) {
        /* A snippet (REQ-226): the caller's finished, unlinked text/plain
         * upload, at most OCW_SNIPPET_MAX_SIZE, with a title. Its title and the
         * first bytes of its text go into snippets_fts, so a search finds the
         * message carrying it; the row goes when the attachment does. */
        if (!j->snip_title || !j->snip_title[0] || !j->snip_lang || !j->snip_text ||
            !utf8_whole(j->snip_title, strlen(j->snip_title)) ||
            !utf8_whole(j->snip_text, j->snip_text_len)) {
            r->err_code = OCW_ERR_MEDIA_INVALID; return r;
        }
        for (const char *q = j->snip_lang; *q; q++)
            if (!((*q >= 'a' && *q <= 'z') || (*q >= '0' && *q <= '9') || *q == '+' || *q == '#' || *q == '-')) {
                r->err_code = OCW_ERR_MEDIA_INVALID; return r;
            }
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db,
            "SELECT uploader_id, message_id, sha256 IS NOT NULL, reclaimed_at_ms, mime, size "
            "  FROM attachments WHERE id=?;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
        int found = sqlite3_step(st) == SQLITE_ROW;
        uint64_t up = found ? (uint64_t)sqlite3_column_int64(st, 0) : 0;
        int linked  = found && sqlite3_column_type(st, 1) != SQLITE_NULL;
        int final   = found && sqlite3_column_int(st, 2);
        int gone    = found && sqlite3_column_int64(st, 3) != 0;
        const unsigned char *mm = found ? sqlite3_column_text(st, 4) : NULL;
        int plain   = mm && strcmp((const char *)mm, "text/plain") == 0;
        uint64_t sz = found ? (uint64_t)sqlite3_column_int64(st, 5) : 0;
        sqlite3_finalize(st);
        if (!found || up != j->user_id || !final || gone) { r->err_code = OCW_ERR_UNKNOWN_ATTACHMENT; return r; }
        if (linked || !plain) { r->err_code = OCW_ERR_MEDIA_INVALID; return r; }
        if (sz > OCW_SNIPPET_MAX_SIZE) { r->err_code = OCW_ERR_MEDIA_TOO_LARGE; return r; }
        sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
        int ok = 1;
        sqlite3_prepare_v2(db,
            "INSERT INTO attachment_media(attachment_id, kind, duration_ms, width, height, poster_id, "
            "  created_at_ms, title, language) VALUES(?1, ?2, 0, 0, 0, NULL, ?3, ?4, ?5) "
            "ON CONFLICT(attachment_id) DO UPDATE SET kind=?2, title=?4, language=?5;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
        sqlite3_bind_int  (st, 2, (int)OCW_MEDIA_SNIPPET);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
        sqlite3_bind_text (st, 4, j->snip_title, -1, SQLITE_STATIC);
        sqlite3_bind_text (st, 5, j->snip_lang, -1, SQLITE_STATIC);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
        if (ok) {
            sqlite3_prepare_v2(db, "DELETE FROM snippets_fts WHERE rowid=?1;", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
            sqlite3_step(st); sqlite3_finalize(st);
            sqlite3_prepare_v2(db, "INSERT INTO snippets_fts(rowid, title, body) VALUES(?1, ?2, ?3);",
                               -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
            sqlite3_bind_text (st, 2, j->snip_title, -1, SQLITE_STATIC);
            sqlite3_bind_text (st, 3, j->snip_text, (int)j->snip_text_len, SQLITE_STATIC);
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
        }
        sqlite3_exec(db, ok ? "COMMIT;" : "ROLLBACK;", NULL, NULL, NULL);
        if (!ok) { r->err_code = OCW_ERR_INTERNAL; return r; }
        r->type = OCD_RES_MEDIA_OK;
        return r;
    }

    if (j->media_kind == OCW_MEDIA_AUDIO_CLIP) {
        /* An audio clip (REQ-273): the uploader's own finished audio/mp4, not
         * yet on a message, with a duration in bounds and nothing else. */
        if (j->media_duration_ms == 0 || j->media_duration_ms > OCW_MEDIA_MAX_DURATION_MS ||
            j->media_width || j->media_height || j->media_poster_id) { r->err_code = OCW_ERR_MEDIA_INVALID; return r; }
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db,
            "SELECT uploader_id, message_id, sha256 IS NOT NULL, reclaimed_at_ms, mime, size "
            "  FROM attachments WHERE id=?;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
        int found = sqlite3_step(st) == SQLITE_ROW;
        int mine   = found && (uint64_t)sqlite3_column_int64(st, 0) == j->user_id;
        int linked = found && sqlite3_column_type(st, 1) != SQLITE_NULL;
        int final  = found && sqlite3_column_int(st, 2);
        int gone   = found && sqlite3_column_int64(st, 3) != 0;
        const unsigned char *am = found ? sqlite3_column_text(st, 4) : NULL;
        int is_m4a = am && strcmp((const char *)am, "audio/mp4") == 0;
        uint64_t asz = found ? (uint64_t)sqlite3_column_int64(st, 5) : 0;
        sqlite3_finalize(st);
        if (!found || !mine || !final || gone) { r->err_code = OCW_ERR_UNKNOWN_ATTACHMENT; return r; }
        if (linked || !is_m4a) { r->err_code = OCW_ERR_MEDIA_INVALID; return r; }
        if (asz > j->att_size)  { r->err_code = OCW_ERR_MEDIA_TOO_LARGE; return r; }
        sqlite3_prepare_v2(db,
            "INSERT INTO attachment_media(attachment_id, kind, duration_ms, width, height, poster_id, created_at_ms) "
            "VALUES(?1, ?2, ?3, 0, 0, NULL, ?4) "
            "ON CONFLICT(attachment_id) DO UPDATE SET kind=?2, duration_ms=?3, width=0, height=0, poster_id=NULL;",
            -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
        sqlite3_bind_int  (st, 2, (int)OCW_MEDIA_AUDIO_CLIP);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->media_duration_ms);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) { r->err_code = OCW_ERR_INTERNAL; return r; }
        r->type = OCD_RES_MEDIA_OK;
        return r;
    }

    if (j->media_kind != OCW_MEDIA_VIDEO_MESSAGE ||
        j->media_duration_ms == 0 || j->media_duration_ms > OCW_MEDIA_MAX_DURATION_MS ||
        j->media_width < 2 || j->media_width > OCW_MEDIA_MAX_WIDTH || (j->media_width & 1) ||
        j->media_height < 2 || j->media_height > OCW_MEDIA_MAX_HEIGHT || (j->media_height & 1) ||
        j->media_poster_id == 0 || j->media_poster_id == j->attachment_id) {
        r->err_code = OCW_ERR_MEDIA_INVALID;
        return r;
    }

    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT channel_id, uploader_id, message_id, sha256 IS NOT NULL, reclaimed_at_ms, mime, size "
        "  FROM attachments WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
    int found = sqlite3_step(st) == SQLITE_ROW;
    uint64_t vch = found ? (uint64_t)sqlite3_column_int64(st, 0) : 0;
    uint64_t vup = found ? (uint64_t)sqlite3_column_int64(st, 1) : 0;
    int linked   = found && sqlite3_column_type(st, 2) != SQLITE_NULL;
    int final    = found && sqlite3_column_int(st, 3);
    int gone     = found && sqlite3_column_int64(st, 4) != 0;
    const unsigned char *vm = found ? sqlite3_column_text(st, 5) : NULL;
    int is_mp4   = vm && strcmp((const char *)vm, "video/mp4") == 0;
    uint64_t vsz = found ? (uint64_t)sqlite3_column_int64(st, 6) : 0;
    sqlite3_finalize(st);
    /* Not the caller's, not there, or not finished: indistinguishable on
     * purpose, as for every other attachment operation. */
    if (!found || vup != j->user_id || !final || gone) { r->err_code = OCW_ERR_UNKNOWN_ATTACHMENT; return r; }
    /* Once linked the message is out; its media facts are not rewritten after. */
    if (linked || !is_mp4) { r->err_code = OCW_ERR_MEDIA_INVALID; return r; }
    if (vsz > j->att_size)  { r->err_code = OCW_ERR_MEDIA_TOO_LARGE; return r; }

    sqlite3_prepare_v2(db,
        "SELECT channel_id, uploader_id, message_id, sha256 IS NOT NULL, reclaimed_at_ms, mime, size, "
        "       EXISTS(SELECT 1 FROM attachment_media WHERE attachment_id=?1) "
        "  FROM attachments WHERE id=?1;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->media_poster_id);
    found = sqlite3_step(st) == SQLITE_ROW;
    int poster_ok = found &&
        (uint64_t)sqlite3_column_int64(st, 0) == vch &&
        (uint64_t)sqlite3_column_int64(st, 1) == j->user_id &&
        sqlite3_column_type(st, 2) == SQLITE_NULL &&           /* a poster is never a message's file */
        sqlite3_column_int(st, 3) &&
        sqlite3_column_int64(st, 4) == 0 &&
        sqlite3_column_text(st, 5) && strcmp((const char *)sqlite3_column_text(st, 5), "image/jpeg") == 0 &&
        (uint64_t)sqlite3_column_int64(st, 6) <= OCW_MEDIA_MAX_POSTER_SIZE &&
        sqlite3_column_int(st, 7) == 0;                        /* a video cannot be another's poster */
    sqlite3_finalize(st);
    if (!poster_ok) { r->err_code = OCW_ERR_MEDIA_INVALID; return r; }

    /* Its transcript (VIDEO-MESSAGES.md §10b), when it has one: held to the
     * poster's rules -- the caller's own finished upload to the same channel,
     * on no message and no one else's media -- as text/plain within the cap,
     * and its text, sent beside it for search, whole UTF-8 within the cap. */
    if (j->media_transcript_id) {
        if (j->media_transcript_id == j->attachment_id || j->media_transcript_id == j->media_poster_id ||
            !j->snip_text || j->snip_text_len > OCW_TRANSCRIPT_MAX || !utf8_whole(j->snip_text, j->snip_text_len)) {
            r->err_code = OCW_ERR_MEDIA_INVALID; return r;
        }
        sqlite3_prepare_v2(db,
            "SELECT channel_id, uploader_id, message_id, sha256 IS NOT NULL, reclaimed_at_ms, mime, size, "
            "       EXISTS(SELECT 1 FROM attachment_media WHERE attachment_id=?1 OR poster_id=?1) "
            "  FROM attachments WHERE id=?1;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->media_transcript_id);
        found = sqlite3_step(st) == SQLITE_ROW;
        int text_ok = found &&
            (uint64_t)sqlite3_column_int64(st, 0) == vch &&
            (uint64_t)sqlite3_column_int64(st, 1) == j->user_id &&
            sqlite3_column_type(st, 2) == SQLITE_NULL &&
            sqlite3_column_int(st, 3) &&
            sqlite3_column_int64(st, 4) == 0 &&
            sqlite3_column_text(st, 5) && strcmp((const char *)sqlite3_column_text(st, 5), "text/plain") == 0 &&
            (uint64_t)sqlite3_column_int64(st, 6) <= OCW_TRANSCRIPT_MAX &&
            sqlite3_column_int(st, 7) == 0;
        sqlite3_finalize(st);
        if (!text_ok) { r->err_code = OCW_ERR_MEDIA_INVALID; return r; }
    }

    sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
    sqlite3_prepare_v2(db,
        "INSERT INTO attachment_media(attachment_id, kind, duration_ms, width, height, poster_id, created_at_ms, "
        "  transcript_id) "
        "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8) "
        "ON CONFLICT(attachment_id) DO UPDATE SET kind=?2, duration_ms=?3, width=?4, height=?5, "
        "  poster_id=?6, transcript_id=?8;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
    sqlite3_bind_int  (st, 2, (int)j->media_kind);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)j->media_duration_ms);
    sqlite3_bind_int  (st, 4, (int)j->media_width);
    sqlite3_bind_int  (st, 5, (int)j->media_height);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)j->media_poster_id);
    sqlite3_bind_int64(st, 7, (sqlite3_int64)dbw_now_ms());
    if (j->media_transcript_id) sqlite3_bind_int64(st, 8, (sqlite3_int64)j->media_transcript_id);
    else sqlite3_bind_null(st, 8);
    int ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    /* Its words in snippets_fts under the video's id, as a snippet's are, the
     * line times left out; they go when the video's message does. */
    if (ok) {
        sqlite3_prepare_v2(db, "DELETE FROM snippets_fts WHERE rowid=?1;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
        sqlite3_step(st); sqlite3_finalize(st);
    }
    if (ok && j->media_transcript_id && j->snip_text_len) {
        char *words = malloc(j->snip_text_len + 1);
        size_t o = 0;
        for (const char *p = j->snip_text; words && p < j->snip_text + j->snip_text_len;) {
            const char *e = memchr(p, '\n', (size_t)(j->snip_text + j->snip_text_len - p));
            const char *le = e ? e : j->snip_text + j->snip_text_len;
            const char *tab = memchr(p, '\t', (size_t)(le - p));
            const char *w = tab ? tab + 1 : p;
            if (le > w) { memcpy(words + o, w, (size_t)(le - w)); o += (size_t)(le - w); words[o++] = ' '; }
            p = e ? e + 1 : le;
        }
        if (!words) ok = 0;
        else {
            sqlite3_prepare_v2(db, "INSERT INTO snippets_fts(rowid, title, body) VALUES(?1, '', ?2);", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
            sqlite3_bind_text (st, 2, words, (int)o, SQLITE_STATIC);
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
            free(words);
        }
    }
    sqlite3_exec(db, ok ? "COMMIT;" : "ROLLBACK;", NULL, NULL, NULL);
    if (!ok) { r->err_code = OCW_ERR_INTERNAL; return r; }
    r->type = OCD_RES_MEDIA_OK;
    return r;
}

/* LOOKUP authorizes a download and returns the pointer + metadata. Access is the
 * ordinary channel read check on the attachment's channel (REQ-141) — the same
 * gate as reading a message — so proxying needs no signed URL. Only a finalized
 * blob (sha256 present) is served. Read (query connection). */
ocd_dbres *ocd_dbw_process_attach_lookup(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->attachment_id = j->attachment_id;
    /* An agent's, through the HTTP API: only where it is a member, as all its
     * access is (API.md §9), not every public channel a person may read. */
    if (j->wa_method && !ocd_dbw_webapi_file_seen(db, j->attachment_id, j->user_id)) {
        r->type = OCD_RES_ATTACH_ERR; r->err_code = OCW_ERR_UNKNOWN_ATTACHMENT;
        return r;
    }

    sqlite3_stmt *st = NULL;
    /* Only what is shared is anyone else's to read (REQ-141): an upload on a
     * message, or one standing in for something that is -- a video's poster, a
     * custom emoji's picture, a call's recording -- and an avatar, below. An
     * upload never posted is its uploader's alone; to anyone else it answers
     * as one that does not exist. */
    sqlite3_prepare_v2(db,
        "SELECT a.channel_id, a.storage_key, a.filename, a.mime, a.size, a.sha256, a.reclaimed_at_ms "
        "FROM attachments a WHERE a.id=?1 AND a.sha256 IS NOT NULL AND ("
        "  a.message_id IS NOT NULL OR a.uploader_id=?2"
        "  OR EXISTS(SELECT 1 FROM users WHERE avatar_attachment_id=a.id)"
        "  OR EXISTS(SELECT 1 FROM attachment_media am JOIN attachments v ON v.id=am.attachment_id"
        "            WHERE (am.poster_id=a.id OR am.transcript_id=a.id) AND v.message_id IS NOT NULL)"
        "  OR EXISTS(SELECT 1 FROM custom_emoji WHERE attachment_id=a.id)"
        "  OR EXISTS(SELECT 1 FROM call_recordings WHERE attachment_id=a.id));", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    if (sqlite3_step(st) != SQLITE_ROW) {
        sqlite3_finalize(st);
        r->type = OCD_RES_ATTACH_ERR; r->err_code = OCW_ERR_UNKNOWN_ATTACHMENT;
        return r;
    }
    /* Tombstoned (REQ-215/217): the row survives so the message stays readable,
     * but the bytes are gone. Report that distinctly — "no longer available" is
     * a very different thing for a user to see than "no such attachment". */
    if (sqlite3_column_int64(st, 6) != 0) {
        sqlite3_finalize(st);
        r->type = OCD_RES_ATTACH_ERR; r->err_code = OCW_ERR_ATTACHMENT_GONE;
        return r;
    }
    uint64_t cid = (uint64_t)sqlite3_column_int64(st, 0);
    const char *key = (const char *)sqlite3_column_text(st, 1);
    const char *fn  = (const char *)sqlite3_column_text(st, 2);
    const char *mm  = (const char *)sqlite3_column_text(st, 3);
    uint64_t sz     = (uint64_t)sqlite3_column_int64(st, 4);
    const void *dg  = sqlite3_column_blob(st, 5);
    int dglen       = sqlite3_column_bytes(st, 5);

    /* An AVATAR is readable by every authenticated user, regardless of the
     * channel the image was uploaded to. It has to be: a picture is drawn beside
     * every message its owner wrote, in channels the viewer shares with them but the
     * uploader's own upload channel is not. The exposure is bounded by
     * ocd_dbw_process_set_avatar, which only accepts an attachment the SETTER uploaded — so
     * this cannot be used to publish somebody else's private file. */
    int is_avatar = 0;
    {
        sqlite3_stmt *av = NULL;
        sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE avatar_attachment_id=?1;", -1, &av, NULL);
        sqlite3_bind_int64(av, 1, (sqlite3_int64)j->attachment_id);
        is_avatar = (sqlite3_step(av) == SQLITE_ROW);
        sqlite3_finalize(av);
    }
    if (!is_avatar && !ocd_dbw_channel_read_access(db, cid, j->user_id)) {
        sqlite3_finalize(st);
        r->type = OCD_RES_ATTACH_ERR; r->err_code = OCW_ERR_FORBIDDEN;
        return r;
    }
    r->type = OCD_RES_ATTACH_META;
    r->channel_id = cid;
    r->storage_key = strdup(key ? key : "");
    r->filename = strdup(fn ? fn : "");
    r->mime = strdup(mm ? mm : "");
    r->att_size = sz;
    if (dg && dglen == 32) memcpy(r->att_sha256, dg, 32);
    sqlite3_finalize(st);
    return r;
}

/* Image previews (ARCH-137). STORE records what a transfer worker made of an
 * upload: its dimensions on `attachments`, and a row per rung. The rows are
 * written only while the attachment is still there and not reclaimed; if it
 * went while its previews were being made, the rungs' keys come back in
 * pv_drop for the net loop to delete, so no preview outlives its original.
 * Write. */
ocd_dbres *ocd_dbw_process_preview_store(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->attachment_id = j->attachment_id;
    r->type = OCD_RES_PREVIEW_STORED;
    sqlite3_stmt *st = NULL;
    int live = 0;
    if (sqlite3_prepare_v2(db, "SELECT reclaimed_at_ms FROM attachments WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
        live = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int64(st, 0) == 0;
    }
    sqlite3_finalize(st);
    st = NULL;
    if (live && j->pv_width && j->pv_height &&
        sqlite3_prepare_v2(db, "UPDATE attachments SET width=?2, height=?3 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->pv_width);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->pv_height);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    uint64_t now = dbw_now_ms();
    for (int i = 0; i < j->pv_count && i < 2; i++) {
        int stored = 0;
        st = NULL;
        if (live && j->pv_keys[i] &&
            sqlite3_prepare_v2(db,
                "INSERT OR REPLACE INTO attachment_previews"
                "  (attachment_id, rung, storage_key, width, height, size, mime, created_at_ms, last_used_ms)"
                " VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?8);", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
            sqlite3_bind_int  (st, 2, i + 1);
            sqlite3_bind_text (st, 3, j->pv_keys[i], -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)j->pv_w[i]);
            sqlite3_bind_int64(st, 5, (sqlite3_int64)j->pv_h[i]);
            sqlite3_bind_int64(st, 6, (sqlite3_int64)j->pv_size[i]);
            sqlite3_bind_text (st, 7, j->pv_mime[i] ? j->pv_mime[i] : "", -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 8, (sqlite3_int64)now);
            stored = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
        if (!stored && j->pv_keys[i]) r->pv_drop[i] = strdup(j->pv_keys[i]);
    }
    return r;
}

/* PREVIEW_LOOKUP: the download's own gate (ocd_dbw_process_attach_lookup: the
 * channel's read check, or an avatar's everyone), then the rung asked for. A
 * rung that was never made, or was reclaimed, is PREVIEW_MISSING, which a
 * client answers by downloading the original. Read (query connection). */
ocd_dbres *ocd_dbw_process_preview_lookup(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = ocd_dbw_process_attach_lookup(db, j);
    if (!r) return NULL;
    if (r->type != OCD_RES_ATTACH_META) {
        r->type = OCD_RES_PREVIEW_ERR;
        return r;
    }
    r->pv_rung = j->pv_rung;
    if (j->pv_rung == OCW_PREVIEW_RUNG_PAGE_WIRE) {          /* a page is drawn from the original itself */
        r->pv_key = strdup(r->storage_key ? r->storage_key : "");
        r->type = r->pv_key ? OCD_RES_PREVIEW_META : OCD_RES_PREVIEW_ERR;
        if (!r->pv_key) r->err_code = OCW_ERR_INTERNAL;
        return r;
    }
    sqlite3_stmt *st = NULL;
    r->type = OCD_RES_PREVIEW_ERR;
    r->err_code = OCW_ERR_PREVIEW_MISSING;
    if (sqlite3_prepare_v2(db,
            "SELECT storage_key, width, height, size, mime FROM attachment_previews"
            " WHERE attachment_id=?1 AND rung=?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
        sqlite3_bind_int  (st, 2, j->pv_rung);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const char *k = (const char *)sqlite3_column_text(st, 0);
            const char *m = (const char *)sqlite3_column_text(st, 4);
            r->pv_key = strdup(k ? k : "");
            r->pv_w = (uint32_t)sqlite3_column_int64(st, 1);
            r->pv_h = (uint32_t)sqlite3_column_int64(st, 2);
            r->pv_size = (uint64_t)sqlite3_column_int64(st, 3);
            r->pv_mime = strdup(m ? m : "");
            if (r->pv_key && r->pv_mime) { r->type = OCD_RES_PREVIEW_META; r->err_code = 0; }
        }
    }
    sqlite3_finalize(st);
    return r;
}

/* PREVIEW_TOUCH: a rung served, so it is the last of its kind reclaimed. Write,
 * fire and forget. */
ocd_dbres *ocd_dbw_process_preview_touch(sqlite3 *db, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE attachment_previews SET last_used_ms=?3 WHERE attachment_id=?1 AND rung=?2;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
        sqlite3_bind_int  (st, 2, j->pv_rung);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (r) { r->type = OCD_RES_OK; r->conn_id = j->conn_id; }
    return r;
}

/* Which channels hold files, with counts.
 *
 * The client used to build this from the 200-row LIST_FILES page, so a channel whose
 * newest upload fell outside that window was invisible in the Files column. One
 * GROUP BY answers it exactly, and it is cheap: the same membership filter as
 * LIST_FILES over an index that migration 0023 already added. */
ocd_dbres *ocd_dbw_process_list_file_channels(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_FILE_CHANNELS;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT a.channel_id, COUNT(*) FROM attachments a "
        " WHERE a.message_id IS NOT NULL AND a.channel_id IN "
        "       (SELECT channel_id FROM channel_members WHERE user_id=?1) "
        /* A call's chat keeps its files, reached from the call: it is in no
         * list of conversations (CALLS.md §1). */
        "   AND a.channel_id NOT IN (SELECT id FROM channels WHERE call_id IS NOT NULL) "
        /* Counted as LIST_FILES lists them: a file on a message a block
         * withheld from the asker is not theirs to count either. */
        "   AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id=?1 AND wm.message_id=a.message_id)" " AND" OCD_SQL_ABOVE_FLOOR("?1", "a.message_id") " "
        " GROUP BY a.channel_id ORDER BY COUNT(*) DESC LIMIT ?2;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)OCW_MAX_FILE_CHANNELS);
    ocw_file_channel_entry *arr = calloc(OCW_MAX_FILE_CHANNELS, sizeof *arr);
    size_t n = 0;
    while (arr && n < OCW_MAX_FILE_CHANNELS && sqlite3_step(st) == SQLITE_ROW) {
        arr[n].channel_id = (uint64_t)sqlite3_column_int64(st, 0);
        arr[n].count      = (uint32_t)sqlite3_column_int64(st, 1);
        n++;
    }
    sqlite3_finalize(st);
    r->fchans = arr; r->n_fchans = n;
    return r;
}

/* Files shared in a channel — or, with channel_id 0, across every channel the
 * caller can read (REQ-143, ARCH-91).
 *
 * Pending uploads (message_id NULL) are excluded: an upload that never reached
 * a message was never shared with anyone. Reclaimed rows are KEPT and flagged,
 * because "this was here and the bytes are gone" (REQ-215/217) is information
 * where a silently missing row is not. */
/* A file the person `?1` (and `?5`, the same) can read, as the workspace-wide
 * Files list reads it: on a message, in a conversation they are in, not
 * withheld from them by a block. `a` is the attachment. */
#define FOLDER_READABLE \
    "a.message_id IS NOT NULL AND a.channel_id IN (SELECT channel_id FROM channel_members WHERE user_id=?1) " \
    "AND" OCD_SQL_ABOVE_FLOOR("?5", "a.message_id") " " \
    "AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id=?5 AND wm.message_id=a.message_id) "

static int64_t folder_int(sqlite3 *db, const char *sql, uint64_t a, uint64_t b) {
    sqlite3_stmt *st = NULL;
    int64_t v = -1;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)a);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)b);
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return v;
}

static int folder_owned(sqlite3 *db, uint64_t folder_id, uint64_t user_id) {
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM file_folders WHERE id=?1 AND user_id=?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)folder_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)user_id);
        ok = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return ok;
}

ocd_dbres *ocd_dbw_process_list_files(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;

    /* A channel's files, to anyone who can read it (its messages carry them). */
    if (j->channel_id && !ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    r->type = OCD_RES_FILE_LIST;

    sqlite3_stmt *st = NULL;
    /* One channel reads 0023's index directly; the workspace-wide form filters
     * by membership instead, which is the same set a backfill would show. */
    /* Newest first, and the cursor is BOTH keys: two files uploaded in the same
     * millisecond order by id, so a page boundary between them neither repeats a
     * row nor drops one. `(created, id) < (?, ?)` is a row-value comparison,
     * which is exactly that rule written once. A first page asks with no cursor.
     *
     * One row more than the page is read, and not sent: it is how the daemon
     * knows whether to say there are more, without a second COUNT over the same
     * index. */
    /* One page's worth, from the configuration read at startup (config.c): the
     * query path must not read the environment, which another thread may be
     * changing. Clamped here too, because a writer driven without a loaded
     * configuration -- the suite that tests this query does exactly that -- would
     * otherwise read a page of zero rows and answer that a channel has no files. */
    int cfg_page = ocd_config_get()->file_page;
    if (cfg_page < 1 || cfg_page > (int)OCW_MAX_FILE_LIST) cfg_page = (int)OCW_MAX_FILE_LIST;
    size_t page = (size_t)cfg_page;
    int paged = j->files_before_ms != 0 || j->files_before_id != 0;
    /* A folder of the asker's (REQ-143): its files they can read now, as the
     * workspace-wide list reads them, in the same order and pages. */
    if (j->files_folder_id && !folder_owned(db, j->files_folder_id, j->user_id)) {
        r->type = OCD_RES_LIST_ERR; r->err_code = OCW_ERR_UNKNOWN_FOLDER; return r;
    }
    /* Recent is in the order its files were opened, newest first, and is one page. */
    int recent = j->files_folder_id && folder_int(db, "SELECT kind FROM file_folders WHERE id=?1 AND ?2=?2;", j->files_folder_id, 0) ==
                                           (int64_t)OCW_FOLDER_KIND_RECENT;
    if (recent) {
        if (paged) return r;
        page = OCW_RECENT_FILES;
    }
    const char *sql = recent
        ? "SELECT a.id, a.channel_id, a.message_id, a.uploader_id, a.size, "
          "       a.created_at_ms, a.reclaimed_at_ms, a.filename, a.mime, m.kind, m.duration_ms "
          "  FROM file_folder_items fi JOIN attachments a ON a.id = fi.attachment_id "
          "  LEFT JOIN attachment_media m ON m.attachment_id = a.id "
          " WHERE fi.folder_id=?7 AND " FOLDER_READABLE
          " ORDER BY fi.added_at_ms DESC, a.id DESC LIMIT ?2;"
        : j->files_folder_id
        ? (paged
        ? "SELECT a.id, a.channel_id, a.message_id, a.uploader_id, a.size, "
          "       a.created_at_ms, a.reclaimed_at_ms, a.filename, a.mime, m.kind, m.duration_ms "
          "  FROM file_folder_items fi JOIN attachments a ON a.id = fi.attachment_id "
          "  LEFT JOIN attachment_media m ON m.attachment_id = a.id "
          " WHERE fi.folder_id=?7 AND " FOLDER_READABLE
          "   AND (a.created_at_ms, a.id) < (?3, ?4) "
          " ORDER BY a.created_at_ms DESC, a.id DESC LIMIT ?2;"
        : "SELECT a.id, a.channel_id, a.message_id, a.uploader_id, a.size, "
          "       a.created_at_ms, a.reclaimed_at_ms, a.filename, a.mime, m.kind, m.duration_ms "
          "  FROM file_folder_items fi JOIN attachments a ON a.id = fi.attachment_id "
          "  LEFT JOIN attachment_media m ON m.attachment_id = a.id "
          " WHERE fi.folder_id=?7 AND " FOLDER_READABLE
          " ORDER BY a.created_at_ms DESC, a.id DESC LIMIT ?2;")
        : j->channel_id
        ? (paged
        ? "SELECT a.id, a.channel_id, a.message_id, a.uploader_id, a.size, "
          "       a.created_at_ms, a.reclaimed_at_ms, a.filename, a.mime, m.kind, m.duration_ms "
          "  FROM attachments a LEFT JOIN attachment_media m ON m.attachment_id = a.id "
          " WHERE a.channel_id=?1 AND a.message_id IS NOT NULL "
          "   AND (a.created_at_ms, a.id) < (?3, ?4) "
          "   AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id=?5 AND wm.message_id=a.message_id)" " AND" OCD_SQL_ABOVE_FLOOR("?5", "a.message_id") " "
          "   AND (?6 = '' OR instr(lower(a.filename), lower(?6)) > 0 OR instr(lower(a.mime), lower(?6)) > 0) "
          "   AND (?8 = 0 OR a.uploader_id = ?8) "
          " ORDER BY a.created_at_ms DESC, a.id DESC LIMIT ?2;"
        : "SELECT a.id, a.channel_id, a.message_id, a.uploader_id, a.size, "
          "       a.created_at_ms, a.reclaimed_at_ms, a.filename, a.mime, m.kind, m.duration_ms "
          "  FROM attachments a LEFT JOIN attachment_media m ON m.attachment_id = a.id "
          " WHERE a.channel_id=?1 AND a.message_id IS NOT NULL "
          "   AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id=?5 AND wm.message_id=a.message_id)" " AND" OCD_SQL_ABOVE_FLOOR("?5", "a.message_id") " "
          "   AND (?6 = '' OR instr(lower(a.filename), lower(?6)) > 0 OR instr(lower(a.mime), lower(?6)) > 0) "
          "   AND (?8 = 0 OR a.uploader_id = ?8) "
          " ORDER BY a.created_at_ms DESC, a.id DESC LIMIT ?2;")
        : (paged
        ? "SELECT a.id, a.channel_id, a.message_id, a.uploader_id, a.size, "
          "       a.created_at_ms, a.reclaimed_at_ms, a.filename, a.mime, m.kind, m.duration_ms "
          "  FROM attachments a LEFT JOIN attachment_media m ON m.attachment_id = a.id "
          " WHERE a.message_id IS NOT NULL AND a.channel_id IN "
          "       (SELECT channel_id FROM channel_members WHERE user_id=?1) "
          "   AND (a.created_at_ms, a.id) < (?3, ?4) "
          "   AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id=?5 AND wm.message_id=a.message_id)" " AND" OCD_SQL_ABOVE_FLOOR("?5", "a.message_id") " "
          "   AND (?6 = '' OR instr(lower(a.filename), lower(?6)) > 0 OR instr(lower(a.mime), lower(?6)) > 0) "
          "   AND (?8 = 0 OR a.uploader_id = ?8) "
          " ORDER BY a.created_at_ms DESC, a.id DESC LIMIT ?2;"
        : "SELECT a.id, a.channel_id, a.message_id, a.uploader_id, a.size, "
          "       a.created_at_ms, a.reclaimed_at_ms, a.filename, a.mime, m.kind, m.duration_ms "
          "  FROM attachments a LEFT JOIN attachment_media m ON m.attachment_id = a.id "
          " WHERE a.message_id IS NOT NULL AND a.channel_id IN "
          "       (SELECT channel_id FROM channel_members WHERE user_id=?1) "
          "   AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id=?5 AND wm.message_id=a.message_id)" " AND" OCD_SQL_ABOVE_FLOOR("?5", "a.message_id") " "
          "   AND (?6 = '' OR instr(lower(a.filename), lower(?6)) > 0 OR instr(lower(a.mime), lower(?6)) > 0) "
          "   AND (?8 = 0 OR a.uploader_id = ?8) "
          " ORDER BY a.created_at_ms DESC, a.id DESC LIMIT ?2;");
    sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)(j->channel_id && !j->files_folder_id ? j->channel_id : j->user_id));
    if (j->files_folder_id) sqlite3_bind_int64(st, 7, (sqlite3_int64)j->files_folder_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)(page + 1));
    /* The asker: a file on a message a block withheld from them is not theirs to list. */
    sqlite3_bind_int64(st, 5, (sqlite3_int64)j->user_id);
    /* A search by name (protocol 66): a file whose name or type holds it, any case. */
    sqlite3_bind_text(st, 6, j->files_name ? j->files_name : "", -1, SQLITE_STATIC);
    /* One person's files only (a profile's View files), or anyone's. */
    sqlite3_bind_int64(st, 8, (sqlite3_int64)j->files_uploader);
    if (paged) {
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->files_before_ms);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)j->files_before_id);
    }

    ocd_file_row *arr = calloc(page, sizeof *arr);
    size_t n = 0;
    while (arr && n < page && sqlite3_step(st) == SQLITE_ROW) {
        arr[n].id          = (uint64_t)sqlite3_column_int64(st, 0);
        arr[n].channel_id  = (uint64_t)sqlite3_column_int64(st, 1);
        arr[n].message_id  = (uint64_t)sqlite3_column_int64(st, 2);
        arr[n].uploader_id = (uint64_t)sqlite3_column_int64(st, 3);
        arr[n].size        = (uint64_t)sqlite3_column_int64(st, 4);
        arr[n].created_at  = (uint64_t)sqlite3_column_int64(st, 5);
        arr[n].reclaimed   = sqlite3_column_int64(st, 6) != 0;
        const unsigned char *fn = sqlite3_column_text(st, 7);
        const unsigned char *mt = sqlite3_column_text(st, 8);
        arr[n].filename = strdup(fn ? (const char *)fn : "");
        arr[n].mime     = strdup(mt ? (const char *)mt : "");
        arr[n].media_kind  = (uint8_t)sqlite3_column_int(st, 9);
        arr[n].duration_ms = (uint32_t)sqlite3_column_int64(st, 10);
        n++;
    }
    /* The page filled: whether a row beyond it exists is the one extra step. */
    r->flist_more = (n == page && sqlite3_step(st) == SQLITE_ROW) ? 1 : 0;
    sqlite3_finalize(st);
    r->flist = arr;
    r->n_flist = n;
    return r;
}

/* The export of a video message (ARCH-135). The gate is the download's: the
 * copy is the video, so whoever may read the video may have it. Then it must be
 * a video message -- an attachment with a media row of kind 1 -- whose bytes are
 * still here and are not an encrypted DM's ciphertext. The answer names the
 * copy already made for these codecs, or the source to make it from. */
ocd_dbres *ocd_dbw_process_export_lookup(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->exp_attachment_id = j->attachment_id;
    r->type = OCD_RES_EXPORT_ERR;
    r->err_code = OCW_ERR_UNKNOWN_ATTACHMENT;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT a.channel_id, a.storage_key, a.size, a.reclaimed_at_ms, m.kind, m.width, m.height"
            "  FROM attachments a LEFT JOIN attachment_media m ON m.attachment_id = a.id"
            " WHERE a.id = ?1 AND a.sha256 IS NOT NULL AND a.message_id IS NOT NULL;", -1, &st, NULL) != SQLITE_OK)
        return r;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
    if (sqlite3_step(st) != SQLITE_ROW) { sqlite3_finalize(st); return r; }
    uint64_t cid = (uint64_t)sqlite3_column_int64(st, 0);
    const char *key = (const char *)sqlite3_column_text(st, 1);
    char *src_key = strdup(key ? key : "");
    uint64_t size = (uint64_t)sqlite3_column_int64(st, 2);
    int gone = sqlite3_column_int64(st, 3) != 0;
    int video = sqlite3_column_type(st, 4) != SQLITE_NULL && sqlite3_column_int(st, 4) == 1;
    r->exp_width = (uint32_t)sqlite3_column_int(st, 5);
    r->exp_height = (uint32_t)sqlite3_column_int(st, 6);
    sqlite3_finalize(st);
    if (!src_key) { r->err_code = OCW_ERR_INTERNAL; return r; }
    if (!ocd_dbw_channel_read_access(db, cid, j->user_id)) { free(src_key); r->err_code = OCW_ERR_FORBIDDEN; return r; }
    if (gone) { free(src_key); r->err_code = OCW_ERR_ATTACHMENT_GONE; return r; }
    if (!video || ocd_dbw_channel_is_e2e(db, cid)) { free(src_key); r->err_code = OCW_ERR_MEDIA_INVALID; return r; }

    r->type = OCD_RES_EXPORT_META;
    r->channel_id = cid;
    r->exp_src_key = src_key;
    r->exp_src_size = size;
    if (sqlite3_prepare_v2(db,
            "SELECT blob_key, bytes, duration_ms FROM exported_video"
            " WHERE attachment_id = ?1 AND version = ?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
        sqlite3_bind_text(st, 2, j->exp_version ? j->exp_version : "", -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const char *bk = (const char *)sqlite3_column_text(st, 0);
            r->exp_blob_key = strdup(bk ? bk : "");
            r->exp_bytes = (uint64_t)sqlite3_column_int64(st, 1);
            r->exp_duration_ms = (uint32_t)sqlite3_column_int(st, 2);
            r->exp_cached = r->exp_blob_key != NULL;
        }
    }
    sqlite3_finalize(st);
    return r;
}

/* A finished copy becomes a cache row, unless its video went while it was being
 * made: then the row would point at a copy of nothing, and the blob is left for
 * the orphan sweep. Write, fire and forget. */
ocd_dbres *ocd_dbw_process_export_store(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = 0;
    r->type = OCD_RES_OK;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "INSERT OR REPLACE INTO exported_video"
            "  (attachment_id, version, blob_key, bytes, duration_ms, created_at_ms, last_used_ms)"
            "  SELECT ?1, ?2, ?3, ?4, ?5, ?6, ?6 FROM attachments"
            "   WHERE id = ?1 AND reclaimed_at_ms = 0;", -1, &st, NULL) != SQLITE_OK)
        return r;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
    sqlite3_bind_text (st, 2, j->exp_version ? j->exp_version : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text (st, 3, j->exp_blob_key ? j->exp_blob_key : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)j->exp_bytes);
    sqlite3_bind_int  (st, 5, (int)j->exp_duration_ms);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)dbw_now_ms());
    sqlite3_step(st);
    sqlite3_finalize(st);
    return r;
}

/* Serving a stored copy makes it recently used, which is what the storage sweep
 * evicts by. Write, fire and forget. */
ocd_dbres *ocd_dbw_process_export_touch(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = 0;
    r->type = OCD_RES_OK;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "UPDATE exported_video SET last_used_ms = ?3 WHERE attachment_id = ?1 AND version = ?2;",
            -1, &st, NULL) != SQLITE_OK)
        return r;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
    sqlite3_bind_text (st, 2, j->exp_version ? j->exp_version : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
    sqlite3_step(st);
    sqlite3_finalize(st);
    return r;
}

/* SET_ALT_TEXT: an image's description, changed by the person who uploaded it
 * and no one else. The netloop has held it to OCW_ALT_TEXT_MAX bytes of UTF-8.
 * Once the image is in a message, everyone who can read the channel is told;
 * before that, only its uploader. */
ocd_dbres *ocd_dbw_process_set_alt_text(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->attachment_id = j->attachment_id;
    r->type = OCD_RES_ALT_TEXT_ERR;
    sqlite3_stmt *st = NULL;
    int found = 0, image = 0;
    uint64_t uploader = 0;
    sqlite3_prepare_v2(db, "SELECT channel_id, COALESCE(message_id, 0), uploader_id, mime FROM attachments WHERE id=?;",
                       -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
    if (sqlite3_step(st) == SQLITE_ROW) {
        found = 1;
        r->channel_id = (uint64_t)sqlite3_column_int64(st, 0);
        r->message_id = (uint64_t)sqlite3_column_int64(st, 1);
        uploader      = (uint64_t)sqlite3_column_int64(st, 2);
        const unsigned char *m = sqlite3_column_text(st, 3);
        image = m && strncmp((const char *)m, "image/", 6) == 0;
    }
    sqlite3_finalize(st);
    if (!found)               { r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r; }
    if (uploader != j->user_id) { r->err_code = OCW_ERR_FORBIDDEN; return r; }
    if (!image)               { r->err_code = OCW_ERR_MEDIA_INVALID; return r; }
    const char *alt = j->alt ? j->alt : "";
    if (strlen(alt) > OCW_ALT_TEXT_MAX) { r->err_code = OCW_ERR_MEDIA_INVALID; return r; }
    sqlite3_prepare_v2(db, "UPDATE attachments SET alt_text=? WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_text (st, 1, alt, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->attachment_id);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { r->err_code = OCW_ERR_INTERNAL; return r; }
    size_t n = strlen(alt);
    r->body = malloc(n + 1);
    if (!r->body) { r->err_code = OCW_ERR_INTERNAL; return r; }
    memcpy(r->body, alt, n + 1);
    r->body_len = n;
    r->type = OCD_RES_ALT_TEXT;
    if (r->message_id) ocd_dbw_load_members(db, r->channel_id, r);
    else {
        r->members = malloc(sizeof *r->members);
        if (r->members) { r->members[0] = j->user_id; r->n_members = 1; }
    }
    return r;
}

/* ---- A person's own file folders (REQ-143) ---------------------------------
 * Theirs alone: every statement names the owner. A folder's count is of the
 * files in it they can read now, so one shared in a conversation they have
 * left, or on a message since deleted, is neither listed nor counted; it comes
 * back if they can read it again. The cap counts every row. */

static void folders_load(sqlite3 *db, uint64_t user_id, ocd_dbres *r) {
    r->type = OCD_RES_FILE_FOLDERS;
    r->folders = calloc(OCW_MAX_FOLDER_ROWS, sizeof *r->folders);
    if (!r->folders) return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT f.id, f.name, f.position, "
            "  (SELECT COUNT(*) FROM file_folder_items fi JOIN attachments a ON a.id = fi.attachment_id "
            "    WHERE fi.folder_id = f.id AND " FOLDER_READABLE "), f.kind "
            "FROM file_folders f WHERE f.user_id=?1 ORDER BY f.kind=0, f.kind, f.position, f.id LIMIT ?2;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)user_id);
    sqlite3_bind_int  (st, 2, (int)OCW_MAX_FOLDER_ROWS);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)user_id);
    uint64_t starred = 0;
    while (r->n_folders < OCW_MAX_FOLDER_ROWS && sqlite3_step(st) == SQLITE_ROW) {
        struct ocd_folder_row *f = &r->folders[r->n_folders++];
        const unsigned char *nm = sqlite3_column_text(st, 1);
        f->id = (uint64_t)sqlite3_column_int64(st, 0);
        f->name = strdup(nm ? (const char *)nm : "");
        f->position = (uint16_t)sqlite3_column_int(st, 2);
        f->count = (uint16_t)sqlite3_column_int(st, 3);
        f->kind = (uint8_t)sqlite3_column_int(st, 4);
        if (f->kind == OCW_FOLDER_KIND_STARRED) starred = f->id;
    }
    sqlite3_finalize(st);
    if (!starred || !(r->starred = calloc(OCW_MAX_FOLDER_FILES, sizeof *r->starred))) return;
    if (sqlite3_prepare_v2(db, "SELECT attachment_id FROM file_folder_items WHERE folder_id=?1 LIMIT ?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)starred);
        sqlite3_bind_int  (st, 2, (int)OCW_MAX_FOLDER_FILES);
        while (r->n_starred < OCW_MAX_FOLDER_FILES && sqlite3_step(st) == SQLITE_ROW)
            r->starred[r->n_starred++] = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
}

static ocd_dbres *folder_res(const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    return r;
}

static ocd_dbres *folder_err(ocd_dbres *r, uint16_t code) {
    r->type = OCD_RES_FOLDER_ERR;
    r->err_code = code;
    return r;
}

ocd_dbres *ocd_dbw_process_list_file_folders(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = folder_res(j);
    if (r) folders_load(db, j->user_id, r);
    return r;
}

static int folder_exec(sqlite3 *db, const char *sql, uint64_t a, uint64_t b, const char *text) {
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)a);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)b);
        if (text) sqlite3_bind_text(st, 3, text, -1, SQLITE_TRANSIENT);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    return ok;
}

/* Their folders numbered 0.. in the order given: `ids` with `n` of them. */
static void folders_number(sqlite3 *db, const uint64_t *ids, size_t n) {
    for (size_t i = 0; i < n; i++)
        folder_exec(db, "UPDATE file_folders SET position=?2 WHERE id=?1;", ids[i], (uint64_t)i, NULL);
}

static size_t folders_order(sqlite3 *db, uint64_t user_id, uint64_t *ids, size_t cap) {
    sqlite3_stmt *st = NULL;
    size_t n = 0;
    if (sqlite3_prepare_v2(db, "SELECT id FROM file_folders WHERE user_id=?1 AND kind=0 ORDER BY position, id;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)user_id);
        while (n < cap && sqlite3_step(st) == SQLITE_ROW) ids[n++] = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return n;
}

/* A name: not blank, at most OCW_FOLDER_NAME_MAX bytes, no control characters. */
static int folder_name_ok(const char *s) {
    if (!s) return 0;
    size_t n = strlen(s);
    int blank = 1;
    if (n == 0 || n > OCW_FOLDER_NAME_MAX) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch < 0x20 || ch == 0x7F) return 0;
        if (ch != ' ') blank = 0;
    }
    return !blank;
}

ocd_dbres *ocd_dbw_process_set_file_folder(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = folder_res(j);
    if (!r) return NULL;
    if (j->fld_op == OCW_FOLDER_CREATE || j->fld_op == OCW_FOLDER_RENAME) {
        if (!folder_name_ok(j->fld_name)) return folder_err(r, OCW_ERR_UNKNOWN_FOLDER);
    }
    if (j->fld_op != OCW_FOLDER_CREATE && !folder_owned(db, j->fld_id, j->user_id))
        return folder_err(r, OCW_ERR_UNKNOWN_FOLDER);
    if (j->fld_op != OCW_FOLDER_CREATE && folder_int(db, "SELECT kind FROM file_folders WHERE id=?1 AND ?2=?2;", j->fld_id, 0) != 0)
        return folder_err(r, OCW_ERR_FORBIDDEN);        /* Starred and Recent stay as they are */
    uint64_t ids[OCW_MAX_FILE_FOLDERS + 1];
    size_t n = folders_order(db, j->user_id, ids, OCW_MAX_FILE_FOLDERS + 1);
    switch (j->fld_op) {
    case OCW_FOLDER_CREATE:
        if (n >= OCW_MAX_FILE_FOLDERS) return folder_err(r, OCW_ERR_FOLDER_LIMIT);
        if (!folder_exec(db, "INSERT INTO file_folders(user_id, position, name) VALUES(?1, ?2, ?3);",
                         j->user_id, (uint64_t)n, j->fld_name))
            return folder_err(r, OCW_ERR_INTERNAL);
        break;
    case OCW_FOLDER_RENAME:
        folder_exec(db, "UPDATE file_folders SET name=?3 WHERE id=?1 AND user_id=?2;", j->fld_id, j->user_id, j->fld_name);
        break;
    case OCW_FOLDER_DELETE: {
        /* Its rows go with it (ON DELETE CASCADE); the files stay where they were shared. */
        folder_exec(db, "DELETE FROM file_folders WHERE id=?1 AND user_id=?2;", j->fld_id, j->user_id, NULL);
        size_t k = 0;
        for (size_t i = 0; i < n; i++) if (ids[i] != j->fld_id) ids[k++] = ids[i];
        folders_number(db, ids, k);
        break;
    }
    case OCW_FOLDER_MOVE: {
        size_t k = 0;
        for (size_t i = 0; i < n; i++) if (ids[i] != j->fld_id) ids[k++] = ids[i];
        size_t at = j->fld_position < k ? j->fld_position : k;
        memmove(&ids[at + 1], &ids[at], (k - at) * sizeof ids[0]);
        ids[at] = j->fld_id;
        folders_number(db, ids, k + 1);
        break;
    }
    default:
        return folder_err(r, OCW_ERR_UNKNOWN_FOLDER);
    }
    folders_load(db, j->user_id, r);
    r->fld_push = 1;
    return r;
}

/* A person's reserved folder of `kind`, made when `make` and there is none; 0
 * when there is none. */
static uint64_t folder_reserved(sqlite3 *db, uint64_t user_id, unsigned kind, int make) {
    static const char sql[] = "SELECT id FROM file_folders WHERE user_id=?1 AND kind=?2;";
    int64_t id = folder_int(db, sql, user_id, kind);
    if (id <= 0 && make) {
        folder_exec(db, "INSERT INTO file_folders(user_id, position, kind, name) VALUES(?1, 0, ?2, ?3);", user_id, kind,
                    kind == OCW_FOLDER_KIND_STARRED ? "Starred" : "Recent");
        id = folder_int(db, sql, user_id, kind);
    }
    return id > 0 ? (uint64_t)id : 0;
}

/* A file opened: the top of Recent, above whatever the clock says is there,
 * and the oldest past the OCW_RECENT_FILES kept dropped. */
static void recent_put(sqlite3 *db, uint64_t folder, uint64_t aid) {
    int64_t top = folder_int(db, "SELECT COALESCE(MAX(added_at_ms), 0) FROM file_folder_items WHERE folder_id=?1 AND ?2=?2;", folder, 0);
    int64_t at = (int64_t)dbw_now_ms();
    if (at <= top) at = top + 1;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "INSERT INTO file_folder_items(folder_id, attachment_id, added_at_ms) VALUES(?1, ?2, ?3) "
                               "ON CONFLICT(folder_id, attachment_id) DO UPDATE SET added_at_ms=excluded.added_at_ms;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)folder);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)aid);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)at);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    folder_exec(db, "DELETE FROM file_folder_items WHERE folder_id=?1 AND attachment_id NOT IN "
                    "(SELECT attachment_id FROM file_folder_items WHERE folder_id=?1 ORDER BY added_at_ms DESC LIMIT ?2);",
                folder, OCW_RECENT_FILES, NULL);
}

ocd_dbres *ocd_dbw_process_file_folder_item(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = folder_res(j);
    if (!r) return NULL;
    uint64_t folder = j->fld_id;
    uint8_t op = j->fld_op;
    if (op == OCW_FOLDER_ITEM_UNSTAR) {
        folder = folder_reserved(db, j->user_id, OCW_FOLDER_KIND_STARRED, 0);
        op = OCW_FOLDER_ITEM_REMOVE;
    } else if (op != OCW_FOLDER_ITEM_STAR && op != OCW_FOLDER_ITEM_OPENED) {
        if (!folder_owned(db, folder, j->user_id)) return folder_err(r, OCW_ERR_UNKNOWN_FOLDER);
        /* Recent is what was opened, and nothing else puts a file there. */
        if (op == OCW_FOLDER_ITEM_ADD && folder == folder_reserved(db, j->user_id, OCW_FOLDER_KIND_RECENT, 0))
            return folder_err(r, OCW_ERR_FORBIDDEN);
    }
    if (op == OCW_FOLDER_ITEM_ADD || op == OCW_FOLDER_ITEM_STAR || op == OCW_FOLDER_ITEM_OPENED) {
        /* Only a file they can read now. */
        sqlite3_stmt *st = NULL;
        int readable = 0;
        if (sqlite3_prepare_v2(db, "SELECT 1 FROM attachments a WHERE a.id=?2 AND " FOLDER_READABLE ";",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)j->attachment_id);
            sqlite3_bind_int64(st, 5, (sqlite3_int64)j->user_id);
            readable = sqlite3_step(st) == SQLITE_ROW;
        }
        sqlite3_finalize(st);
        if (!readable) return folder_err(r, OCW_ERR_UNKNOWN_ATTACHMENT);
        if (op != OCW_FOLDER_ITEM_ADD)
            folder = folder_reserved(db, j->user_id, op == OCW_FOLDER_ITEM_STAR ? OCW_FOLDER_KIND_STARRED : OCW_FOLDER_KIND_RECENT, 1);
        if (!folder) return folder_err(r, OCW_ERR_INTERNAL);
        int64_t had = folder_int(db, "SELECT COUNT(*) FROM file_folder_items WHERE folder_id=?1 AND attachment_id=?2;",
                                 folder, j->attachment_id);
        if (op == OCW_FOLDER_ITEM_OPENED) {
            recent_put(db, folder, j->attachment_id);
        } else if (had == 0) {
            if (folder_int(db, "SELECT COUNT(*) FROM file_folder_items WHERE folder_id=?1 AND ?2=?2;", folder, 0) >=
                (int64_t)OCW_MAX_FOLDER_FILES)
                return folder_err(r, OCW_ERR_FOLDER_LIMIT);
            sqlite3_stmt *ins = NULL;
            if (sqlite3_prepare_v2(db, "INSERT INTO file_folder_items(folder_id, attachment_id, added_at_ms) VALUES(?1, ?2, ?3);",
                                   -1, &ins, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(ins, 1, (sqlite3_int64)folder);
                sqlite3_bind_int64(ins, 2, (sqlite3_int64)j->attachment_id);
                sqlite3_bind_int64(ins, 3, (sqlite3_int64)dbw_now_ms());
                sqlite3_step(ins);
            }
            sqlite3_finalize(ins);
        }
    } else if (op == OCW_FOLDER_ITEM_REMOVE) {
        folder_exec(db, "DELETE FROM file_folder_items WHERE folder_id=?1 AND attachment_id=?2;",
                    folder, j->attachment_id, NULL);
    } else {
        return folder_err(r, OCW_ERR_UNKNOWN_FOLDER);
    }
    folders_load(db, j->user_id, r);
    r->fld_push = 1;
    return r;
}

/* Who can see a file (REQ-143): the members of the conversation it was
 * posted in, which is everyone who can read it there. A forward carries the
 * message, not the file's sharing, so it is not counted. Only someone who can
 * read the file is told; to anyone else it is refused as attach_lookup
 * refuses it, so nothing is learned of a file one cannot see. */
ocd_dbres *ocd_dbw_process_file_access(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->attachment_id = j->attachment_id;
    r->type = OCD_RES_FILE_ACCESS_ERR;
    sqlite3_stmt *st = NULL;
    uint64_t cid = 0;
    if (sqlite3_prepare_v2(db, "SELECT channel_id FROM attachments WHERE id=?1 AND sha256 IS NOT NULL "
                               "AND message_id IS NOT NULL AND reclaimed_at_ms = 0;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
        if (sqlite3_step(st) == SQLITE_ROW) cid = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    if (!cid) { r->err_code = OCW_ERR_UNKNOWN_ATTACHMENT; return r; }
    if (!ocd_dbw_channel_read_access(db, cid, j->user_id)) { r->err_code = OCW_ERR_FORBIDDEN; return r; }
    if (sqlite3_prepare_v2(db, "SELECT kind, COALESCE(name,''), (SELECT COUNT(*) FROM channel_members WHERE channel_id=?1) "
                               "FROM channels WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const char *kind = (const char *)sqlite3_column_text(st, 0);
            int dm = kind && !strcmp(kind, "dm");
            r->fa_kind = dm ? OCW_CHANNEL_KIND_DM : OCW_CHANNEL_KIND;
            r->fa_name = strdup(dm ? "" : (const char *)sqlite3_column_text(st, 1));
            r->fa_members = (uint32_t)sqlite3_column_int64(st, 2);
            r->channel_id = cid;
            r->type = OCD_RES_FILE_ACCESS;
        } else {
            r->err_code = OCW_ERR_UNKNOWN_ATTACHMENT;
        }
    }
    sqlite3_finalize(st);
    return r;
}

/* EDIT_SNIPPET (REQ-226): a snippet's uploader puts new text on its message.
 * The new text is an upload of its own, marked a snippet as any is (its size
 * cap, storage and search index with it); here it takes the old one's place,
 * and the old one, unlinked, goes with the orphan sweep. Refused FORBIDDEN to
 * anyone but the uploader, on a deleted message or outside the edit window;
 * MEDIA_INVALID unless the new one is the asker's own finished, unsent snippet
 * in the same conversation. */
ocd_dbres *ocd_dbw_process_edit_snippet(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->message_id = j->message_id;
    r->type = OCD_RES_LIST_ERR;
    r->err_code = OCW_ERR_FORBIDDEN;
    sqlite3_stmt *st = NULL;
    uint64_t cid = 0, up = 0, created = 0;
    int kind = 0, deleted = 1, found = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT a.channel_id, a.uploader_id, COALESCE(md.kind,0), m.deleted_at_ms IS NOT NULL, m.created_at_ms "
            "  FROM attachments a JOIN messages m ON m.id = a.message_id "
            "  LEFT JOIN attachment_media md ON md.attachment_id = a.id "
            " WHERE a.id=?1 AND a.message_id=?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->message_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            found = 1;
            cid = (uint64_t)sqlite3_column_int64(st, 0);
            up = (uint64_t)sqlite3_column_int64(st, 1);
            kind = sqlite3_column_int(st, 2);
            deleted = sqlite3_column_int(st, 3);
            created = (uint64_t)sqlite3_column_int64(st, 4);
        }
    }
    sqlite3_finalize(st);
    if (!found) { r->err_code = OCW_ERR_UNKNOWN_ATTACHMENT; return r; }
    if (kind != OCW_MEDIA_SNIPPET) { r->err_code = OCW_ERR_MEDIA_INVALID; return r; }
    if (up != j->user_id || deleted) return r;
    {   /* The edit window, as a message's (OPENCHIME_EDIT_WINDOW). */
        int64_t win = ocd_config_window_ms(ocd_config_get()->edit_window);
        if (win == 0 || (win > 0 && (int64_t)dbw_now_ms() - (int64_t)created > win)) return r;
    }
    /* The new text: hers, finished, unsent, a snippet, here. */
    int ok = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT 1 FROM attachments a JOIN attachment_media md ON md.attachment_id = a.id "
            " WHERE a.id=?1 AND a.uploader_id=?2 AND a.channel_id=?3 AND a.message_id IS NULL "
            "   AND a.sha256 IS NOT NULL AND a.reclaimed_at_ms = 0 AND md.kind=?4;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->snip_new_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)cid);
        sqlite3_bind_int(st, 4, (int)OCW_MEDIA_SNIPPET);
        ok = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    if (!ok) { r->err_code = OCW_ERR_MEDIA_INVALID; return r; }
    uint64_t now = dbw_now_ms();
    sqlite3_exec(db, "SAVEPOINT snip_edit;", NULL, NULL, NULL);
    int fine = 1;
    const char *const sql[3] = {
        "UPDATE attachments SET message_id=NULL WHERE id=?1;",
        "UPDATE attachments SET message_id=?2 WHERE id=?3;",
        "UPDATE attachment_media SET edited_at_ms=?4 WHERE attachment_id=?3;",
    };
    for (int k = 0; k < 3 && fine; k++) {
        fine = sqlite3_prepare_v2(db, sql[k], -1, &st, NULL) == SQLITE_OK;
        if (fine) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->attachment_id);
            if (k >= 1) { sqlite3_bind_int64(st, 2, (sqlite3_int64)j->message_id); sqlite3_bind_int64(st, 3, (sqlite3_int64)j->snip_new_id); }
            if (k == 2) sqlite3_bind_int64(st, 4, (sqlite3_int64)now);
            fine = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
        st = NULL;
    }
    sqlite3_exec(db, fine ? "RELEASE snip_edit;" : "ROLLBACK TO snip_edit; RELEASE snip_edit;", NULL, NULL, NULL);
    if (!fine) { r->err_code = OCW_ERR_INTERNAL; return r; }
    r->type = OCD_RES_SNIPPET_EDITED;
    r->channel_id = cid;
    r->attachment_id = j->attachment_id;
    ocd_dbw_load_message_attachments(db, j->message_id, r->attach, &r->n_attach);
    ocd_dbw_load_members(db, cid, r);
    return r;
}
