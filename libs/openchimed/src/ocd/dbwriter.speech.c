/* The database writer (dbwriter.h): read-aloud's and voice input's stored work
 * (REQ-291-293, ARCH-111, ARCH-112). */

#include "ocd/dbwriter.priv.h"

/* The names a mention resolves to, for the speakable text. The roster is looked
 * up per name rather than preloaded: a message has at most a handful of mentions
 * (OCT_MENTION_MAX), and the same query the mention store uses answers it. */
typedef struct { sqlite3 *db; uint64_t channel_id; char name[64]; } speak_names;

static const char *speak_resolve(void *ctx, const char *name) {
    speak_names *sn = ctx;
    sqlite3_stmt *st = NULL;
    /* An id-form mention (<@U42>) comes as "U<digits>" (speakable.h). */
    uint64_t id = 0;
    if (name[0] == 'U' && name[1]) {
        const char *p = name + 1;
        while (*p >= '0' && *p <= '9') p++;
        if (!*p) id = strtoull(name + 1, NULL, 10);
    }
    if (sqlite3_prepare_v2(sn->db,
            "SELECT u.display_name FROM users u"
            "  JOIN channel_members cm ON cm.user_id = u.id"
            " WHERE cm.channel_id = ?1 AND u.disabled = 0"
            "   AND (CASE WHEN ?3 <> 0 THEN u.id = ?3"
            "             ELSE lower(u.display_name) = lower(?2) END) LIMIT 1;", -1, &st, NULL) != SQLITE_OK)
        return NULL;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)sn->channel_id);
    sqlite3_bind_text(st, 2, name, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)id);
    const char *out = NULL;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *dn = sqlite3_column_text(st, 0);
        if (dn) { snprintf(sn->name, sizeof sn->name, "%s", (const char *)dn); out = sn->name; }
    }
    sqlite3_finalize(st);
    return out;
}

/* A rendering's handle: what was said and who says it, so the same text in the
 * same voice is one rendering and an edit is simply another handle. Shared by
 * messages and voice previews, which is what lets a preview use the cache. */
static void tts_handle_of(const char *text, size_t n, int voice, uint8_t out[32]) {
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    mbedtls_sha256_update(&sha, (const unsigned char *)text, n);
    mbedtls_sha256_update(&sha, (const unsigned char *)"\0", 1);
    mbedtls_sha256_update(&sha, (const unsigned char *)&voice, sizeof voice);
    mbedtls_sha256_finish(&sha, out);
    mbedtls_sha256_free(&sha);
}

/* Whether `r`'s handle is already rendered for this model version. */
static void tts_probe_cache(sqlite3 *db, const ocd_job *j, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT blob_key, bytes, duration_ms FROM rendered_audio"
            " WHERE handle = ?1 AND model_version = ?2;", -1, &st, NULL) != SQLITE_OK) return;
    sqlite3_bind_blob(st, 1, r->tts_handle, 32, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, j->tts_model_version ? j->tts_model_version : "", -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW) {
        r->tts_cached = 1;
        r->tts_blob_key = strdup((const char *)sqlite3_column_text(st, 0));
        r->tts_bytes = (uint64_t)sqlite3_column_int64(st, 1);
        r->tts_duration_ms = (uint32_t)sqlite3_column_int(st, 2);
    }
    sqlite3_finalize(st);
}

/* Everything one AUDIO_GET needs to decide (ARCH-111): the read gate, what is
 * said, in whose voice, and whether that rendering already exists. Read. */
