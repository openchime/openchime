/* The writer: apps' slash commands and shortcuts (docs/details/APPS.md §6) --
 * what a person may use where they are, a run resolved to the app it goes to
 * with what it is sent, and the responses an app makes to it, in its
 * acknowledgement or at its response_url. */

#include "ocd/dbwriter.priv.h"
#include "ocd/auth.h"           /* ocd_sha256, ocd_rand_bytes */
#include "oct/json.h"

#include <ctype.h>

#define RESPONSE_USES  5u
#define RESPONSE_MS    (30u * 60u * 1000u)
#define LIVE_INSTALL OCD_APP_LIVE_INSTALL

static const char *col(sqlite3_stmt *st, int i) {
    const char *t = (const char *)sqlite3_column_text(st, i);
    return t ? t : "";
}

/* The conversation `ch` as `user` sees it, for a run: 0 with its kind, or -1
 * when they are not in it or it is encrypted (no app may hear what is said
 * there). `pfx` 'C' or 'D'; `is_public`; `name` (a DM's is "directmessage"). */
int ocd_dbw_app_place(sqlite3 *db, uint64_t ch, uint64_t user, char *pfx, int *is_public, char *name, size_t cap) {
    sqlite3_stmt *st = NULL;
    int ok = -1;
    if (sqlite3_prepare_v2(db, "SELECT kind, is_public, COALESCE(name,''), e2e FROM channels WHERE id=?1 AND archived_at_ms IS NULL;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)ch);
        if (sqlite3_step(st) == SQLITE_ROW && !sqlite3_column_int(st, 3) && ocd_dbw_is_member(db, ch, user)) {
            int dm = strcmp(col(st, 0), "dm") == 0;
            *pfx = dm ? 'D' : 'C';
            *is_public = !dm && sqlite3_column_int(st, 1);
            snprintf(name, cap, "%s", dm ? "directmessage" : col(st, 2));
            ok = 0;
        }
    }
    sqlite3_finalize(st);
    return ok;
}

ocd_dbres *ocd_dbw_app_commands_list(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_APP_COMMANDS;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    char pfx, name[8];
    int pub = 0;
    if (ocd_dbw_app_place(db, j->channel_id, j->user_id, &pfx, &pub, name, sizeof name) != 0) return r;   /* none here */
    sqlite3_stmt *st = NULL;
    /* A channel-scoped command only where its bot is; an alias only where one
     * app alone declares the name. */
    if (sqlite3_prepare_v2(db,
            "SELECT i.id, i.bot_user_id, c.kind, c.channel, i.app_key, i.name, c.name, c.callback_id, c.description, c.usage_hint,"
            " (SELECT COUNT(*) FROM app_commands o JOIN app_installs i2 ON i2.id=o.install_id"
            "   WHERE o.kind='command' AND o.name=c.name AND i2.uninstalled_at_ms=0 AND i2.quarantined_at_ms=0)"
            " FROM app_commands c JOIN app_installs i ON i.id=c.install_id"
            " WHERE" LIVE_INSTALL
            "   AND (c.channel=0 OR EXISTS(SELECT 1 FROM channel_members m WHERE m.channel_id=?1 AND m.user_id=i.bot_user_id))"
            " ORDER BY c.kind='command' DESC, c.name, i.app_key LIMIT ?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
        sqlite3_bind_int(st, 2, OCW_APP_COMMANDS_MAX);
        while (sqlite3_step(st) == SQLITE_ROW) {
            ocd_app_cmd_row *g = realloc(r->app_cmds, (r->n_app_cmds + 1) * sizeof *g);
            if (!g) break;
            r->app_cmds = g;
            ocd_app_cmd_row *e = &r->app_cmds[r->n_app_cmds++];
            memset(e, 0, sizeof *e);
            e->install_id = (uint64_t)sqlite3_column_int64(st, 0);
            e->bot_user_id = (uint64_t)sqlite3_column_int64(st, 1);
            const char *kind = col(st, 2);
            e->kind = strcmp(kind, "command") == 0 ? OCW_APP_RUN_COMMAND : strcmp(kind, "global") == 0 ? OCW_APP_RUN_GLOBAL : OCW_APP_RUN_MESSAGE;
            e->channel_scoped = (uint8_t)sqlite3_column_int(st, 3);
            /* "/me" and "/todo" are the messages' own: an app's are named in full. */
            e->alias = (uint8_t)(e->kind == OCW_APP_RUN_COMMAND && sqlite3_column_int(st, 10) == 1 &&
                                 strcmp(col(st, 6), "me") != 0 && strcmp(col(st, 6), "todo") != 0);
            snprintf(e->app_key, sizeof e->app_key, "%s", col(st, 4));
            snprintf(e->app_name, sizeof e->app_name, "%s", col(st, 5));
            snprintf(e->name, sizeof e->name, "%s", col(st, 6));
            snprintf(e->callback_id, sizeof e->callback_id, "%s", col(st, 7));
            snprintf(e->description, sizeof e->description, "%s", col(st, 8));
            snprintf(e->usage_hint, sizeof e->usage_hint, "%s", col(st, 9));
        }
    }
    sqlite3_finalize(st);
    return r;
}

/* The person told why a run went nowhere: a message only they see, from
 * nobody's app. */
ocd_dbres *ocd_dbw_app_options_res(const ocd_job *j, const char *options, const char *why) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_APP_OPTIONS;
    r->conn_id = j->conn_id;
    r->user_id = j->user_id;
    r->app_response_id = j->app_request;
    r->app_json = options ? strdup(options) : NULL;
    r->app_err = why ? strdup(why) : NULL;
    return r;
}

ocd_dbres *ocd_dbw_app_refuse(const ocd_job *j, uint64_t from, const char *fmt, ...) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    char text[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    if (j->type == OCD_JOB_APP_OPTIONS) return ocd_dbw_app_options_res(j, NULL, text);
    uint64_t eid = 0;
    if (ocd_rand_bytes(&eid, sizeof eid) != 0 || !(r->body = (uint8_t *)strdup(text))) { free(r); return NULL; }
    r->type = OCD_RES_EPHEMERAL;
    r->conn_id = j->conn_id;
    r->body_len = strlen(text);
    r->user_id = j->user_id;
    r->channel_id = j->channel_id;
    r->author_id = from;
    r->server_time = dbw_now_ms();
    r->parent_id = j->parent_id;
    r->message_id = eid >> 12;
    return r;
}

/* A field of a command, both ways it is sent: form-encoded, and as a JSON
 * object's member for Socket Mode. */
static void field(owh_sb *form, owh_sb *js, const char *name, const char *value) {
    static const char HEX[] = "0123456789ABCDEF";
    if (form->n) ocd_dbw_sb_add(form, "&", 1);
    ocd_dbw_sb_str(form, name);
    ocd_dbw_sb_add(form, "=", 1);
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') ocd_dbw_sb_add(form, (const char *)p, 1);
        else {
            char e[3] = { '%', HEX[*p >> 4], HEX[*p & 15] };
            ocd_dbw_sb_add(form, e, 3);
        }
    }
    ocd_dbw_sb_add(js, js->n > 1 ? "," : "", js->n > 1 ? 1 : 0);
    ocd_dbw_sb_jstr(js, name);
    ocd_dbw_sb_add(js, ":", 1);
    ocd_dbw_sb_jstr(js, value);
}

