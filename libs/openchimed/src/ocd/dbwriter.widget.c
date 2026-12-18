/* The database writer (dbwriter.h): the web widget's visitors (WEB-WIDGET.md).
 * A visitor is a users row of kind 'visitor' (REQ-375) with a session; its
 * chat is a thread in the widget channel, rooted by its first message, or a
 * private channel made for it (OPENCHIME_WIDGET_LANDING), and it reaches
 * nothing else: it is a member of no channel, its own included, and its posts
 * are held to its own chat here, not by membership. */

#include "ocd/dbwriter.priv.h"
#include "ocd/widget.h"

#include <ctype.h>

/* The widget channel: the public, unarchived channel OPENCHIME_WIDGET_CHANNEL
 * names; 0 when it names none. */
static uint64_t widget_channel(sqlite3 *db) {
    const char *name = ocd_config_get()->widget.channel;
    if (!name || !*name) return 0;
    sqlite3_stmt *st = NULL;
    uint64_t id = 0;
    if (sqlite3_prepare_v2(db, "SELECT id FROM channels WHERE kind='channel' AND is_public=1 AND name=?1 "
                               "AND archived_at_ms IS NULL;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, name[0] == '#' ? name + 1 : name, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) id = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return id;
}

/* The people `sql` finds for ?1 (a group's or a channel's id, or a name),
 * added to *ids, each once. */
static void people_add(sqlite3 *db, const char *sql, uint64_t id, const char *name, uint64_t **ids, size_t *n) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        if (name) sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT); else sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        while (sqlite3_step(st) == SQLITE_ROW) {
            uint64_t u = (uint64_t)sqlite3_column_int64(st, 0);
            size_t i = 0;
            while (i < *n && (*ids)[i] != u) i++;
            uint64_t *more = i < *n ? NULL : realloc(*ids, (*n + 1) * sizeof **ids);
            if (more) { *ids = more; more[(*n)++] = u; }
        }
    }
    sqlite3_finalize(st);
}

/* Who OPENCHIME_WIDGET_ANSWERERS names, each a group's handle or a person's
 * name: their ids (heap), and in `mentions` how a chat's opening names them.
 * One that is neither names nobody. */
static size_t answerers(sqlite3 *db, uint64_t **ids, char *mentions, size_t cap) {
    size_t n = 0, ml = 0;
    *ids = NULL;
    if (cap) mentions[0] = '\0';
    const char *p = ocd_config_get()->widget.answerers;
    while (p && *p) {
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        char one[128];
        while (len && (isspace((unsigned char)*p) || *p == '@')) { p++; len--; }
        while (len && isspace((unsigned char)p[len - 1])) len--;
        snprintf(one, sizeof one, "%.*s", (int)(len < sizeof one ? len : sizeof one - 1), p);
        size_t before = n;
        uint64_t g = one[0] ? ocd_dbw_group_by_handle(db, one) : 0;
        if (g) people_add(db, "SELECT m.user_id FROM user_group_members m JOIN users u ON u.id=m.user_id "
                              "WHERE m.group_id=?1 AND u.disabled=0;", g, NULL, ids, &n);
        else if (one[0]) people_add(db, "SELECT id FROM users WHERE lower(display_name)=lower(?1) AND kind='human' "
                                        "AND disabled=0 AND is_system=0 ORDER BY id LIMIT 1;", 0, one, ids, &n);
        char named[160] = "";
        if (g) snprintf(named, sizeof named, " @%s", one);
        else if (n > before) snprintf(named, sizeof named, " <@U%llu>", (unsigned long long)(*ids)[n - 1]);
        if (ml + strlen(named) < cap) ml += (size_t)snprintf(mentions + ml, cap - ml, "%s", named);
        p = e ? e + 1 : NULL;
    }
    return n;
}

/* A visitor's chat, as its session holds it: 0 when it has none of its own. A
 * chat whose own channel was archived is over, and the next message begins
 * another. */