ocd_dbres *ocd_dbw_process_tts_lookup(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->tts_seq = j->tts_seq;
    r->message_id = j->message_id;
    r->type = OCD_RES_TTS_ERR;
    r->err_code = OCW_ERR_UNKNOWN_MESSAGE;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT m.channel_id, m.author_id, m.deleted_at_ms IS NOT NULL, m.body,"
            "       COALESCE(u.voice_id,''), COALESCE(u.pronouns,''), m.kind,"
            /* An action (REQ-058) is said as its actor doing it: the name
             * first, then the action text. */
            "       ac.text_start, COALESCE(ac.actor_name, u.display_name, '')"
            "  FROM messages m LEFT JOIN users u ON u.id = m.author_id"
            "  LEFT JOIN actions ac ON ac.message_id = m.id"
            " WHERE m.id = ?1;", -1, &st, NULL) != SQLITE_OK)
        return r;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    if (sqlite3_step(st) != SQLITE_ROW || sqlite3_column_int(st, 2) != 0) {
        sqlite3_finalize(st);
        return r;
    }
    uint64_t cid = (uint64_t)sqlite3_column_int64(st, 0);
    uint64_t author = (uint64_t)sqlite3_column_int64(st, 1);
    const char *body = (const char *)sqlite3_column_blob(st, 3);
    size_t body_len = (size_t)sqlite3_column_bytes(st, 3);
    char have_voice[64], pronouns[64];
    snprintf(have_voice, sizeof have_voice, "%s", (const char *)sqlite3_column_text(st, 4));
    snprintf(pronouns, sizeof pronouns, "%s", (const char *)sqlite3_column_text(st, 5));
    /* A call event (REQ-304) is not something its author said: nothing to read. */
    if (sqlite3_column_int(st, 6) != OCW_MSG_KIND_MESSAGE) body_len = 0;
    char actor[128] = "";
    if (sqlite3_column_type(st, 7) != SQLITE_NULL) {
        size_t ts = (size_t)sqlite3_column_int64(st, 7);
        if (ts < body_len) { body += ts; body_len -= ts; }
        snprintf(actor, sizeof actor, "%s", (const char *)sqlite3_column_text(st, 8));
    }
    char *body_copy = body_len ? malloc(body_len) : NULL;
    if (body_copy) memcpy(body_copy, body, body_len);
    sqlite3_finalize(st);

    /* The same gate as reading the message: speech is the message (REQ-291).
     * An encrypted DM's is ciphertext, nothing to say (PRIVATE-DM.md). */
    if (!ocd_dbw_channel_read_access(db, cid, j->user_id) || ocd_dbw_channel_is_e2e(db, cid)) {
        free(body_copy);
        r->err_code = OCW_ERR_FORBIDDEN;
        return r;
    }
    r->channel_id = cid;
    r->tts_author_id = author;

    speak_names sn = { db, cid, "" };
    char *speak = malloc(OCT_SPEAK_MAX + 1);
    size_t n = 0;
    if (speak && body_copy) {
        /* The actor's name, then the action, as one text: one rendering, and its
         * handle changes when either does. */
        size_t pre = 0;
        if (actor[0]) pre = (size_t)snprintf(speak, OCT_SPEAK_MAX + 1, "%s ", actor);
        if (pre > OCT_SPEAK_MAX / 2) pre = 0;
        size_t said = oct_speakable(body_copy, body_len, speak_resolve, &sn, speak + pre, OCT_SPEAK_MAX + 1 - pre);
        n = said ? pre + said : 0;
    }
    free(body_copy);
    if (n == 0) {
        free(speak);
        r->err_code = OCW_ERR_NOT_RENDERABLE;          /* nothing to say (REQ-294) */
        return r;
    }

    int persist = 0;
    int voice = ocd_voice_pick(j->tts_lang, j->tts_voices, have_voice, pronouns, author, &persist);
    r->tts_voice = (uint8_t)voice;
    r->tts_persist = (uint8_t)persist;

    /* The handle is what was said and who says it, so the same text in the same
     * voice is one rendering and an edit is simply another handle. */
    tts_handle_of(speak, n, voice, r->tts_handle);
    r->type = OCD_RES_TTS_META;
    r->tts_text = speak;
    tts_probe_cache(db, j, r);
    return r;
}

/* Voice input's check before a segment is recognized (ARCH-112): the same
 * access a typed message would need, read-only -- free talk posts, so it needs
 * post access (a public channel the user has not joined is fine: the send will
 * join them, as a typed send does); push to talk only returns the words to the
 * speaker's own composer, so read access is enough. On success, the members'
 * display names, for a spoken "at Name". */
ocd_dbres *ocd_dbw_process_stt_prep(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_STT_PREP;
    r->stt_req = j->stt_req;
    r->channel_id = j->channel_id;
    uint8_t is_public = 0;
    if (!ocd_dbw_channel_exists(db, j->channel_id, &is_public)) { r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r; }
    int member = ocd_dbw_is_member(db, j->channel_id, j->user_id);
    if (j->stt_mode == OCW_STT_MODE_FREE) {
        if (ocd_dbw_channel_is_archived(db, j->channel_id)) { r->err_code = OCW_ERR_CHANNEL_ARCHIVED; return r; }
        if (!member && !is_public) { r->err_code = OCW_ERR_NOT_A_MEMBER; return r; }
    } else if (!member && !is_public) {
        r->err_code = OCW_ERR_NOT_A_MEMBER;
        return r;
    }
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT u.display_name FROM channel_members m JOIN users u ON u.id = m.user_id "
            "WHERE m.channel_id = ?1 AND u.disabled = 0 AND u.display_name IS NOT NULL "
            "AND u.display_name <> '' LIMIT 512;", -1, &st, NULL) != SQLITE_OK)
        return r;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    size_t cap = 16;
    r->stt_names = malloc(cap * sizeof *r->stt_names);
    while (r->stt_names && sqlite3_step(st) == SQLITE_ROW) {
        if (r->n_stt_names == cap) {
            char **g = realloc(r->stt_names, cap * 2 * sizeof *g);
            if (!g) break;
            r->stt_names = g;
            cap *= 2;
        }
        const char *name = (const char *)sqlite3_column_text(st, 0);
        char *dup = name ? strdup(name) : NULL;
        if (dup) r->stt_names[r->n_stt_names++] = dup;
    }
    sqlite3_finalize(st);
    return r;
}

