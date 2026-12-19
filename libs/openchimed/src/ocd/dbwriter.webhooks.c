/* The database writer (dbwriter.h): incoming and outgoing webhooks
 * (WEBHOOKS.md). */

#include "ocd/dbwriter.priv.h"

#define OWH_N_EVENTS (sizeof OWH_EVENTS / sizeof OWH_EVENTS[0])

/*
 * An owner or admin points the workspace at an https address and names the
 * events it is sent and the channels they come from. Each event a webhook
 * receives is queued here, as a row of webhook_deliveries, in the transaction
 * that wrote the event; the delivery worker (libs/openchimed/src/ocd/webhooks_out.c) takes the
 * rows due, signs and sends them, and says how each went. */

/* The events a webhook can be sent, in the order a list shows them. */
static const char *const OWH_EVENTS[] = {
    "message", "reaction_added", "reaction_removed", "member_joined_channel",
    "member_left_channel", "channel_rename", "channel_archive", "channel_unarchive",
    "user_change", "channel_created", "team_join", "pin_added", "pin_removed", "emoji_changed",
    "file_shared", "subteam_created", "subteam_updated", "subteam_members_changed",
};

const char *ocd_dbw_owh_event_at(size_t i) { return i < OWH_N_EVENTS ? OWH_EVENTS[i] : NULL; }

/* Incoming webhooks (REQ-170, ARCH-32). CREATE_WEBHOOK mints a per-channel token
 * for a client that can post to the channel; the raw 32-byte token is returned
 * once (only its SHA-256 is stored, like a session). Write. */
ocd_dbres *ocd_dbw_process_create_webhook(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;

    int acc = ocd_dbw_channel_post_access(db, j->channel_id, j->user_id);
    if (acc == CH_UNKNOWN) { r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r; }
    if (acc == CH_DENIED)  { r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER;   return r; }
    if (acc == CH_ARCHIVED){ r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_CHANNEL_ARCHIVED; return r; }
    if (ocd_dbw_channel_is_e2e(db, j->channel_id)) { r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r; }

    uint8_t token[OCW_SESSION_TOKEN_LEN], hash[OCD_SHA256_LEN];
    if (ocd_rand_bytes(token, sizeof token) != 0 || ocd_sha256(token, sizeof token, hash) != 0) {
        r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
    }
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "INSERT INTO webhooks(channel_id, creator_id, token_hash, label, created_at_ms) "
        "VALUES(?, ?, ?, ?, ?);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_bind_blob (st, 3, hash, sizeof hash, SQLITE_TRANSIENT);
    sqlite3_bind_text (st, 4, j->ch_name ? j->ch_name : "", -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)dbw_now_ms());
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }

    r->type = OCD_RES_WEBHOOK_CREATED;
    r->message_id = (uint64_t)sqlite3_last_insert_rowid(db);  /* webhook id */
    /* AFTER last_insert_rowid is read: ocd_dbw_audit_log INSERTs a row of its own, which
     * would otherwise become "the last inserted row" and hand the caller the
     * audit entry's id instead of the webhook's. Any audit call placed near an
     * INSERT whose generated id is still needed has to come after that read. */
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "webhook.create", j->user_id,
                r->message_id, NULL, 1, NULL);
    memcpy(r->session_token, token, sizeof token);            /* raw token, shown once */
    return r;
}

/* WEBHOOK_POST resolves a token presented over HTTP and posts the message body
 * as the webhook's creator (REQ-170). Each POST is a fresh message (no
 * idempotency — the sender is an uncontrolled third party). Result carries the
 * SEND-style broadcast fields so the net thread fans it out to members. Write. */