typedef struct { uint64_t channel, root; int emailed; char origin[256]; } wg_chat;
static int chat_of(sqlite3 *db, uint64_t visitor, wg_chat *c) {
    sqlite3_stmt *st = NULL;
    int found = 0;
    memset(c, 0, sizeof *c);
    if (sqlite3_prepare_v2(db, "SELECT channel_id, thread_root, email IS NOT NULL, origin FROM widget_sessions WHERE user_id=?1;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)visitor);
        if (sqlite3_step(st) == SQLITE_ROW) {
            found = 1;
            c->channel = (uint64_t)sqlite3_column_int64(st, 0);
            c->root = (uint64_t)sqlite3_column_int64(st, 1);
            c->emailed = sqlite3_column_int(st, 2);
            snprintf(c->origin, sizeof c->origin, "%s", (const char *)sqlite3_column_text(st, 3));
        }
    }
    sqlite3_finalize(st);
    if (c->channel && ocd_dbw_channel_is_archived(db, c->channel)) c->channel = c->root = 0;
    return found;
}

/* What the widget tells a visitor: where its chat is, whether it can have one,
 * and who would answer it, whose presence says if anybody is there. */
static void session_tell(sqlite3 *db, ocd_dbres *r) {
    wg_chat c;
    (void)chat_of(db, r->author_id, &c);
    r->message_id = c.root;
    r->wg_emailed = (uint8_t)c.emailed;
    r->wg_private = c.channel != 0;
    r->channel_id = c.channel ? c.channel : widget_channel(db);
    r->n_members = answerers(db, &r->members, NULL, 0);
    if (!c.root && ocd_widget_landing(ocd_config_get()->widget.landing, NULL) == 1) {
        r->wg_ready = r->n_members != 0;
        return;
    }
    r->wg_ready = r->channel_id != 0;
    if (!r->n_members)
        people_add(db, "SELECT m.user_id FROM channel_members m JOIN users u ON u.id=m.user_id "
                       "WHERE m.channel_id=?1 AND u.disabled=0 AND u.is_system=0;", r->channel_id, NULL, &r->members, &r->n_members);
}

/* The name and address a visitor gave itself, once: shown marked until the
 * operator's webhook vouches for it, which is asked when there is one. */
static void given(sqlite3 *db, ocd_dbres *r, const ocd_job *j) {
    if (!j->wg_name && !j->wg_email) return;
    sqlite3_stmt *st = NULL;
    int known = -1;
    char origin[256] = "";
    if (sqlite3_prepare_v2(db, "SELECT known, origin FROM widget_sessions WHERE user_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)r->author_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            known = sqlite3_column_int(st, 0);
            snprintf(origin, sizeof origin, "%s", (const char *)sqlite3_column_text(st, 1));
        }
    }
    sqlite3_finalize(st);
    if (known != OCD_WIDGET_ANON) return;
    char shown[OCD_WIDGET_GIVEN_MAX + sizeof OCD_WIDGET_UNVERIFIED_MARK];
    if (j->wg_name) snprintf(shown, sizeof shown, "%s" OCD_WIDGET_UNVERIFIED_MARK, j->wg_name);
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) return;
    int ok = 1;
    if (j->wg_name) {
        ok = sqlite3_prepare_v2(db, "UPDATE users SET display_name=?2 WHERE id=?1 AND kind='visitor';", -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)r->author_id);
            sqlite3_bind_text(st, 2, shown, -1, SQLITE_STATIC);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
    }
    if (ok) {
        ok = sqlite3_prepare_v2(db, "UPDATE widget_sessions SET known=?2, name=?3, email=COALESCE(?4, email) WHERE user_id=?1;",
                                -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)r->author_id);
            sqlite3_bind_int(st, 2, j->wg_name ? OCD_WIDGET_UNVERIFIED : OCD_WIDGET_ANON);
            if (j->wg_name) sqlite3_bind_text(st, 3, j->wg_name, -1, SQLITE_STATIC); else sqlite3_bind_null(st, 3);
            if (j->wg_email) sqlite3_bind_text(st, 4, j->wg_email, -1, SQLITE_STATIC); else sqlite3_bind_null(st, 4);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
    }
    if (!ok || sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) { sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL); return; }
    /* Only a name is vouched for: an address alone is one left to be answered at (§3a). */
    if (j->wg_name && ocd_config_get()->widget.verify_url) {
        char body[1024];
        if (ocd_widget_vouch_body(body, sizeof body, r->author_id, j->wg_name, j->wg_email, origin) > 0) r->wg_vouch = strdup(body);
    }
}