/* A voice's audition (REQ-292): its preview sentence, through exactly the path a
 * message takes -- the same handle, so the same cache, so each voice's sample is
 * rendered once for the whole deployment and then served. It is nobody's message:
 * there is no read gate, no author and no voice to persist, and it answers as
 * message 0, which no message is. */
ocd_dbres *ocd_dbw_process_tts_preview(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->tts_seq = j->tts_seq;
    r->message_id = 0;
    r->type = OCD_RES_TTS_ERR;
    r->err_code = OCW_ERR_NOT_RENDERABLE;
    /* A person's name (REQ-240): what they said it sounds like; none, nothing
     * to render. */
    char *said = NULL;
    if (!j->tts_text && j->target_user_id) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, "SELECT COALESCE(pronunciation,'') FROM users WHERE id=?;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->target_user_id);
            if (sqlite3_step(st) == SQLITE_ROW) said = strdup((const char *)sqlite3_column_text(st, 0));
        }
        sqlite3_finalize(st);
    }
    const char *text = j->tts_text ? j->tts_text : said;
    if (!text || !text[0]) { free(said); return r; }
    int voice = (int)j->tts_voice;
    r->tts_voice = (uint8_t)voice;
    tts_handle_of(text, strlen(text), voice, r->tts_handle);
    r->tts_text = strdup(text);
    free(said);
    if (!r->tts_text) { r->err_code = OCW_ERR_INTERNAL; return r; }
    r->type = OCD_RES_TTS_META;
    r->tts_warm = j->tts_warm;
    tts_probe_cache(db, j, r);
    return r;
}

/* A finished rendering becomes a cache row. Write, fire and forget: if it is
 * lost the next request renders again, which is the whole point of a cache that
 * needs no tombstone. */
ocd_dbres *ocd_dbw_process_tts_store(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = 0;
    /* Said whether or not the row went in: the net thread lets go of the
     * rendering either way, and a lookup after a failed write renders again. */
    r->type = OCD_RES_TTS_STORED;
    memcpy(r->tts_handle, j->tts_handle, 32);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "INSERT OR REPLACE INTO rendered_audio"
            "  (handle, model_version, blob_key, bytes, duration_ms, created_at_ms, last_used_ms)"
            "  VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?6);", -1, &st, NULL) != SQLITE_OK)
        return r;
    uint64_t now = dbw_now_ms();
    sqlite3_bind_blob (st, 1, j->tts_handle, 32, SQLITE_TRANSIENT);
    sqlite3_bind_text (st, 2, j->tts_model_version ? j->tts_model_version : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text (st, 3, j->tts_blob_key ? j->tts_blob_key : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)j->tts_bytes);
    sqlite3_bind_int  (st, 5, (int)j->tts_duration_ms);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)now);
    sqlite3_step(st);
    sqlite3_finalize(st);
    return r;
}

/* Serving a stored rendering makes it recently used, which is what the storage
 * sweep evicts by. Write, fire and forget. */
ocd_dbres *ocd_dbw_process_tts_touch(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = 0;
    r->type = OCD_RES_OK;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "UPDATE rendered_audio SET last_used_ms = ?3"
            " WHERE handle = ?1 AND model_version = ?2;", -1, &st, NULL) != SQLITE_OK)
        return r;
    sqlite3_bind_blob (st, 1, j->tts_handle, 32, SQLITE_TRANSIENT);
    sqlite3_bind_text (st, 2, j->tts_model_version ? j->tts_model_version : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
    sqlite3_step(st);
    sqlite3_finalize(st);
    return r;
}

/* A message's speech was looked up under a handle (REQ-250): recorded, so the
 * rendering goes when the message ages out. Fire and forget, as a touch is. */
ocd_dbres *ocd_dbw_process_tts_use(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = 0;
    r->type = OCD_RES_OK;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "INSERT OR IGNORE INTO rendered_audio_uses(message_id, handle)"
            " SELECT id, ?2 FROM messages WHERE id = ?1;", -1, &st, NULL) != SQLITE_OK)
        return r;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    sqlite3_bind_blob (st, 2, j->tts_handle, 32, SQLITE_TRANSIENT);
    sqlite3_step(st);
    sqlite3_finalize(st);
    return r;
}

/* Write back the voice the daemon chose for an author, once, so the profile
 * shows it. Never overwrites a voice the user set. Write, fire and forget. */
ocd_dbres *ocd_dbw_process_tts_voice_set(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = 0;
    r->type = OCD_RES_OK;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "UPDATE users SET voice_id = ?2"
            " WHERE id = ?1 AND (voice_id IS NULL OR voice_id = '');", -1, &st, NULL) != SQLITE_OK)
        return r;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_text (st, 2, j->pf_voice_id ? j->pf_voice_id : "", -1, SQLITE_TRANSIENT);
    sqlite3_step(st);
    sqlite3_finalize(st);
    return r;
}