ocd_dbres *ocd_dbw_process_webhook_post(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;

    uint8_t hash[OCD_SHA256_LEN];
    if (j->token_len != OCW_SESSION_TOKEN_LEN || ocd_sha256(j->token, j->token_len, hash) != 0) {
        r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_UNKNOWN_WEBHOOK; return r;
    }
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT w.channel_id, w.creator_id, w.label FROM webhooks w JOIN users u ON u.id=w.creator_id "
        " WHERE w.token_hash=? AND w.disabled=0 AND u.disabled=0;", -1, &st, NULL);
    sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_TRANSIENT);
    int found = sqlite3_step(st) == SQLITE_ROW;
    uint64_t cid = found ? (uint64_t)sqlite3_column_int64(st, 0) : 0;
    uint64_t creator = found ? (uint64_t)sqlite3_column_int64(st, 1) : 0;
    const char *label = found ? (const char *)sqlite3_column_text(st, 2) : NULL;
    char *label_dup = (label && label[0]) ? strdup(label) : NULL;  /* copy before finalize */
    sqlite3_finalize(st);
    if (!found) { free(label_dup); r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_UNKNOWN_WEBHOOK; return r; }

    /* Archived is read-only (REQ-035), and that has to hold for the ONE writer
     * that is not a client. SEND, SEND_REPLY and UPLOAD_BEGIN inherit it from
     * ocd_dbw_channel_post_access; a webhook post cannot use that function, because it
     * would also re-check the creator's membership and so silently break every
     * webhook whose creator has since left the channel — a different change
     * from this one. The archived test is therefore made directly, against the
     * same helper that function uses, so the two cannot disagree about what
     * archived means.
     *
     * Without it a third party holding a token wrote into a channel the product
     * presents as read-only: the composer is locked, the About panel says
     * "Archived", and the message was still stored, broadcast to every member,
     * and answered with {"ok":true}. */
    if (ocd_dbw_channel_is_archived(db, cid)) {
        free(label_dup);
        r->type = OCD_RES_WEBHOOK_ERR;
        r->err_code = OCW_ERR_CHANNEL_ARCHIVED;
        return r;
    }

    /* Post as the webhook's label (display-name override, REQ-170), falling back
     * to the creator's identity if the webhook was created without a label. */
    uint64_t ts = dbw_now_ms();
    /* The message and the action it may be (REQ-058) land together; an action
     * a webhook posts is told in its label, as the message is. */
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    sqlite3_prepare_v2(db,
        "INSERT INTO messages(channel_id, author_id, body, created_at_ms, author_name) VALUES(?, ?, ?, ?, ?);",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)creator);
    sqlite3_bind_blob (st, 3, j->body, (int)j->body_len, SQLITE_STATIC);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)ts);
    if (label_dup) sqlite3_bind_text(st, 5, label_dup, -1, SQLITE_STATIC);
    else           sqlite3_bind_null(st, 5);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        free(label_dup); r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
    }
    uint64_t mid = (uint64_t)sqlite3_last_insert_rowid(db);
    ocd_dbw_store_action(db, mid);
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);

    r->type = OCD_RES_WEBHOOK_POSTED;
    r->message_id = mid;
    ocd_dbw_append_action(db, r, mid, cid, 1);   /* always: the client pairs them (ARCH-115) */
    r->channel_id = cid;
    r->author_id = creator;
    r->author_name = label_dup;   /* transferred; freed by ocd_dbres_free */
    r->server_time = ts;
    if (j->body_len) { r->body = malloc(j->body_len); if (r->body) { memcpy(r->body, j->body, j->body_len); r->body_len = j->body_len; } }
    r->broadcast_stored = ocd_dbw_broadcast_stored(db, mid);
    ocd_dbw_load_members(db, cid, r);
    return r;
}

/* List a channel's webhooks (REQ-170) — ids, labels, disabled flag; never the
 * token. Gated on channel read access (a member/public-channel viewer). Read. */
ocd_dbres *ocd_dbw_process_list_webhooks(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    if (!ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    r->type = OCD_RES_WEBHOOK_LIST;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT id, channel_id, label, disabled FROM webhooks WHERE channel_id=? ORDER BY id;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    size_t cap = 8;
    r->whlist = malloc(cap * sizeof *r->whlist);
    while (r->whlist && sqlite3_step(st) == SQLITE_ROW) {
        if (r->n_whlist == cap) { cap *= 2; ocd_webhook_row *g = realloc(r->whlist, cap * sizeof *g); if (!g) break; r->whlist = g; }
        ocd_webhook_row *e = &r->whlist[r->n_whlist++];
        e->id = (uint64_t)sqlite3_column_int64(st, 0);
        e->channel_id = (uint64_t)sqlite3_column_int64(st, 1);
        e->label = strdup((const char *)sqlite3_column_text(st, 2));
        e->disabled = (uint8_t)sqlite3_column_int(st, 3);
    }
    sqlite3_finalize(st);
    return r;
}

/* Delete a webhook (REQ-170). The actor must be a member of the webhook's
 * channel (same gate as creating one). Write. */
ocd_dbres *ocd_dbw_process_delete_webhook(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;

    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT channel_id FROM webhooks WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);   /* webhook id carried in message_id */
    int found = sqlite3_step(st) == SQLITE_ROW;
    uint64_t cid = found ? (uint64_t)sqlite3_column_int64(st, 0) : 0;
    sqlite3_finalize(st);
    if (!found) { r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_UNKNOWN_WEBHOOK; return r; }
    if (!ocd_dbw_is_member(db, cid, j->user_id)) { r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r; }

    sqlite3_prepare_v2(db, "DELETE FROM webhooks WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "webhook.delete", j->user_id,
                j->message_id, NULL, 1, NULL);   /* webhook id rides message_id */
    r->type = OCD_RES_WEBHOOK_DELETED;
    r->message_id = j->message_id;   /* echo the removed id */
    return r;
}