/* A visitor the site's token says who it is: the one that token's subject
 * always is, made the first time, and given a token of its own each time. */
static ocd_dbres *signed_session(sqlite3 *db, const ocd_job *j, ocd_dbres *r) {
    const ocd_config *cfg = ocd_config_get();
    uint64_t now = dbw_now_ms();
    ocd_idt_claims c;
    if (!cfg->widget.jwks_doc ||
        ocd_widget_identify(j->wg_id_token, strlen(j->wg_id_token), cfg->widget.jwks_doc, cfg->widget.jwt_issuer,
                            cfg->widget.jwt_audience, now / 1000, &c) != OCD_IDT_OK) {
        r->err_code = OCW_ERR_AUTH_INVALID_TOKEN;
        return r;
    }
    char subject[OCD_WIDGET_SUBJECT_LEN + 1], shown[OCD_IDT_FIELD];
    ocd_widget_subject(cfg->widget.jwt_issuer, c.sub, subject);
    snprintf(shown, sizeof shown, "%s", c.name[0] ? c.name : c.email[0] ? c.email : "Visitor");
    const char *email = c.email[0] && ocd_widget_email_ok(c.email) ? c.email : NULL;
    sqlite3_stmt *st = NULL;
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) return r;
    uint64_t uid = 0;
    int gone = 0, ok = 1;
    if (sqlite3_prepare_v2(db, "SELECT id, disabled FROM users WHERE subject=?1 AND kind='visitor';", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, subject, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) { uid = (uint64_t)sqlite3_column_int64(st, 0); gone = sqlite3_column_int(st, 1) != 0; }
    }
    sqlite3_finalize(st); st = NULL;
    if (gone) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        r->err_code = OCW_ERR_FORBIDDEN;
        return r;
    }
    if (uid) ok = sqlite3_prepare_v2(db, "UPDATE users SET display_name=?2 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK;
    else ok = sqlite3_prepare_v2(db, "INSERT INTO users(subject, display_name, created_at_ms, kind) VALUES(?1, ?2, ?3, 'visitor');",
                                 -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        if (uid) sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        else { sqlite3_bind_text(st, 1, subject, -1, SQLITE_STATIC); sqlite3_bind_int64(st, 3, (sqlite3_int64)now); }
        sqlite3_bind_text(st, 2, shown, -1, SQLITE_STATIC);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st); st = NULL;
    if (ok && !uid) uid = (uint64_t)sqlite3_last_insert_rowid(db);
    /* Its session: the one it had, with this token now, or its first. */
    if (ok) {
        ok = sqlite3_prepare_v2(db, "INSERT INTO widget_sessions(user_id, token_hash, origin, created_at_ms, seen_at_ms, email, known) "
                                    "VALUES(?1, ?2, ?3, ?4, ?4, ?5, 3) ON CONFLICT(user_id) DO UPDATE SET token_hash=excluded.token_hash, "
                                    "seen_at_ms=excluded.seen_at_ms, email=COALESCE(excluded.email, email), known=3;", -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
            sqlite3_bind_blob(st, 2, j->wg_token, (int)sizeof j->wg_token, SQLITE_STATIC);
            sqlite3_bind_text(st, 3, j->wg_origin ? j->wg_origin : "", -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)now);
            if (email) sqlite3_bind_text(st, 5, email, -1, SQLITE_STATIC); else sqlite3_bind_null(st, 5);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
    }
    if (!ok || sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        return r;
    }
    r->author_id = uid;
    r->wg_signed = 1;
    session_tell(db, r);
    return r;
}