/* Form-encode `s` whole, as one field's value. */
void ocd_dbw_app_form_one(owh_sb *form, const char *name, const char *value) {
    owh_sb dummy = { 0 };
    ocd_dbw_sb_add(&dummy, "{", 1);
    field(form, &dummy, name, value);
    free(dummy.p);
}

/* The response_url for a run: a token, its hash kept with where it answers.
 * 0 with the address in `url`, or -1. */
int ocd_dbw_app_mint_response(sqlite3 *db, uint64_t install, const ocd_job *j, uint64_t *row, char *url, size_t cap) {
    uint8_t raw[24];
    if (ocd_rand_bytes(raw, sizeof raw) != 0) return -1;
    char tok[2 * sizeof raw + 1];
    for (size_t i = 0; i < sizeof raw; i++) snprintf(tok + 2 * i, 3, "%02x", raw[i]);
    uint8_t h[OCD_SHA256_LEN];
    if (ocd_sha256(tok, strlen(tok), h) != 0) return -1;
    sqlite3_stmt *st = NULL;
    int ok = sqlite3_prepare_v2(db, "INSERT INTO app_responses(install_id, token_hash, user_id, channel_id, thread_root, message_id,"
                                    " uses_left, expires_at_ms) VALUES(?1,?2,?3,?4,?5,?6,?7,?8);", -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
        sqlite3_bind_blob (st, 2, h, sizeof h, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)j->channel_id);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)j->parent_id);
        sqlite3_bind_int64(st, 6, (sqlite3_int64)(j->app_on == OCW_APP_RUN_MESSAGE || j->type == OCD_JOB_APP_ACTION ? j->message_id : 0));
        sqlite3_bind_int  (st, 7, (int)RESPONSE_USES);
        sqlite3_bind_int64(st, 8, (sqlite3_int64)(dbw_now_ms() + RESPONSE_MS));
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    if (!ok) return -1;
    *row = (uint64_t)sqlite3_last_insert_rowid(db);
    snprintf(url, cap, "%s%s%s", j->wa_base ? j->wa_base : "", OCD_APP_RESPONSE_PREFIX, tok);
    /* Old ones go as new ones come. */
    st = NULL;
    if (sqlite3_prepare_v2(db, "DELETE FROM app_responses WHERE expires_at_ms < ?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    return 0;
}

/* The person's handle, as the API's `name` (local account's username, else
 * their display name). */
void ocd_dbw_app_handle(sqlite3 *db, uint64_t uid, char *out, size_t cap) {
    snprintf(out, cap, "user%llu", (unsigned long long)uid);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT CASE WHEN substr(subject,1,6)='local:' THEN substr(subject,7)"
                               " ELSE COALESCE(NULLIF(display_name,''), 'user'||id) END FROM users WHERE id=?1;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        if (sqlite3_step(st) == SQLITE_ROW) snprintf(out, cap, "%s", col(st, 0));
    }
    sqlite3_finalize(st);
}