/* Whether `url` is an address a webhook may have: https, a host, no space or
 * control character. Any host: the address is the owner's or admin's choice. */
static int owh_url_ok(const char *url) {
    if (!url) return 0;
    size_t n = strlen(url);
    if (n <= 8 || n > 2048 || strncasecmp(url, "https://", 8) != 0) return 0;
    if (url[8] == '/' || url[8] == '?' || url[8] == '#') return 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)url[i] <= 0x20 || url[i] == 0x7f) return 0;
    return 1;
}

/* The event names in `in` (separated by spaces) into `out`, each once and in
 * the catalog's order. 0, or -1 for an empty list or a name not allowed. */
static int owh_events_canon(const char *in, char *out, size_t cap) {
    int want[OWH_N_EVENTS] = { 0 };
    int any = 0;
    const char *p = in ? in : "";
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char *e = p;
        while (*e && *e != ' ') e++;
        size_t k = 0;
        for (; k < OWH_N_EVENTS; k++)
            if (strlen(OWH_EVENTS[k]) == (size_t)(e - p) && memcmp(OWH_EVENTS[k], p, (size_t)(e - p)) == 0) break;
        if (k == OWH_N_EVENTS) return -1;
        want[k] = 1; any = 1;
        p = e;
    }
    if (!any) return -1;
    size_t n = 0;
    out[0] = '\0';
    for (size_t k = 0; k < OWH_N_EVENTS; k++) {
        if (!want[k]) continue;
        int w = snprintf(out + n, cap - n, "%s%s", n ? " " : "", OWH_EVENTS[k]);
        if (w < 0 || (size_t)w >= cap - n) return -1;
        n += (size_t)w;
    }
    return 0;
}

static ocd_dbres *owh_refuse(const ocd_job *j, uint16_t code) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_OUTWH_ERR;
    r->err_code = code;
    return r;
}

/* The webhooks into `r` as OCD_RES_OUTWH_LIST, oldest first: never a secret. */
static void fill_owh_rows(sqlite3 *db, ocd_dbres *r) {
    r->type = OCD_RES_OUTWH_LIST;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT id, url, events, enabled, disabled_reason, created_by, created_at_ms"
            " FROM outgoing_webhooks ORDER BY id;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return;
    }
    while (sqlite3_step(st) == SQLITE_ROW && r->n_owh_rows < OCW_OUTWH_LIST_MAX) {
        ocd_outwh_row *g = realloc(r->owh_rows, (r->n_owh_rows + 1) * sizeof *g);
        if (!g) break;
        r->owh_rows = g;
        ocd_outwh_row *o = &r->owh_rows[r->n_owh_rows++];
        memset(o, 0, sizeof *o);
        o->id = (uint64_t)sqlite3_column_int64(st, 0);
        o->url = strdup((const char *)sqlite3_column_text(st, 1));
        o->events = strdup((const char *)sqlite3_column_text(st, 2));
        o->enabled = (uint8_t)sqlite3_column_int(st, 3);
        o->disabled_reason = strdup((const char *)sqlite3_column_text(st, 4));
        o->created_by = (uint64_t)sqlite3_column_int64(st, 5);
        o->created_at_ms = (uint64_t)sqlite3_column_int64(st, 6);
        sqlite3_stmt *c = NULL;
        if (sqlite3_prepare_v2(db, "SELECT channel_id FROM outgoing_webhook_channels WHERE webhook_id=?1"
                                   " ORDER BY channel_id;", -1, &c, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(c, 1, (sqlite3_int64)o->id);
            while (sqlite3_step(c) == SQLITE_ROW && o->n_channels < OCW_OUTWH_MAX_CHANNELS)
                o->channels[o->n_channels++] = (uint64_t)sqlite3_column_int64(c, 0);
        }
        sqlite3_finalize(c);
    }
    sqlite3_finalize(st);
}

/* Whether there are as many webhooks as the list shows: one more would be sent
 * events that nobody could see, turn off or delete. */
static int owh_full(sqlite3 *db) {
    sqlite3_stmt *st = NULL;
    int full = 1;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM outgoing_webhooks;", -1, &st, NULL) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW)
        full = sqlite3_column_int(st, 0) >= (int)OCW_OUTWH_LIST_MAX;
    sqlite3_finalize(st);
    return full;
}

/* Asked twice for one webhook: before its endpoint is checked, and, with
 * owh_verified, after, when everything is judged again. */