ocd_dbres *ocd_dbw_process_widget_vouched(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_OK;
    if (!j->owh_ok) return r;
    sqlite3_int64 u[1] = { (sqlite3_int64)j->user_id };
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) return r;
    ocd_dbw_call_exec(db, "UPDATE users SET display_name=(SELECT name FROM widget_sessions WHERE user_id=?1) "
                          "WHERE id=?1 AND kind='visitor' AND EXISTS (SELECT 1 FROM widget_sessions WHERE user_id=?1 AND known=1 AND name IS NOT NULL);", 1, u, 0, NULL);
    ocd_dbw_call_exec(db, "UPDATE widget_sessions SET known=2 WHERE user_id=?1 AND known=1;", 1, u, 0, NULL);
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    return r;
}

ocd_dbres *ocd_dbw_process_widget_session(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_WIDGET_SESSION;
    if (j->wg_id_token) return signed_session(db, j, r);
    uint64_t now = dbw_now_ms();
    sqlite3_stmt *st = NULL;
    if (!j->wg_create) {
        /* Resumed by its token: the visitor, and its chat. */
        if (sqlite3_prepare_v2(db, "SELECT s.user_id FROM widget_sessions s JOIN users u ON u.id=s.user_id "
                                   "WHERE s.token_hash=?1 AND u.kind='visitor' AND u.disabled=0;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_blob(st, 1, j->wg_token, (int)sizeof j->wg_token, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) r->author_id = (uint64_t)sqlite3_column_int64(st, 0);
        }
        sqlite3_finalize(st);
        if (r->author_id) {
            sqlite3_int64 v[2] = { (sqlite3_int64)r->author_id, (sqlite3_int64)now };
            ocd_dbw_call_exec(db, "UPDATE widget_sessions SET seen_at_ms=?2 WHERE user_id=?1;", 2, v, 0, NULL);
            given(db, r, j);
            session_tell(db, r);
        }
        return r;
    }
    /* Made: a visitor of its own, under a subject nobody else has. */
    uint8_t rnd[16];
    char subject[48];
    if (ocd_rand_bytes(rnd, sizeof rnd) != 0) return r;
    int n = snprintf(subject, sizeof subject, "visitor:");
    for (size_t i = 0; i < sizeof rnd; i++) n += snprintf(subject + n, sizeof subject - (size_t)n, "%02x", rnd[i]);
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) return r;
    int ok = sqlite3_prepare_v2(db, "INSERT INTO users(subject, display_name, created_at_ms, kind) "
                                    "VALUES(?1, 'Visitor', ?2, 'visitor');", -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_text(st, 1, subject, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)now);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st); st = NULL;
    uint64_t uid = ok ? (uint64_t)sqlite3_last_insert_rowid(db) : 0;
    if (ok) {
        ok = sqlite3_prepare_v2(db, "INSERT INTO widget_sessions(user_id, token_hash, origin, created_at_ms, seen_at_ms) "
                                    "VALUES(?1, ?2, ?3, ?4, ?4);", -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
            sqlite3_bind_blob(st, 2, j->wg_token, (int)sizeof j->wg_token, SQLITE_STATIC);
            sqlite3_bind_text(st, 3, j->wg_origin ? j->wg_origin : "", -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)now);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
    }
    if (!ok || sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        return r;
    }
    r->author_id = uid;
    given(db, r, j);
    session_tell(db, r);
    return r;
}

/* The private channel a chat is given, named by the pattern and the visitor,
 * with who answers in it: theirs to manage, so theirs to archive when the chat
 * is done. Made by the workspace's own sender. 0 when it cannot be. */