/* Whether `bot` may post in `ch` as a response: it is in it, or it is a
 * public channel, which it joins as a person posting there does. */
int ocd_dbw_app_bot_can_post(sqlite3 *db, uint64_t ch, uint64_t bot, int is_public) {
    return ocd_dbw_is_member(db, ch, bot) || is_public;
}

ocd_dbres *ocd_dbw_app_run(sqlite3 *db, const ocd_job *j) {
    const char *text = j->app_text ? j->app_text : "";
    char pfx = 'C', chname[160];
    int pub = 0;
    if (ocd_dbw_app_place(db, j->channel_id, j->user_id, &pfx, &pub, chname, sizeof chname) != 0)
        return ocd_dbw_app_refuse(j, 0, "Apps cannot be used here.");

    /* Which app, and what of it. */
    char app[64] = "", name[64] = "", line[64] = "";
    const char *rest = "";
    sqlite3_stmt *st = NULL;
    uint64_t install = 0, bot = 0;
    int found = 0, channel_scoped = 0;
    if (j->app_on == OCW_APP_RUN_COMMAND) {
        /* "/name rest" or "/app/name rest". */
        if (text[0] != '/') return ocd_dbw_app_refuse(j, 0, "A command begins with /.");
        size_t n = strcspn(text + 1, " \t\n");
        if (n == 0 || n >= sizeof line) return ocd_dbw_app_refuse(j, 0, "No app has that command.");
        memcpy(line, text + 1, n);
        line[n] = '\0';
        rest = text + 1 + n;
        while (*rest == ' ' || *rest == '\t' || *rest == '\n') rest++;
        char *slash = strchr(line, '/');
        if (slash) { *slash = '\0'; snprintf(app, sizeof app, "%s", line); snprintf(name, sizeof name, "%s", slash + 1); }
        else snprintf(name, sizeof name, "%s", line);
        if (sqlite3_prepare_v2(db,
                "SELECT i.id, i.bot_user_id, c.channel FROM app_commands c JOIN app_installs i ON i.id=c.install_id"
                " WHERE c.kind='command' AND c.name=?1 AND (?2='' OR i.app_key=?2) AND" LIVE_INSTALL
                " ORDER BY i.app_key;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 2, app, -1, SQLITE_STATIC);
            while (sqlite3_step(st) == SQLITE_ROW) {
                if (!found++) {
                    install = (uint64_t)sqlite3_column_int64(st, 0);
                    bot = (uint64_t)sqlite3_column_int64(st, 1);
                    channel_scoped = sqlite3_column_int(st, 2);
                }
            }
        }
        sqlite3_finalize(st);
        if (!found) return ocd_dbw_app_refuse(j, 0, "No app has the command /%s.", line);
        if (found > 1) return ocd_dbw_app_refuse(j, 0, "More than one app has /%s: name the app, as /app/%s.", name, name);
        if (!app[0] && (strcmp(name, "me") == 0 || strcmp(name, "todo") == 0))
            return ocd_dbw_app_refuse(j, 0, "/%s is a message's own: name the app, as /app/%s.", name, name);
    } else {
        if (sqlite3_prepare_v2(db,
                "SELECT i.id, i.bot_user_id, c.name FROM app_commands c JOIN app_installs i ON i.id=c.install_id"
                " WHERE c.kind=?1 AND c.callback_id=?2 AND i.id=?3 AND" LIVE_INSTALL ";", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text (st, 1, j->app_on == OCW_APP_RUN_GLOBAL ? "global" : "message", -1, SQLITE_STATIC);
            sqlite3_bind_text (st, 2, text, -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)j->app_install_id);
            if (sqlite3_step(st) == SQLITE_ROW) {
                found = 1;
                install = (uint64_t)sqlite3_column_int64(st, 0);
                bot = (uint64_t)sqlite3_column_int64(st, 1);
                snprintf(name, sizeof name, "%s", col(st, 2));
            }
        }
        sqlite3_finalize(st);
        if (!found) return ocd_dbw_app_refuse(j, 0, "That shortcut is no longer there.");
    }

    char app_key[64] = "", app_name[96] = "", delivery[8] = "", url[512] = "";
    uint8_t secret[32];
    int have_secret = 0, inws = 0;
    st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT app_key, name, delivery, CASE WHEN ?2 THEN commands_url ELSE interactivity_url END,"
                               " signing_secret, type='in-workspace' FROM app_installs WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
        sqlite3_bind_int  (st, 2, j->app_on == OCW_APP_RUN_COMMAND);
        if (sqlite3_step(st) == SQLITE_ROW) {
            snprintf(app_key, sizeof app_key, "%s", col(st, 0));
            snprintf(app_name, sizeof app_name, "%s", col(st, 1));
            snprintf(delivery, sizeof delivery, "%s", col(st, 2));
            snprintf(url, sizeof url, "%s", col(st, 3));
            if (sqlite3_column_bytes(st, 4) == 32) { memcpy(secret, sqlite3_column_blob(st, 4), 32); have_secret = 1; }
            inws = sqlite3_column_int(st, 5);
        }
    }
    sqlite3_finalize(st);
    /* An in-workspace app is handed the payload as Socket Mode carries it. */
    int socket = inws || strcmp(delivery, "socket") == 0;
    if (channel_scoped && !ocd_dbw_is_member(db, j->channel_id, bot))
        return ocd_dbw_app_refuse(j, bot, "/%s works only where %s is a member.", line, app_name);
    if (!socket && (!url[0] || !have_secret)) return ocd_dbw_app_refuse(j, bot, "%s has no address for this.", app_name);

    /* The message a message shortcut was run on. */
    char *msg_text = NULL;
    uint64_t msg_author = 0, msg_at = 0;
    if (j->app_on == OCW_APP_RUN_MESSAGE) {
        st = NULL;
        if (sqlite3_prepare_v2(db, "SELECT CAST(body AS TEXT), author_id, created_at_ms FROM messages"
                                   " WHERE id=?1 AND channel_id=?2 AND deleted_at_ms IS NULL;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
            if (sqlite3_step(st) == SQLITE_ROW) {
                msg_text = strdup(col(st, 0));
                msg_author = (uint64_t)sqlite3_column_int64(st, 1);
                msg_at = (uint64_t)sqlite3_column_int64(st, 2);
            }
        }
        sqlite3_finalize(st);
        if (!msg_text) return ocd_dbw_app_refuse(j, bot, "That message is no longer there.");
    }

    uint64_t resp = 0;
    char rurl[600];
    if (ocd_dbw_app_mint_response(db, install, j, &resp, rurl, sizeof rurl) != 0) { free(msg_text); return ocd_dbw_app_refuse(j, bot, "%s could not be reached.", app_name); }

    char team[64], uid[32], chid[32], api_app[32], uname[160];
    ocd_dbw_team_id(db, team, sizeof team);
    snprintf(uid, sizeof uid, "U%llu", (unsigned long long)j->user_id);
    snprintf(chid, sizeof chid, "%c%llu", pfx, (unsigned long long)j->channel_id);
    snprintf(api_app, sizeof api_app, "A%llu", (unsigned long long)install);
    ocd_dbw_app_handle(db, j->user_id, uname, sizeof uname);

    owh_sb form = { 0 }, js = { 0 };
    ocd_dbw_sb_add(&js, "{", 1);
    if (j->app_on == OCW_APP_RUN_COMMAND) {
        /* `command` the name the app registered, however it was qualified. */
        char cmd[80];
        snprintf(cmd, sizeof cmd, "/%s", name);
        field(&form, &js, "token", "");
        field(&form, &js, "team_id", team);
        field(&form, &js, "team_domain", team);
        field(&form, &js, "channel_id", chid);
        field(&form, &js, "channel_name", chname);
        field(&form, &js, "user_id", uid);
        field(&form, &js, "user_name", uname);
        field(&form, &js, "command", cmd);
        field(&form, &js, "text", rest);
        field(&form, &js, "api_app_id", api_app);
        field(&form, &js, "is_enterprise_install", "false");
        field(&form, &js, "response_url", rurl);
        field(&form, &js, "trigger_id", j->app_trigger);
        ocd_dbw_sb_add(&js, "}", 1);
    } else {
        /* An interaction: one JSON payload, form-encoded as `payload`. */
        int msg = j->app_on == OCW_APP_RUN_MESSAGE;
        ocd_dbw_sb_fmt(&js, "\"type\":\"%s\",\"token\":\"\",\"action_ts\":\"%llu.%06llu\",", msg ? "message_action" : "shortcut",
                       (unsigned long long)(dbw_now_ms() / 1000), (unsigned long long)(dbw_now_ms() % 1000 * 1000));
        ocd_dbw_sb_str(&js, "\"team\":{\"id\":"); ocd_dbw_sb_jstr(&js, team);
        ocd_dbw_sb_str(&js, ",\"domain\":"); ocd_dbw_sb_jstr(&js, team);
        ocd_dbw_sb_str(&js, "},\"user\":{\"id\":"); ocd_dbw_sb_jstr(&js, uid);
        ocd_dbw_sb_str(&js, ",\"username\":"); ocd_dbw_sb_jstr(&js, uname);
        ocd_dbw_sb_str(&js, ",\"name\":"); ocd_dbw_sb_jstr(&js, uname);
        ocd_dbw_sb_str(&js, ",\"team_id\":"); ocd_dbw_sb_jstr(&js, team);
        ocd_dbw_sb_str(&js, "},\"api_app_id\":"); ocd_dbw_sb_jstr(&js, api_app);
        ocd_dbw_sb_str(&js, ",\"is_enterprise_install\":false,\"enterprise\":null,\"callback_id\":"); ocd_dbw_sb_jstr(&js, text);
        ocd_dbw_sb_str(&js, ",\"trigger_id\":"); ocd_dbw_sb_jstr(&js, j->app_trigger);
        if (msg) {
            char ts[OCD_WEBAPI_TS_MAX], au[32];
            ocd_webapi_ts(ts, msg_at, j->message_id);
            snprintf(au, sizeof au, "U%llu", (unsigned long long)msg_author);
            ocd_dbw_sb_str(&js, ",\"message_ts\":"); ocd_dbw_sb_jstr(&js, ts);
            ocd_dbw_sb_str(&js, ",\"response_url\":"); ocd_dbw_sb_jstr(&js, rurl);
            ocd_dbw_sb_str(&js, ",\"channel\":{\"id\":"); ocd_dbw_sb_jstr(&js, chid);
            ocd_dbw_sb_str(&js, ",\"name\":"); ocd_dbw_sb_jstr(&js, chname);
            ocd_dbw_sb_str(&js, "},\"message\":{\"type\":\"message\",\"user\":"); ocd_dbw_sb_jstr(&js, au);
            ocd_dbw_sb_str(&js, ",\"ts\":"); ocd_dbw_sb_jstr(&js, ts);
            ocd_dbw_sb_str(&js, ",\"text\":"); ocd_dbw_sb_jstr(&js, msg_text);
            ocd_dbw_sb_str(&js, "}");
        }
        ocd_dbw_sb_add(&js, "}", 1);
        ocd_dbw_app_form_one(&form, "payload", js.p ? js.p : "");
    }
    free(msg_text);
    if (form.bad || js.bad || !form.p || !js.p) { free(form.p); free(js.p); return ocd_dbw_app_refuse(j, bot, "%s could not be reached.", app_name); }

    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) { free(form.p); free(js.p); return NULL; }
    r->type = OCD_RES_APP_RUN;
    r->conn_id = j->conn_id;
    r->app_install_id = install;
    r->app_bot_id = bot;
    r->app_name = strdup(app_name);
    r->app_socket = (uint8_t)socket;
    r->app_inws = (uint8_t)inws;
    r->app_on = j->app_on;
    r->app_json = js.p;
    r->app_form = form.p;
    r->app_redirect = socket ? NULL : strdup(url);
    if (!socket) {
        char hex[65];
        for (int k = 0; k < 32; k++) snprintf(hex + 2 * k, 3, "%02x", secret[k]);
        r->app_signing_secret = strdup(hex);
        memset(hex, 0, sizeof hex);
    }
    memset(secret, 0, sizeof secret);
    r->user_id = j->user_id;
    r->channel_id = j->channel_id;
    r->parent_id = j->parent_id;
    r->app_response_id = resp;
    r->app_can_post = (uint8_t)ocd_dbw_app_bot_can_post(db, j->channel_id, bot, pub);
    return r;
}