ocd_dbres *ocd_dbw_process_owh_create(ocd_dbwriter *w, const ocd_job *j) {
    sqlite3 *db = w->db;
    if (!ocd_dbw_actor_manages(db, j->user_id)) return owh_refuse(j, OCW_ERR_FORBIDDEN);
    if (!owh_url_ok(j->owh_url)) return owh_refuse(j, OCW_ERR_WEBHOOK_URL);
    char events[512];
    if (owh_events_canon(j->owh_events, events, sizeof events) != 0) return owh_refuse(j, OCW_ERR_WEBHOOK_EVENT);
    if (j->owh_n_channels > OCW_OUTWH_MAX_CHANNELS) return owh_refuse(j, OCW_ERR_FORBIDDEN);
    for (uint16_t i = 0; i < j->owh_n_channels; i++) {
        int named = ocd_dbw_owh_channel_named(db, j->owh_channels[i]);
        if (named < 0) return owh_refuse(j, OCW_ERR_UNKNOWN_CHANNEL);
        if (!named) return owh_refuse(j, OCW_ERR_FORBIDDEN);   /* a DM or group DM */
    }
    if (owh_full(db)) return owh_refuse(j, OCW_ERR_WEBHOOK_LIMIT);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    r->owh_url = strdup(j->owh_url);
    r->owh_events = strdup(events);
    r->owh_n_channels = j->owh_n_channels;
    memcpy(r->owh_channels, j->owh_channels, j->owh_n_channels * sizeof j->owh_channels[0]);
    if (!j->owh_verified) {
        /* Not saved yet: the endpoint is checked first, signed with this. */
        if (ocd_rand_bytes(r->owh_secret, sizeof r->owh_secret) != 0) { r->type = OCD_RES_OUTWH_ERR; r->err_code = OCW_ERR_INTERNAL; }
        else r->type = OCD_RES_OUTWH_CHECK;
        return r;
    }
    if (!w->have_factor_key) { r->type = OCD_RES_OUTWH_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }
    sqlite3_exec(db, "SAVEPOINT owh_create;", NULL, NULL, NULL);
    sqlite3_stmt *st = NULL;
    uint64_t id = 0;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO outgoing_webhooks(url, events, secret_sealed, created_by, created_at_ms)"
            " VALUES(?1, ?2, x'', ?3, ?4);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text (st, 1, j->owh_url, -1, SQLITE_STATIC);
        sqlite3_bind_text (st, 2, events, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
        if (sqlite3_step(st) == SQLITE_DONE) id = (uint64_t)sqlite3_last_insert_rowid(db);
    }
    sqlite3_finalize(st);
    /* Sealed bound to its webhook: moved to another row, it does not open. */
    uint8_t sealed[OCD_TOTP_SEALED_LEN];
    int ok = id && ocd_factor_seal(w->factor_key, id, j->owh_secret, sealed) == 0;
    if (ok) {
        st = NULL;
        ok = sqlite3_prepare_v2(db, "UPDATE outgoing_webhooks SET secret_sealed=?1 WHERE id=?2;", -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_blob (st, 1, sealed, (int)sizeof sealed, SQLITE_STATIC);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)id);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
    }
    for (uint16_t i = 0; ok && i < j->owh_n_channels; i++) {
        st = NULL;
        ok = sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO outgoing_webhook_channels(webhook_id, channel_id) VALUES(?1, ?2);",
                                -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)j->owh_channels[i]);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
    }
    if (!ok) {
        sqlite3_exec(db, "ROLLBACK TO owh_create; RELEASE owh_create;", NULL, NULL, NULL);
        r->type = OCD_RES_OUTWH_ERR;
        r->err_code = OCW_ERR_INTERNAL;
        return r;
    }
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "webhook.outgoing.create", j->user_id, id, j->owh_url, 1, events);
    sqlite3_exec(db, "RELEASE owh_create;", NULL, NULL, NULL);
    r->type = OCD_RES_OUTWH_SECRET;
    r->message_id = id;
    memcpy(r->owh_secret, j->owh_secret, sizeof r->owh_secret);
    return r;
}

ocd_dbres *ocd_dbw_process_owh_list(sqlite3 *db, const ocd_job *j) {
    if (!ocd_dbw_actor_manages(db, j->user_id)) return owh_refuse(j, OCW_ERR_FORBIDDEN);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    fill_owh_rows(db, r);
    return r;
}