static uint64_t chat_channel(sqlite3 *db, uint64_t visitor, const char *origin, const char *pattern, const uint64_t *who, size_t n) {
    char subject[64] = "", base[OCD_WIDGET_NAME_MAX + 1], name[OCD_WIDGET_NAME_MAX + 16], topic[320];
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT substr(subject, 9, 8) FROM users WHERE id=?1 AND kind='visitor';", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)visitor);
        if (sqlite3_step(st) == SQLITE_ROW) snprintf(subject, sizeof subject, "%s", (const char *)sqlite3_column_text(st, 0));
    }
    sqlite3_finalize(st);
    uint64_t sys = ocd_dbw_workspace_sender(db), cid = 0, now = dbw_now_ms();
    if (!subject[0] || !sys || ocd_widget_channel_name(pattern, subject, now, base, sizeof base) != 0) return 0;
    ocd_job *cj = ocd_job_new(OCD_JOB_CREATE_CHANNEL, 0);
    if (!cj) return 0;
    snprintf(topic, sizeof topic, "Chat with a visitor from %s", origin);
    cj->user_id = sys;
    cj->ch_topic = strdup(topic);
    /* A visitor who comes back the same day has another of the same name. */
    for (int k = 1; k < 100 && !cid; k++) {
        if (k == 1) snprintf(name, sizeof name, "%s", base); else snprintf(name, sizeof name, "%s-%d", base, k);
        free(cj->ch_name);
        cj->ch_name = strdup(name);
        ocd_dbres *c = ocd_dbw_process_create_channel(db, cj);
        if (c && c->type == OCD_RES_CHANNEL_INFO) cid = c->channel_id;
        else if (!c || c->err_code != OCW_ERR_CHANNEL_EXISTS) k = 100;
        ocd_dbres_free(c);
    }
    ocd_job_free(cj);
    for (size_t i = 0; cid && i < n; i++) {
        ocd_dbw_add_membership(db, cid, who[i]);
        sqlite3_int64 v[4] = { (sqlite3_int64)cid, (sqlite3_int64)who[i], (sqlite3_int64)sys, (sqlite3_int64)now };
        ocd_dbw_call_exec(db, "INSERT OR IGNORE INTO channel_managers(channel_id, user_id, granted_by, granted_at_ms) "
                              "VALUES(?1, ?2, ?3, ?4);", 4, v, 0, NULL);
    }
    return cid;
}

/* A channel as it now is, to everyone in it. */
static void channel_tell(sqlite3 *db, uint64_t cid) {
    ocd_dbres *i = calloc(1, sizeof *i);
    if (!i) return;
    i->type = OCD_RES_CHANNEL_INFO;
    ocd_dbw_load_channel_info(db, cid, ocd_dbw_workspace_sender(db), i);
    i->ch_fanout = 1;
    ocd_dbw_load_members(db, cid, i);
    ocd_dbw_also(i);
}

ocd_dbres *ocd_dbw_process_widget_open(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_WIDGET_OPENED;
    r->author_id = j->user_id;
    wg_chat c;
    if (!ocd_dbw_user_is_visitor(db, j->user_id) || !chat_of(db, j->user_id, &c)) return r;
    r->wg_private = c.channel != 0;
    r->channel_id = c.channel ? c.channel : widget_channel(db);
    r->message_id = c.root;
    if (c.root) return r;                     /* open already */
    uint64_t *who = NULL;
    char names[800], opening[1200];
    size_t n = answerers(db, &who, names, sizeof names);
    const char *pattern = NULL;
    if (!c.channel && ocd_widget_landing(ocd_config_get()->widget.landing, &pattern) == 1) {
        r->channel_id = 0;
        if (n && sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) == SQLITE_OK) {
            uint64_t cid = chat_channel(db, j->user_id, c.origin, pattern, who, n);
            sqlite3_int64 v[2] = { (sqlite3_int64)j->user_id, (sqlite3_int64)cid };
            /* A chat before this one, its channel archived, is over. */
            ocd_dbw_call_exec(db, "UPDATE widget_sessions SET channel_id=?2, thread_root=0 WHERE user_id=?1;", 2, v, 0, NULL);
            if (cid && sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) == SQLITE_OK) {
                r->channel_id = cid;
                r->wg_private = 1;
                channel_tell(db, cid);
            } else {
                sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
            }
        }
    }
    free(who);
    int len = snprintf(opening, sizeof opening, "Chat with a visitor (from %s)%s", c.origin, names);
    r->body = (uint8_t *)strdup(opening);
    r->body_len = r->body ? (size_t)len : 0;
    return r;
}