/* What a response asks, read from its JSON: its text, its blocks (their JSON,
 * heap), and whether it is for everyone there. -1 when it is not a JSON
 * object. */
static int app_read_response(const uint8_t *js, size_t len, char **text, char **blocks, int *in_channel, int *replace, int *remove) {
    *text = NULL;
    *blocks = NULL;
    *in_channel = 0;
    *replace = *remove = 0;
    oct_json d;
    if (!js || !len || oct_json_parse(&d, (const char *)js, len) != 0) return -1;
    int rc = -1;
    if (d.n > 0 && d.t[0].type == JSMN_OBJECT) {
        rc = 0;
        char rt[32];
        if (oct_json_get_str(&d, 0, "response_type", rt, sizeof rt) == 0) *in_channel = strcmp(rt, "in_channel") == 0;
        int ri = oct_json_get(&d, 0, "replace_original"), di = oct_json_get(&d, 0, "delete_original");
        *replace = ri >= 0 && oct_json_true(&d, ri);
        *remove = di >= 0 && oct_json_true(&d, di);
        int i = oct_json_get(&d, 0, "text");
        if (i >= 0 && d.t[i].type == JSMN_STRING) {
            size_t cap = (size_t)(d.t[i].end - d.t[i].start) + 1;
            char *t = malloc(cap);
            if (t && oct_json_str(&d, i, t, cap) == 0 && t[0]) *text = t;
            else free(t);
        }
        int b = oct_json_get(&d, 0, "blocks");
        if (b >= 0 && d.t[b].type == JSMN_ARRAY && d.t[b].size > 0)
            *blocks = strndup((const char *)js + d.t[b].start, (size_t)(d.t[b].end - d.t[b].start));
    }
    oct_json_free(&d);
    return rc;
}