/* Webhook `id`'s address, or NULL when there is no such webhook. Heap. */
static char *owh_url_of(sqlite3 *db, uint64_t id) {
    sqlite3_stmt *st = NULL;
    char *url = NULL;
    if (sqlite3_prepare_v2(db, "SELECT url FROM outgoing_webhooks WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        if (sqlite3_step(st) == SQLITE_ROW) url = strdup((const char *)sqlite3_column_text(st, 0));
    }
    sqlite3_finalize(st);
    return url;
}

/* Run `sql` with ?1 bound to `id`. */
static void owh_exec_id(sqlite3 *db, const char *sql, uint64_t id) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

/* ...and ?2 to `at`. */
static void owh_exec_id_at(sqlite3 *db, const char *sql, uint64_t id, uint64_t at) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)at);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

ocd_dbres *ocd_dbw_process_owh_set(sqlite3 *db, const ocd_job *j) {
    if (!ocd_dbw_actor_manages(db, j->user_id)) return owh_refuse(j, OCW_ERR_FORBIDDEN);
    char *url = owh_url_of(db, j->owh_id);
    if (!url) return owh_refuse(j, OCW_ERR_FORBIDDEN);
    /* Turned on, it starts afresh: no failing day carried over. */
    owh_exec_id(db, j->owh_enabled
        ? "UPDATE outgoing_webhooks SET enabled=1, disabled_reason='', failing_since_ms=0 WHERE id=?1;"
        : "UPDATE outgoing_webhooks SET enabled=0, disabled_reason='' WHERE id=?1;", j->owh_id);
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, j->owh_enabled ? "webhook.outgoing.enable" : "webhook.outgoing.disable",
                j->user_id, j->owh_id, url, 1, NULL);
    free(url);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    fill_owh_rows(db, r);
    return r;
}

ocd_dbres *ocd_dbw_process_owh_delete(sqlite3 *db, const ocd_job *j) {
    if (!ocd_dbw_actor_manages(db, j->user_id)) return owh_refuse(j, OCW_ERR_FORBIDDEN);
    char *url = owh_url_of(db, j->owh_id);
    if (!url) return owh_refuse(j, OCW_ERR_FORBIDDEN);
    int own = ocd_dbw_owh_txn_begin(db);
    owh_exec_id(db, "DELETE FROM webhook_deliveries WHERE webhook_id=?1;", j->owh_id);
    owh_exec_id(db, "DELETE FROM outgoing_webhook_channels WHERE webhook_id=?1;", j->owh_id);
    owh_exec_id(db, "DELETE FROM outgoing_webhooks WHERE id=?1;", j->owh_id);
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "webhook.outgoing.delete", j->user_id, j->owh_id, url, 1, NULL);
    ocd_dbw_owh_txn_end(db, own);
    free(url);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    fill_owh_rows(db, r);
    return r;
}

/* The deliveries due, for the worker, each held a while so the next take does
 * not hand it out again; one never answered is taken again once its hold
 * ends, after a restart too. */