ocd_dbres *ocd_dbw_process_widget_email(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_OK;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE widget_sessions SET email=?2 WHERE user_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_text(st, 2, (const char *)j->body, (int)j->body_len, SQLITE_STATIC);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    return r;
}

int ocd_dbw_widget_access(sqlite3 *db, const ocd_job *j, uint64_t root) {
    if (!ocd_dbw_user_is_visitor(db, j->user_id) || j->widget != j->user_id) return CH_DENIED;
    sqlite3_stmt *st = NULL;
    int have = 0;
    uint64_t thread = 0, own = 0;
    if (sqlite3_prepare_v2(db, "SELECT thread_root, channel_id FROM widget_sessions WHERE user_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            have = 1;
            thread = (uint64_t)sqlite3_column_int64(st, 0);
            own = (uint64_t)sqlite3_column_int64(st, 1);
        }
    }
    sqlite3_finalize(st);
    if (!have) return CH_DENIED;
    if (own) {                                /* its own channel, and never a thread in it: those are the team's */
        if (own != j->channel_id || root) return CH_DENIED;
        return ocd_dbw_channel_is_archived(db, own) ? CH_ARCHIVED : CH_OK;
    }
    uint64_t ch = widget_channel(db);
    if (!ch || ch != j->channel_id) return ocd_dbw_channel_is_archived(db, j->channel_id) ? CH_ARCHIVED : CH_DENIED;
    return (root == 0 ? thread == 0 : root == thread) ? CH_OK : CH_DENIED;
}

void ocd_dbw_widget_rooted(sqlite3 *db, uint64_t visitor, uint64_t channel, uint64_t root, uint64_t ts) {
    sqlite3_int64 v[2] = { (sqlite3_int64)visitor, (sqlite3_int64)root };
    ocd_dbw_call_exec(db, "UPDATE widget_sessions SET thread_root=?2 WHERE user_id=?1 AND thread_root=0;", 2, v, 0, NULL);
    wg_chat c;
    if (!chat_of(db, visitor, &c) || c.channel) return;
    /* Who answers follows the thread, so each reply reaches them. */
    uint64_t *who = NULL;
    size_t n = answerers(db, &who, NULL, 0);
    for (size_t i = 0; i < n; i++) {
        sqlite3_int64 w[4] = { (sqlite3_int64)who[i], (sqlite3_int64)root, (sqlite3_int64)channel, (sqlite3_int64)ts };
        ocd_dbw_call_exec(db, "INSERT OR REPLACE INTO thread_follows(user_id, root_id, channel_id, state, updated_ms) "
                              "VALUES(?1, ?2, ?3, 1, ?4);", 4, w, 0, NULL);
    }
    free(who);
}

/* One chat ended, and its visitor removed: the session and the address in it,
 * and the visitor's row, kept only for what it wrote. */