static ocd_dbres *app_answer(const ocd_job *j, int status, const char *body) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_APP_RESPOND;
    r->conn_id = j->conn_id;
    r->wa_status = (uint16_t)status;
    r->wa_body = strdup(body);
    r->wa_len = r->wa_body ? strlen(r->wa_body) : 0;
    return r;
}

ocd_dbres *ocd_dbw_app_respond(sqlite3 *db, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    uint64_t row = 0, install = 0, user = 0, ch = 0, root = 0, msg = 0;
    int uses = 0;
    uint64_t until = 0;
    if (j->app_text) {
        uint8_t h[OCD_SHA256_LEN];
        if (ocd_sha256(j->app_text, strlen(j->app_text), h) != 0) return app_answer(j, 500, "{\"ok\":false,\"error\":\"internal_error\"}");
        if (sqlite3_prepare_v2(db, "SELECT id, install_id, user_id, channel_id, thread_root, uses_left, expires_at_ms, message_id"
                                   " FROM app_responses WHERE token_hash=?1;", -1, &st, NULL) == SQLITE_OK)
            sqlite3_bind_blob(st, 1, h, sizeof h, SQLITE_TRANSIENT);
    } else if (sqlite3_prepare_v2(db, "SELECT id, install_id, user_id, channel_id, thread_root, uses_left, expires_at_ms, message_id"
                                      " FROM app_responses WHERE id=?1;", -1, &st, NULL) == SQLITE_OK)
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_pending_id);
    if (st && sqlite3_step(st) == SQLITE_ROW) {
        row = (uint64_t)sqlite3_column_int64(st, 0);
        install = (uint64_t)sqlite3_column_int64(st, 1);
        user = (uint64_t)sqlite3_column_int64(st, 2);
        ch = (uint64_t)sqlite3_column_int64(st, 3);
        root = (uint64_t)sqlite3_column_int64(st, 4);
        uses = sqlite3_column_int(st, 5);
        until = (uint64_t)sqlite3_column_int64(st, 6);
        msg = (uint64_t)sqlite3_column_int64(st, 7);
    }
    sqlite3_finalize(st);
    /* An address is good for five responses and half an hour; an
     * acknowledgement uses none of it. */
    if (!row || (j->app_text && (uses <= 0 || until <= dbw_now_ms())))
        return app_answer(j, 404, "{\"ok\":false,\"error\":\"expired_url\"}");
    char *text = NULL, *blocks = NULL;
    int in_channel = 0, replace = 0, remove = 0;
    if (app_read_response(j->app_pkg, j->app_pkg_len, &text, &blocks, &in_channel, &replace, &remove) != 0)
        return app_answer(j, 400, "{\"ok\":false,\"error\":\"invalid_payload\"}");
    if (j->app_text) {
        st = NULL;
        if (sqlite3_prepare_v2(db, "UPDATE app_responses SET uses_left=uses_left-1 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)row);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
    }
    if (!text && !blocks && !remove) return app_answer(j, j->app_text ? 400 : 200, j->app_text ? "{\"ok\":false,\"error\":\"no_text\"}" : "{\"ok\":true}");
    if (text && strlen(text) > OCW_MAX_BODY_SIZE) { free(text); free(blocks); return app_answer(j, 400, "{\"ok\":false,\"error\":\"msg_too_long\"}"); }
    /* Its blocks are checked where they are posted, as chat.postMessage's. */

    /* Where it goes, and as whom: the app's bot, posting where it may, else
     * only to the person who ran it. */
    uint64_t bot = 0;
    st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT i.bot_user_id FROM app_installs i WHERE i.id=?1 AND" LIVE_INSTALL ";", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
        if (sqlite3_step(st) == SQLITE_ROW) bot = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    char pfx = 'C', chname[160];
    int pub = 0;
    if (!bot || ocd_dbw_app_place(db, ch, user, &pfx, &pub, chname, sizeof chname) != 0) {
        free(text);
        free(blocks);
        return app_answer(j, 404, "{\"ok\":false,\"error\":\"channel_not_found\"}");
    }
    ocd_dbres *r = app_answer(j, 200, "{\"ok\":true}");
    if (!r) { free(text); free(blocks); return NULL; }
    r->blocks = blocks;
    r->app_install_id = install;
    r->app_bot_id = bot;
    r->user_id = user;
    r->channel_id = ch;
    r->app_can_post = (uint8_t)(in_channel && ocd_dbw_app_bot_can_post(db, ch, bot, pub));
    r->app_code = strdup(pfx == 'D' ? "D" : "C");
    r->app_json = text;
    /* The message the interaction came from, its own bot's: replaced or
     * deleted where it is (app_on 1 or 2, message_id and server_time it). */
    if ((replace || remove) && msg) {
        st = NULL;
        if (sqlite3_prepare_v2(db, "SELECT created_at_ms FROM messages WHERE id=?1 AND channel_id=?2 AND author_id=?3 AND deleted_at_ms IS NULL;",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)msg);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)ch);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)bot);
            if (sqlite3_step(st) == SQLITE_ROW) {
                r->app_on = (uint8_t)(remove ? 2 : 1);
                r->message_id = msg;
                r->server_time = (uint64_t)sqlite3_column_int64(st, 0);
            }
        }
        sqlite3_finalize(st);
    }
    if (remove && !r->app_on) { free(r->app_json); r->app_json = NULL; free(r->blocks); r->blocks = NULL; }
    if (root) {
        st = NULL;
        if (sqlite3_prepare_v2(db, "SELECT created_at_ms FROM messages WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)root);
            if (sqlite3_step(st) == SQLITE_ROW) {
                char ts[OCD_WEBAPI_TS_MAX];
                ocd_webapi_ts(ts, (uint64_t)sqlite3_column_int64(st, 0), root);
                r->app_redirect = strdup(ts);
            }
        }
        sqlite3_finalize(st);
    }
    return r;
}