ocd_dbres *ocd_dbw_process_owh_take(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_OUTWH_DUE;
    uint64_t now = dbw_now_ms();
    unsigned limit = j->owh_limit && j->owh_limit < OCD_OUTWH_TAKE_MAX ? j->owh_limit : OCD_OUTWH_TAKE_MAX;
    int own = ocd_dbw_owh_txn_begin(db);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT d.id, d.webhook_id, d.attempts, w.url, d.event_id, d.payload, w.secret_sealed, d.last_reason"
            "  FROM webhook_deliveries d JOIN outgoing_webhooks w ON w.id = d.webhook_id"
            " WHERE w.enabled = 1 AND d.next_at_ms <= ?1 ORDER BY d.next_at_ms, d.id LIMIT ?2;",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)now);
        sqlite3_bind_int  (st, 2, (int)limit);
        while (sqlite3_step(st) == SQLITE_ROW) {
            ocd_outwh_due *g = realloc(r->owh_due, (r->n_owh_due + 1) * sizeof *g);
            if (!g) break;
            r->owh_due = g;
            ocd_outwh_due *d = &r->owh_due[r->n_owh_due++];
            memset(d, 0, sizeof *d);
            d->id = (uint64_t)sqlite3_column_int64(st, 0);
            d->webhook_id = (uint64_t)sqlite3_column_int64(st, 1);
            d->attempts = (uint32_t)sqlite3_column_int(st, 2);
            d->url = strdup((const char *)sqlite3_column_text(st, 3));
            d->event_id = strdup((const char *)sqlite3_column_text(st, 4));
            d->payload = strdup((const char *)sqlite3_column_text(st, 5));
            int sl = sqlite3_column_bytes(st, 6);
            if (sl > 0 && (size_t)sl <= sizeof d->sealed) {
                memcpy(d->sealed, sqlite3_column_blob(st, 6), (size_t)sl);
                d->sealed_len = (size_t)sl;
            }
            snprintf(d->last_reason, sizeof d->last_reason, "%s", (const char *)sqlite3_column_text(st, 7));
        }
    }
    sqlite3_finalize(st);
    /* Then apps' events, delivered over HTTP or to the runtime, within what is left. */
    st = NULL;
    if (r->n_owh_due < limit && sqlite3_prepare_v2(db,
            "SELECT d.id, d.install_id, d.attempts, i.events_url, d.event_id, d.payload, i.signing_secret, d.last_reason,"
            "       i.type = 'in-workspace'"
            "  FROM app_deliveries d JOIN app_installs i ON i.id = d.install_id"
            " WHERE i.uninstalled_at_ms = 0 AND i.quarantined_at_ms = 0"
            "   AND ((i.type = 'external' AND i.delivery = 'http' AND i.events_url <> '') OR (i.type = 'in-workspace' AND i.runtime_enabled = 1))"
            "   AND d.next_at_ms <= ?1 ORDER BY d.next_at_ms, d.id LIMIT ?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)now);
        sqlite3_bind_int  (st, 2, (int)(limit - r->n_owh_due));
        while (sqlite3_step(st) == SQLITE_ROW) {
            ocd_outwh_due *g = realloc(r->owh_due, (r->n_owh_due + 1) * sizeof *g);
            if (!g) break;
            r->owh_due = g;
            ocd_outwh_due *d = &r->owh_due[r->n_owh_due++];
            memset(d, 0, sizeof *d);
            d->app = 1;
            d->id = (uint64_t)sqlite3_column_int64(st, 0);
            d->webhook_id = (uint64_t)sqlite3_column_int64(st, 1);
            d->attempts = (uint32_t)sqlite3_column_int(st, 2);
            d->url = strdup((const char *)sqlite3_column_text(st, 3));
            d->event_id = strdup((const char *)sqlite3_column_text(st, 4));
            d->payload = strdup((const char *)sqlite3_column_text(st, 5));
            const uint8_t *sec = sqlite3_column_blob(st, 6);
            if (sec && sqlite3_column_bytes(st, 6) == 32)
                for (int k = 0; k < 32; k++) snprintf(d->app_secret + 2 * k, 3, "%02x", sec[k]);
            snprintf(d->last_reason, sizeof d->last_reason, "%s", (const char *)sqlite3_column_text(st, 7));
            d->inws = (uint8_t)sqlite3_column_int(st, 8);
        }
    }
    sqlite3_finalize(st);
    for (size_t i = 0; i < r->n_owh_due; i++) {
        st = NULL;
        if (sqlite3_prepare_v2(db, r->owh_due[i].app ? "UPDATE app_deliveries SET next_at_ms=?2 WHERE id=?1;"
                                                     : "UPDATE webhook_deliveries SET next_at_ms=?2 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)r->owh_due[i].id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)(now + OCD_OUTWH_LEASE_MS));
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
    }
    ocd_dbw_owh_txn_end(db, own);
    return r;
}

/* The retry schedule, Slack's, for apps and outgoing webhooks alike: the
 * wait after the n-th failed attempt, the last repeated. */
static const uint32_t RETRY_AFTER_MS[] = { 1000u, 60u * 1000u, 5u * 60u * 1000u, 60u * 60u * 1000u };

uint64_t ocd_dbw_owh_retry_at(uint64_t first_at, uint32_t failed, uint64_t now) {
    if (!failed) failed = 1;
    size_t n = sizeof RETRY_AFTER_MS / sizeof RETRY_AFTER_MS[0];
    uint64_t at = now + RETRY_AFTER_MS[failed <= n ? failed - 1 : n - 1];
    return at - first_at > OCD_OUTWH_RETRY_FOR_MS ? 0 : at;
}

/* A failed delivery in `table` (attempts `attempts` before this one, first
 * tried at `first_at`, 0 when this was the first): its next try written, or
 * the delivery dropped when the endpoint said not to retry or the schedule
 * has run out. */
static void delivery_failed(sqlite3 *db, const char *table, const ocd_job *j, uint32_t attempts, uint64_t first_at, uint64_t now) {
    const char *why = j->owh_reason ? j->owh_reason : "";
    if (!first_at) first_at = now;
    uint64_t at = strcmp(why, OCD_OUTWH_NO_RETRY) ? ocd_dbw_owh_retry_at(first_at, attempts + 1, now) : 0;
    char sql[160];
    if (!at) {
        snprintf(sql, sizeof sql, "DELETE FROM %s WHERE id=?1;", table);
        owh_exec_id(db, sql, j->owh_delivery);
        return;
    }
    snprintf(sql, sizeof sql, "UPDATE %s SET attempts=?2, next_at_ms=?3, last_reason=?4, first_at_ms=?5 WHERE id=?1;", table);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->owh_delivery);
        sqlite3_bind_int  (st, 2, (int)(attempts + 1));
        sqlite3_bind_int64(st, 3, (sqlite3_int64)at);
        sqlite3_bind_text (st, 4, why, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)first_at);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

/* A delivery's outcome. Success ends it and the webhook's failing; a failure
 * is tried again on the schedule above (delivery_failed). A webhook failing
 * for a day is turned off, every owner and admin is told, and the change is
 * audited. */
/* Socket Mode's take: an install's waiting events, for its connections. */
ocd_dbres *ocd_dbw_process_app_sock_take(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_APP_SOCK_DUE;
    r->app_install_id = j->app_install_id;
    uint64_t now = dbw_now_ms();
    uint16_t limit = j->owh_limit ? j->owh_limit : 1;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT d.id, d.attempts, d.event_id, d.payload, d.last_reason"
            "  FROM app_deliveries d JOIN app_installs i ON i.id = d.install_id"
            " WHERE d.install_id = ?1 AND i.uninstalled_at_ms = 0 AND i.quarantined_at_ms = 0 AND i.delivery = 'socket' AND i.type = 'external'"
            "   AND (?3 OR d.next_at_ms <= ?2) ORDER BY d.id LIMIT ?4;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)now);
        sqlite3_bind_int  (st, 3, j->app_on ? 1 : 0);
        sqlite3_bind_int  (st, 4, limit);
        while (sqlite3_step(st) == SQLITE_ROW) {
            ocd_outwh_due *g = realloc(r->owh_due, (r->n_owh_due + 1) * sizeof *g);
            if (!g) break;
            r->owh_due = g;
            ocd_outwh_due *d = &r->owh_due[r->n_owh_due++];
            memset(d, 0, sizeof *d);
            d->app = 1;
            d->id = (uint64_t)sqlite3_column_int64(st, 0);
            d->webhook_id = j->app_install_id;
            d->attempts = (uint32_t)sqlite3_column_int(st, 1);
            d->event_id = strdup((const char *)sqlite3_column_text(st, 2));
            d->payload = strdup((const char *)sqlite3_column_text(st, 3));
            snprintf(d->last_reason, sizeof d->last_reason, "%s", (const char *)sqlite3_column_text(st, 4));
        }
    }
    sqlite3_finalize(st);
    for (size_t i = 0; i < r->n_owh_due; i++)
        owh_exec_id_at(db, "UPDATE app_deliveries SET next_at_ms=?2 WHERE id=?1;", r->owh_due[i].id, now + OCD_OUTWH_LEASE_MS);
    return r;
}