static void chat_end(sqlite3 *db, uint64_t visitor, uint64_t channel, uint64_t root, uint64_t now, uint32_t days, int kept) {
    sqlite3_int64 c1[2] = { (sqlite3_int64)channel, (sqlite3_int64)now }, u[1] = { (sqlite3_int64)visitor };
    char detail[60], said[120];
    snprintf(detail, sizeof detail, "idle for %u days", days);
    if (channel) {
        if (!ocd_dbw_channel_is_archived(db, channel)) {
            ocd_dbw_call_exec(db, "UPDATE channels SET archived_at_ms=?2 WHERE id=?1;", 2, c1, 0, NULL);
            channel_tell(db, channel);
        }
    } else if (root) {
        /* The thread says so to whoever opens it next. It notifies nobody. */
        snprintf(said, sizeof said, "This chat ended: nothing was said in it for %u days.", days);
        sqlite3_int64 m[3] = { (sqlite3_int64)root, (sqlite3_int64)ocd_dbw_workspace_sender(db), (sqlite3_int64)now };
        ocd_dbw_call_exec(db, "INSERT INTO messages(channel_id, author_id, body, created_at_ms, parent_id) "
                              "SELECT channel_id, ?2, CAST(?4 AS BLOB), ?3, id FROM messages WHERE id=?1;", 3, m, 4, said);
    }
    if (kept) {
        /* A visitor the site said who it is stays, with its session: its next message begins another chat. */
        sqlite3_int64 k[2] = { (sqlite3_int64)visitor, (sqlite3_int64)now };
        ocd_dbw_call_exec(db, "UPDATE widget_sessions SET thread_root=0, channel_id=0, seen_at_ms=?2 WHERE user_id=?1;", 2, k, 0, NULL);
        ocd_dbw_audit_actor_in(db, OCD_AUDIT_ADMIN, "widget.archive", 0, channel, visitor, NULL, 1, detail);
        return;
    }
    ocd_dbw_call_exec(db, "DELETE FROM widget_sessions WHERE user_id=?1;", 1, u, 0, NULL);
    if (root || ocd_dbw_call_exec(db, "DELETE FROM users WHERE id=?1 AND kind='visitor';", 1, u, 0, NULL) != 0)
        ocd_dbw_call_exec(db, "UPDATE users SET disabled=1 WHERE id=?1 AND kind='visitor';", 1, u, 0, NULL);
    ocd_dbw_audit_actor_in(db, OCD_AUDIT_ADMIN, "widget.archive", 0, channel, visitor, NULL, 1, detail);
}