/* An app's event's outcome: done, or tried again as a webhook's is; an app
 * is never turned off for failing. */
static void app_delivery_done(sqlite3 *db, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    int attempts = -1;
    uint64_t first_at = 0;
    if (sqlite3_prepare_v2(db, "SELECT attempts, first_at_ms FROM app_deliveries WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->owh_delivery);
        if (sqlite3_step(st) == SQLITE_ROW) {
            attempts = sqlite3_column_int(st, 0);
            first_at = (uint64_t)sqlite3_column_int64(st, 1);
        }
    }
    sqlite3_finalize(st);
    if (attempts < 0) return;                  /* its install went meanwhile */
    if (j->owh_ok) owh_exec_id(db, "DELETE FROM app_deliveries WHERE id=?1;", j->owh_delivery);
    else delivery_failed(db, "app_deliveries", j, (uint32_t)attempts, first_at, dbw_now_ms());
}

ocd_dbres *ocd_dbw_process_owh_done(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_OUTWH_DONE;
    if (j->owh_app) { app_delivery_done(db, j); return r; }
    uint64_t now = dbw_now_ms();
    uint64_t hook = 0, failing = 0, first_at = 0;
    uint32_t attempts = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT d.webhook_id, d.attempts, w.failing_since_ms, d.first_at_ms FROM webhook_deliveries d"
            "  JOIN outgoing_webhooks w ON w.id = d.webhook_id WHERE d.id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->owh_delivery);
        if (sqlite3_step(st) == SQLITE_ROW) {
            hook = (uint64_t)sqlite3_column_int64(st, 0);
            attempts = (uint32_t)sqlite3_column_int(st, 1);
            failing = (uint64_t)sqlite3_column_int64(st, 2);
            first_at = (uint64_t)sqlite3_column_int64(st, 3);
        }
    }
    sqlite3_finalize(st);
    r->message_id = hook;
    if (!hook) return r;                       /* its webhook went meanwhile */
    int own = ocd_dbw_owh_txn_begin(db);
    if (j->owh_ok) {
        owh_exec_id(db, "DELETE FROM webhook_deliveries WHERE id=?1;", j->owh_delivery);
        owh_exec_id(db, "UPDATE outgoing_webhooks SET failing_since_ms=0 WHERE id=?1;", hook);
        ocd_dbw_owh_txn_end(db, own);
        return r;
    }
    delivery_failed(db, "webhook_deliveries", j, attempts, first_at, now);
    if (!failing) {
        st = NULL;
        if (sqlite3_prepare_v2(db, "UPDATE outgoing_webhooks SET failing_since_ms=?2 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)hook);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)now);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
    } else if (now - failing >= OCD_OUTWH_DISABLE_MS) {
        char *url = owh_url_of(db, hook);
        owh_exec_id(db, "UPDATE outgoing_webhooks SET enabled=0,"
                        " disabled_reason='its address failed every delivery for a day' WHERE id=?1;", hook);
        ocd_dbw_audit_log(db, OCD_AUDIT_ADMIN, "webhook.outgoing.disable", 0, NULL, hook, url, 1,
                  "failed every delivery for a day");
        size_t n = 0;
        uint64_t *who = ocd_dbw_ids_of(db, "SELECT id FROM users WHERE role IN ('owner','admin') AND disabled=0"
                                   " AND kind='human' AND is_system=0 AND ?1=?1;", 0, &n);
        for (size_t i = 0; i < n; i++)
            ocd_dbw_notice_person(db, who[i], "The outgoing webhook to %s was turned off: every delivery to it failed "
                          "for a day. Turn it on again in Admin, Webhooks, once its address answers.",
                          url ? url : "its address");
        free(who);
        free(url);
        r->owh_disabled = 1;
    }
    ocd_dbw_owh_txn_end(db, own);
    return r;
}

/* ---- webhook lifecycle --------------------------------------------
 *
 * `webhooks.disabled` has existed since migration 0016 and nothing could set it.
 * Reveal is absent because it is IMPOSSIBLE: only the token's SHA-256 is stored, so
 * a lost token can be replaced but never shown again.
 */
ocd_dbres *ocd_dbw_process_set_webhook_state(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    /* Authorised by the webhook's CHANNEL, not by a tenant role: a webhook belongs
     * to a channel, and its members are who can post there anyway. */
    sqlite3_stmt *st = NULL;
    uint64_t cid = 0;
    sqlite3_prepare_v2(db, "SELECT channel_id FROM webhooks WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    if (sqlite3_step(st) == SQLITE_ROW) cid = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    if (!cid) { r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_UNKNOWN_WEBHOOK; return r; }
    if (!ocd_dbw_is_member(db, cid, j->user_id)) {
        r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    sqlite3_prepare_v2(db, "UPDATE webhooks SET disabled=? WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int(st, 1, j->hook_disabled ? 1 : 0);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->message_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, j->hook_disabled ? "webhook.disable" : "webhook.enable",
                j->user_id, j->message_id, NULL, 1, NULL);
    /* Reply with the channel's list so the client's view cannot drift from the
     * truth — the same shape LIST_WEBHOOKS answers with. */
    ocd_job lj = *j; lj.channel_id = cid;
    free(r);
    return ocd_dbw_process_list_webhooks(db, &lj);
}

ocd_dbres *ocd_dbw_process_rotate_webhook(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    sqlite3_stmt *st = NULL;
    uint64_t cid = 0;
    sqlite3_prepare_v2(db, "SELECT channel_id FROM webhooks WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    if (sqlite3_step(st) == SQLITE_ROW) cid = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    if (!cid) { r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_UNKNOWN_WEBHOOK; return r; }
    if (!ocd_dbw_is_member(db, cid, j->user_id)) {
        r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    uint8_t token[OCW_SESSION_TOKEN_LEN], hash[OCD_SHA256_LEN];
    if (ocd_rand_bytes(token, sizeof token) != 0 || ocd_sha256(token, sizeof token, hash) != 0) {
        r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
    }
    sqlite3_prepare_v2(db, "UPDATE webhooks SET token_hash=? WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_blob (st, 1, hash, sizeof hash, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->message_id);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { r->type = OCD_RES_WEBHOOK_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "webhook.rotate", j->user_id, j->message_id, NULL, 1, NULL);
    /* The same shown-once frame CREATE uses: it is the same situation, and the old
     * token stops working the instant this commits. */
    r->type = OCD_RES_WEBHOOK_CREATED;
    r->message_id = j->message_id;
    r->channel_id = cid;
    memcpy(r->session_token, token, sizeof token);
    return r;
}