void ocd_dbw_widget_idle(sqlite3 *db, ocd_dbres *r, uint64_t now, uint32_t days, uint32_t batch) {
    const uint64_t keep = (uint64_t)days * 24 * 60 * 60 * 1000;
    if (now <= keep) return;
    typedef struct { uint64_t visitor, channel, root; int kept; } idle;
    idle *v = calloc(batch, sizeof *v);
    r->wg_gone = calloc(batch, sizeof *r->wg_gone);
    r->wg_kept = calloc(batch, 1);
    size_t n = 0;
    sqlite3_stmt *st = NULL;
    /* By the last thing said in it, whoever said it; a visitor who wrote
     * nothing, by when it last came. */
    if (v && r->wg_gone && r->wg_kept && sqlite3_prepare_v2(db,
            "SELECT s.user_id, s.channel_id, s.thread_root, s.known=3 FROM widget_sessions s WHERE s.created_at_ms < ?1 AND "
            "NOT (s.known=3 AND s.thread_root=0) AND "
            "CASE WHEN s.thread_root=0 THEN s.seen_at_ms "
            "     WHEN s.channel_id<>0 THEN COALESCE((SELECT MAX(m.created_at_ms) FROM messages m WHERE m.channel_id=s.channel_id), s.seen_at_ms) "
            "     ELSE COALESCE((SELECT MAX(m.created_at_ms) FROM messages m WHERE m.parent_id=s.thread_root), s.seen_at_ms) END < ?1 "
            "ORDER BY s.user_id LIMIT ?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)(now - keep));
        sqlite3_bind_int64(st, 2, (sqlite3_int64)batch);
        while (n < batch && sqlite3_step(st) == SQLITE_ROW) {
            v[n].visitor = (uint64_t)sqlite3_column_int64(st, 0);
            v[n].channel = (uint64_t)sqlite3_column_int64(st, 1);
            v[n].root = (uint64_t)sqlite3_column_int64(st, 2);
            v[n].kept = sqlite3_column_int(st, 3);
            n++;
        }
    }
    sqlite3_finalize(st);
    if (n) sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    for (size_t i = 0; i < n; i++) {
        chat_end(db, v[i].visitor, v[i].channel, v[i].root, now, days, v[i].kept);
        r->wg_kept[r->n_wg_gone] = (uint8_t)v[i].kept;
        r->wg_gone[r->n_wg_gone++] = v[i].visitor;
    }
    if (n) sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    free(v);
}

/* The most a poll answers at once; the rest come on the next. */
#define WIDGET_POLL_MAX 50

ocd_dbres *ocd_dbw_process_widget_poll(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_WIDGET_MESSAGES;
    r->author_id = j->user_id;
    owh_sb b = {0};
    sqlite3_stmt *st = NULL;
    /* The visitor's chat, its opening aside (the widget's words): every reply
     * in its thread, or in a channel of its own what is said in the channel --
     * a thread there is the team's -- the visitor's marked, never one deleted. */
    wg_chat c;
    (void)chat_of(db, j->user_id, &c);
    if (sqlite3_prepare_v2(db, c.channel
          ? "SELECT m.id, m.author_id, COALESCE(NULLIF(u.display_name,''), 'Someone'), CAST(m.body AS TEXT), m.created_at_ms "
            "FROM widget_sessions s JOIN messages m ON m.channel_id=s.channel_id AND m.id<>s.thread_root "
            "JOIN users u ON u.id=m.author_id AND u.is_system=0 "
            "WHERE s.user_id=?1 AND s.thread_root<>0 AND m.id>?2 AND m.deleted_at_ms IS NULL "
            "AND (m.parent_id IS NULL OR m.also_channel=1) ORDER BY m.id LIMIT ?3;"
          : "SELECT m.id, m.author_id, COALESCE(NULLIF(u.display_name,''), 'Someone'), CAST(m.body AS TEXT), m.created_at_ms "
            "FROM widget_sessions s JOIN messages m ON m.parent_id=s.thread_root "
            "LEFT JOIN users u ON u.id=m.author_id "
            "WHERE s.user_id=?1 AND s.thread_root<>0 AND m.id>?2 AND m.deleted_at_ms IS NULL "
            "ORDER BY m.id LIMIT ?3;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->wg_after);
        sqlite3_bind_int(st, 3, WIDGET_POLL_MAX);
        while (sqlite3_step(st) == SQLITE_ROW) {
            uint64_t id = (uint64_t)sqlite3_column_int64(st, 0);
            uint64_t author = (uint64_t)sqlite3_column_int64(st, 1);
            ocd_dbw_sb_fmt(&b, "{\"type\":\"message\",\"id\":%llu,\"from\":", (unsigned long long)id);
            ocd_dbw_sb_jstr(&b, author == j->user_id ? "you" : (const char *)sqlite3_column_text(st, 2));
            ocd_dbw_sb_str(&b, ",\"text\":");
            ocd_dbw_sb_jstr(&b, sqlite3_column_text(st, 3) ? (const char *)sqlite3_column_text(st, 3) : "");
            ocd_dbw_sb_fmt(&b, ",\"ts\":%llu,\"mine\":%s}\n", (unsigned long long)sqlite3_column_int64(st, 4),
                           author == j->user_id ? "true" : "false");
            r->message_id = id;
        }
    }
    sqlite3_finalize(st);
    if (b.bad) { free(b.p); r->message_id = 0; return r; }
    r->body = (uint8_t *)b.p;
    r->body_len = b.n;
    return r;
}
