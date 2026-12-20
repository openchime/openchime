/* The database writer (dbwriter.h): the HTTP API's methods (docs/details/API.md).
 *
 * The event loop has already looked the token up and checked that it holds
 * one of the method's scopes; each method here checks the rest against the
 * database at the moment it runs: the conversation is one the agent is a
 * member of (REQ-321) and never an encrypted one, and the scope is the one
 * its kind asks for. A conversation the agent cannot reach is answered
 * `channel_not_found`, as one that does not exist is. Reads run on a reader's
 * connection; writes on the writer's, through the wire's own job for the act,
 * so they make the same checks and fan out the same way. */

#include "ocd/dbwriter.priv.h"
#include "ocd/mcp.h"   /* ocd_mcp_buf */
#include "oct/searchq.h"  /* the clients' search operators (REQ-081) */
#include "ocd/auth.h"     /* ocd_sha256, ocd_rand_bytes */
#include "oct/json.h"     /* files.completeUploadExternal's `files` */
#include "oct/blocks.h"   /* chat.*'s `blocks` (APPS.md §7) */
#include <ctype.h>

/* A user's handle, as the convention's `name`: a local account's username,
 * else its display name. `u` is the users row. */
#define WA_HANDLE \
    "CASE WHEN substr(u.subject,1,6)='local:' THEN substr(u.subject,7) " \
    "ELSE COALESCE(NULLIF(u.display_name,''), 'user'||u.id) END"

typedef struct {
    sqlite3        *db;
    ocd_dbwriter   *w;             /* a write's: the writer its wire jobs run on */
    ocd_dbres      *chain;         /* a write's wire results, to follow the answer */
    const ocd_job  *j;
    ocd_mcp_buf     b;
    int             status, ok;
    char            target[168];   /* the conversation, "#name", for the audit row */
    char            detail[160];   /* ids and counts, never text */
    uint64_t        install;       /* apps.connections.open's: the install */
    char            team[80];      /* the workspace's team id, once looked up */
} wa_ctx;

static void wa_begin(wa_ctx *x, sqlite3 *db, const ocd_job *j) {
    memset(x, 0, sizeof *x);
    x->db = db;
    x->j = j;
    x->status = 200;
    x->ok = 1;
}

/* Answer `code` instead of whatever was written so far. */
static void wa_fail(wa_ctx *x, const char *code) {
    ocd_mcp_buf_free(&x->b);
    memset(&x->b, 0, sizeof x->b);
    ocd_webapi_error(&x->b, code);
    x->ok = 0;
    snprintf(x->detail, sizeof x->detail, "error=%s", code);
}

static ocd_dbres *wa_done(wa_ctx *x) {
    /* A refused act has nothing to fan out; a done one's results follow the
     * answer, which the event loop sends before it takes them. */
    if (!x->ok || x->b.failed)
        while (x->chain) { ocd_dbres *n = x->chain->next; ocd_dbres_free(x->chain); x->chain = n; }
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) {
        ocd_mcp_buf_free(&x->b);
        if (x->chain) return x->chain;
        return NULL;
    }
    r->next = x->chain;
    r->type = OCD_RES_WEBAPI;
    r->conn_id = x->j->conn_id;
    if (x->b.failed || !x->b.p) {
        ocd_mcp_buf_free(&x->b);
        r->wa_status = 500;
        r->wa_body = strdup("{\"ok\":false,\"error\":\"internal_error\"}");
        r->wa_len = r->wa_body ? strlen(r->wa_body) : 0;
        r->wa_detail = strdup("error=internal_error");
        return r;
    }
    r->wa_status = (uint16_t)x->status;
    r->wa_body = x->b.p;
    r->wa_len = x->b.len;
    r->wa_ok = (uint8_t)x->ok;
    r->wa_target = x->target[0] ? strdup(x->target) : NULL;
    r->wa_detail = x->detail[0] ? strdup(x->detail) : NULL;
    r->app_install_id = x->install;
    return r;
}

static const char *wa_col(sqlite3_stmt *st, int i) {
    const char *t = (const char *)sqlite3_column_text(st, i);
    return t ? t : "";
}

static void wa_put_col(ocd_mcp_buf *b, sqlite3_stmt *st, int i) {
    const char *t = wa_col(st, i);
    ocd_mcp_put_str(b, t, strlen(t));
}

/* --- what every method reads ----------------------------------------------- */

static int wa_has(const wa_ctx *x, const char *scope) {
    return ocw_scopes_has(x->j->wa_scopes ? x->j->wa_scopes : "", scope);
}

static const ocd_webapi_method *wa_method(const wa_ctx *x) {
    for (size_t i = 0; ocd_webapi_method_at(i); i++)
        if (ocd_webapi_method_at(i)->id == (ocd_webapi_method_id)x->j->wa_method) return ocd_webapi_method_at(i);
    return NULL;
}

static const char *wa_arg(const wa_ctx *x, const char *name, size_t *len) {
    return x->j->wa_args ? ocd_webapi_get(x->j->wa_args, name, len) : NULL;
}

/* A missing scope, answered with the one needed and those the token holds. */
static void wa_missing(wa_ctx *x, const char *needed) {
    ocd_mcp_buf_free(&x->b);
    memset(&x->b, 0, sizeof x->b);
    ocd_webapi_missing_scope(&x->b, needed, x->j->wa_scopes ? x->j->wa_scopes : "");
    x->ok = 0;
    snprintf(x->detail, sizeof x->detail, "error=missing_scope");
}

/* `limit`: absent or 0 is `dflt`, past `max` is `max`. 0, or -1 answered. */
static int wa_limit(wa_ctx *x, unsigned dflt, unsigned max, unsigned *out) {
    uint64_t v = 0;
    int rc = x->j->wa_args ? ocd_webapi_arg_u64(x->j->wa_args, "limit", &v) : 1;
    if (rc < 0) { wa_fail(x, "invalid_limit"); return -1; }
    *out = rc == 1 || v == 0 ? dflt : v > max ? max : (unsigned)v;
    return 0;
}

/* `cursor` of `kind`: 0 with *a (0 when absent), or -1 answered. */
static int wa_cursor(wa_ctx *x, char kind, uint64_t *a, uint64_t *b) {
    size_t n = 0;
    const char *c = wa_arg(x, "cursor", &n);
    *a = 0;
    if (b) *b = 0;
    if (!c || !n) return 0;
    uint64_t bb = 0;
    if (ocd_webapi_cursor_read(c, n, kind, a, &bb) != 0) { wa_fail(x, "invalid_cursor"); return -1; }
    if (b) *b = bb;
    return 0;
}

static void wa_close_page(wa_ctx *x, int more, char kind, uint64_t last) {
    char cur[OCD_WEBAPI_CURSOR_MAX] = "";
    if (more) ocd_webapi_cursor(cur, kind, last, 0);
    ocd_webapi_close_cursor(&x->b, cur);
}

/* A user named by `name` (`U42`), or the caller when absent and `self`: 0
 * with *uid, or -1 answered `user_not_found`. Only people, agents and bots
 * are found: never a web visitor or the workspace's own system account. */
static int wa_user(wa_ctx *x, const char *name, int self, uint64_t *uid) {
    uint64_t id = 0;
    int rc = x->j->wa_args ? ocd_webapi_arg_id(x->j->wa_args, name, 'U', &id) : 1;
    if (rc == 1 && self) id = x->j->user_id;
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (rc != -1 && id &&
        sqlite3_prepare_v2(x->db, "SELECT 1 FROM users WHERE id=?1 AND kind<>'visitor' AND is_system=0;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        ok = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    if (!ok) { wa_fail(x, "user_not_found"); return -1; }
    *uid = id;
    return 0;
}

/* A conversation an argument names: `pfx` how the answer names it again, 'C'
 * a channel, 'D' a DM an app's bot is in (docs/details/APPS.md §4); `members`
 * a DM's count. */
typedef struct { uint64_t id; int is_public; int archived; char name[160]; char pfx; int members; } wa_chan;

/* The methods a bot may name a DM to: posting into it, closing it, and
 * reading it and what it is. */
static int wa_dm_method(const wa_ctx *x) {
    uint16_t m = x->j->wa_method;
    return x->j->wa_bot && (m == OCD_WA_CHAT_POST || m == OCD_WA_CHAT_UPDATE || m == OCD_WA_CHAT_DELETE ||
                            m == OCD_WA_CHAT_EPHEMERAL || m == OCD_WA_CHAT_ME || m == OCD_WA_CONV_CLOSE ||
                            m == OCD_WA_CONV_HISTORY || m == OCD_WA_CONV_REPLIES || m == OCD_WA_CONV_INFO ||
                            m == OCD_WA_CONV_MEMBERS);
}

/* A DM (`D42`) the bot is in and not encrypted: 0 with *c, or -1 answered. A
 * post asks `chat:write`, as the method does; closing asks `im:write` for
 * two, `mpim:write` for more. */
/* Whose membership a conversation is found by: the caller's, or for an
 * app's ephemeral response the person who ran it (APPS.md §6). */
static uint64_t wa_reach(const wa_ctx *x) {
    return x->j->wa_respond && x->j->wa_method == OCD_WA_CHAT_EPHEMERAL ? x->j->wa_respond : x->j->user_id;
}

static int wa_dm(wa_ctx *x, uint64_t id, wa_chan *c) {
    sqlite3_stmt *st = NULL;
    int found = 0;
    if (wa_dm_method(x) && sqlite3_prepare_v2(x->db,
            "SELECT (SELECT COUNT(*) FROM channel_members n WHERE n.channel_id=c.id) FROM channels c"
            " JOIN channel_members cm ON cm.channel_id=c.id AND cm.user_id=?2"
            " WHERE c.id=?1 AND c.kind='dm' AND c.e2e=0;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)wa_reach(x));
        if (sqlite3_step(st) == SQLITE_ROW) {
            found = 1;
            c->id = id;
            c->members = sqlite3_column_int(st, 0);
        }
    }
    sqlite3_finalize(st);
    if (!found) { wa_fail(x, "channel_not_found"); return -1; }
    c->pfx = 'D';
    snprintf(x->target, sizeof x->target, "D%llu", (unsigned long long)id);
    /* Each by the kind of DM: of two the im: scope, of more the mpim: one. */
    uint16_t m = x->j->wa_method;
    int group = c->members > 2;
    const char *need = m == OCD_WA_CONV_CLOSE ? (group ? "mpim:write" : "im:write")
                     : m == OCD_WA_CONV_HISTORY || m == OCD_WA_CONV_REPLIES ? (group ? "mpim:history" : "im:history")
                     : m == OCD_WA_CONV_INFO || m == OCD_WA_CONV_MEMBERS ? (group ? "mpim:read" : "im:read")
                     : "chat:write";
    if (!wa_has(x, need)) { wa_missing(x, need); return -1; }
    return 0;
}

/* The conversation argument `arg` names, if it is a channel the agent is a
 * member of (REQ-321), not an encrypted conversation, and the token holds the
 * scope its kind asks for under this method: 0 with *c, or -1 answered. One
 * the agent cannot reach is `channel_not_found`, as one that does not exist. */
static int wa_channel(wa_ctx *x, const char *arg, wa_chan *c) {
    uint64_t id = 0;
    memset(c, 0, sizeof *c);
    c->pfx = 'C';
    if (x->j->wa_args && ocd_webapi_arg_id(x->j->wa_args, arg, 'D', &id) == 0) return wa_dm(x, id, c);
    int rc = x->j->wa_args ? ocd_webapi_arg_id(x->j->wa_args, arg, 'C', &id) : 1;
    sqlite3_stmt *st = NULL;
    int found = 0;
    /* A bot holding `chat:write.public` posts in a public channel it is not
     * in, and is in it from then on, as a person who posts there is. */
    uint16_t mid = x->j->wa_method;
    int outside = x->j->wa_bot && (mid == OCD_WA_CHAT_POST || mid == OCD_WA_CHAT_EPHEMERAL) && wa_has(x, "chat:write.public");
    if (rc == 0 && sqlite3_prepare_v2(x->db,
            "SELECT c.is_public, c.archived_at_ms IS NOT NULL, COALESCE(c.name,''),"
            " EXISTS(SELECT 1 FROM channel_members cm WHERE cm.channel_id=c.id AND cm.user_id=?2) FROM channels c"
            " WHERE c.id=?1 AND c.kind='channel' AND c.e2e=0;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)wa_reach(x));
        if (sqlite3_step(st) == SQLITE_ROW &&
            (sqlite3_column_int(st, 3) || (outside && sqlite3_column_int(st, 0)))) {
            found = 1;
            c->id = id;
            c->is_public = sqlite3_column_int(st, 0);
            c->archived = sqlite3_column_int(st, 1);
            snprintf(c->name, sizeof c->name, "%s", wa_col(st, 2));
        }
    }
    sqlite3_finalize(st);
    if (!found) { wa_fail(x, "channel_not_found"); return -1; }
    snprintf(x->target, sizeof x->target, "#%s", c->name);
    const ocd_webapi_method *m = wa_method(x);
    const char *need = m ? (c->is_public || !m->scope_private ? m->scope : m->scope_private) : NULL;
    if (need && !wa_has(x, need)) { wa_missing(x, need); return -1; }
    return 0;
}

/* `ts` (or `oldest`, `latest`) read as a message of channel `ch`: its id and
 * its parent's (0 for a top-level message), or -1 when it names none. */
static int wa_message_of(wa_ctx *x, uint64_t ch, const char *s, size_t n, uint64_t *id, uint64_t *parent) {
    uint64_t sec = 0, frac = 0;
    int digits = 0;
    if (!s || ocd_webapi_ts_parse(s, n, &sec, &frac, &digits) != 0) return -1;
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(x->db,
            "SELECT created_at_ms, COALESCE(parent_id,0) FROM messages WHERE id=?1 AND channel_id=?2"
            " AND deleted_at_ms IS NULL AND kind=0;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)frac);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)ch);
        if (sqlite3_step(st) == SQLITE_ROW &&
            ocd_webapi_ts_names(sec, frac, digits, frac, (uint64_t)sqlite3_column_int64(st, 0))) {
            ok = 1;
            *id = frac;
            if (parent) *parent = (uint64_t)sqlite3_column_int64(st, 1);
        }
    }
    sqlite3_finalize(st);
    return ok ? 0 : -1;
}

/* A bound (`oldest`, `latest`) in channel `ch`: a ts naming a message there
 * bounds by its id, any other time by the clock. 1 absent, 0 set, -1 answered. */
static int wa_bound(wa_ctx *x, uint64_t ch, const char *name, uint64_t *id, uint64_t *ms) {
    size_t n = 0;
    const char *s = wa_arg(x, name, &n);
    *id = 0;
    *ms = 0;
    if (!s || !n) return 1;
    if (wa_message_of(x, ch, s, n, id, NULL) == 0) return 0;
    uint64_t sec = 0, frac = 0;
    int digits = 0;
    if (ocd_webapi_ts_parse(s, n, &sec, &frac, &digits) != 0 || sec > UINT64_MAX / 1000u - 1) {
        wa_fail(x, "invalid_ts_" "bound");
        return -1;
    }
    while (digits > 3) { frac /= 10u; digits--; }
    while (digits < 3) { frac *= 10u; digits++; }
    *ms = sec * 1000u + frac;
    return 0;
}

/* --- messages ---------------------------------------------------------------- */

/* The columns a message is written from (wa_put_message), with `m` the
 * message, `u` its author and `p` its parent. */
#define WA_MSG_COLS \
    "m.id, m.channel_id, m.author_id, COALESCE(m.body,''), m.created_at_ms, COALESCE(m.parent_id,0)," \
    " COALESCE(p.created_at_ms,0), COALESCE(m.edited_at_ms,0), COALESCE(m.author_name,''), COALESCE(u.kind,'human')," \
    " EXISTS(SELECT 1 FROM actions a WHERE a.message_id=m.id), COALESCE(m.author_icon,'')"
#define WA_MSG_FROM \
    " FROM messages m LEFT JOIN users u ON u.id=m.author_id LEFT JOIN messages p ON p.id=m.parent_id"
/* What a member may see of a channel's messages: not deleted, not withheld
 * from them, and above their history floor. ?U is the member. */
#define WA_MSG_VISIBLE(U) \
    " m.deleted_at_ms IS NULL AND m.body IS NOT NULL AND m.kind=0" \
    " AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id=" U " AND wm.message_id=m.id)" \
    " AND" OCD_SQL_ABOVE_FLOOR(U, "m.id")

static void wa_put_ts(ocd_mcp_buf *b, const char *field, uint64_t at_ms, uint64_t id) {
    char ts[OCD_WEBAPI_TS_MAX];
    ocd_webapi_ts(ts, at_ms, id);
    ocd_mcp_putf(b, ",\"%s\":\"%s\"", field, ts);
}

/* A file as the convention writes one. */
static void wa_put_file(wa_ctx *x, sqlite3_stmt *f) {
    /* f: id, filename, mime, size, created_at_ms, uploader */
    unsigned long long id = (unsigned long long)sqlite3_column_int64(f, 0);
    ocd_mcp_putf(&x->b, "{\"id\":\"F%llu\",\"name\":", id);
    wa_put_col(&x->b, f, 1);
    ocd_mcp_put(&x->b, ",\"title\":");
    wa_put_col(&x->b, f, 1);
    ocd_mcp_put(&x->b, ",\"mimetype\":");
    wa_put_col(&x->b, f, 2);
    ocd_mcp_putf(&x->b, ",\"size\":%lld,\"created\":%lld,\"user\":\"U%lld\"", (long long)sqlite3_column_int64(f, 3),
                 (long long)(sqlite3_column_int64(f, 4) / 1000), (long long)sqlite3_column_int64(f, 5));
    char url[400];
    snprintf(url, sizeof url, "%s" OCD_WEBAPI_FILE_PATH "F%llu", x->j->wa_base ? x->j->wa_base : "", id);
    ocd_mcp_put(&x->b, ",\"url_private\":");
    ocd_mcp_put_str(&x->b, url, strlen(url));
    ocd_mcp_put(&x->b, ",\"url_private_download\":");
    ocd_mcp_put_str(&x->b, url, strlen(url));
    ocd_mcp_put(&x->b, "}");
}

/* A message's reactions, `"reactions":[...]`, when it has any. */
static void wa_put_reactions(wa_ctx *x, uint64_t mid) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db,
            "SELECT emoji, group_concat('U'||user_id, ','), COUNT(*) FROM"
            " (SELECT emoji, user_id, created_at_ms FROM reactions WHERE message_id=?1 ORDER BY created_at_ms, user_id)"
            " GROUP BY emoji ORDER BY MIN(created_at_ms), emoji;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
    int n = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        ocd_mcp_put(&x->b, n++ ? ",{\"name\":" : ",\"reactions\":[{\"name\":");
        wa_put_col(&x->b, st, 0);
        ocd_mcp_put(&x->b, ",\"users\":[");
        const char *us = wa_col(st, 1);
        for (int k = 0; *us; k++) {
            const char *e = strchr(us, ',');
            size_t l = e ? (size_t)(e - us) : strlen(us);
            if (k) ocd_mcp_put(&x->b, ",");
            ocd_mcp_put_str(&x->b, us, l);
            us += l + (e ? 1 : 0);
        }
        ocd_mcp_putf(&x->b, "],\"count\":%d}", sqlite3_column_int(st, 2));
    }
    if (n) ocd_mcp_put(&x->b, "]");
    sqlite3_finalize(st);
}

/* `"icons":{...}`: a bot's picture, at the address its file is read from
 * (an avatar any token may read), as each size the convention names; `{}`
 * with none. */
static void wa_put_icons(wa_ctx *x, uint64_t avatar) {
    if (!avatar) { ocd_mcp_put(&x->b, "\"icons\":{}"); return; }
    char url[400];
    snprintf(url, sizeof url, "%s" OCD_WEBAPI_FILE_PATH "F%llu", x->j->wa_base ? x->j->wa_base : "", (unsigned long long)avatar);
    static const char *const SIZES[] = { "image_36", "image_48", "image_72" };
    for (int k = 0; k < 3; k++) {
        ocd_mcp_putf(&x->b, "%s\"%s\":", k ? "," : "\"icons\":{", SIZES[k]);
        ocd_mcp_put_str(&x->b, url, strlen(url));
    }
    ocd_mcp_put(&x->b, "}");
}

/* `"icons":{...}` for the icon an app posted a message under: an emoji's
 * `:name:` as `emoji`, an address as each size the convention names. */
static void wa_put_face_icons(wa_ctx *x, const char *icon) {
    if (icon[0] == ':') {
        ocd_mcp_put(&x->b, ",\"icons\":{\"emoji\":");
        ocd_mcp_put_str(&x->b, icon, strlen(icon));
        ocd_mcp_put(&x->b, "}");
        return;
    }
    static const char *const SIZES[] = { "image_36", "image_48", "image_72" };
    for (int k = 0; k < 3; k++) {
        ocd_mcp_putf(&x->b, "%s\"%s\":", k ? "," : ",\"icons\":{", SIZES[k]);
        ocd_mcp_put_str(&x->b, icon, strlen(icon));
    }
    ocd_mcp_put(&x->b, "}");
}

/* A message's bot_id, app_id and bot_profile, for a bot that is an app's;
 * nothing for one that is not. */
static void wa_put_bot_fields(wa_ctx *x, uint64_t bot) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db,
            "SELECT i.id, COALESCE(NULLIF(u.display_name,''), i.name), u.disabled OR i.uninstalled_at_ms<>0, i.updated_at_ms,"
            " COALESCE(u.avatar_attachment_id,0) FROM app_installs i JOIN users u ON u.id=i.bot_user_id"
            " WHERE i.bot_user_id=?1 ORDER BY i.uninstalled_at_ms=0 DESC, i.id DESC LIMIT 1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)bot);
        if (sqlite3_step(st) == SQLITE_ROW) {
            unsigned long long app = (unsigned long long)sqlite3_column_int64(st, 0);
            if (!x->team[0]) ocd_dbw_team_id(x->db, x->team, sizeof x->team);
            ocd_mcp_putf(&x->b, ",\"bot_id\":\"B%llu\",\"app_id\":\"A%llu\",\"bot_profile\":{\"id\":\"B%llu\",\"app_id\":\"A%llu\",\"name\":",
                         (unsigned long long)bot, app, (unsigned long long)bot, app);
            wa_put_col(&x->b, st, 1);
            ocd_mcp_putf(&x->b, ",\"deleted\":%s,\"updated\":%lld,\"team_id\":", sqlite3_column_int(st, 2) ? "true" : "false",
                         (long long)(sqlite3_column_int64(st, 3) / 1000));
            ocd_mcp_put_str(&x->b, x->team, strlen(x->team));
            ocd_mcp_put(&x->b, ",");
            wa_put_icons(x, (uint64_t)sqlite3_column_int64(st, 4));
            ocd_mcp_put(&x->b, "}");
        }
    }
    sqlite3_finalize(st);
}

/* A message (a row of WA_MSG_COLS) as the convention writes one; `extra`,
 * if any, is fields (each led by a comma) written inside it. */
static void wa_put_message_ex(wa_ctx *x, sqlite3_stmt *st, const char *extra) {
    uint64_t id = (uint64_t)sqlite3_column_int64(st, 0), ch = (uint64_t)sqlite3_column_int64(st, 1);
    uint64_t author = (uint64_t)sqlite3_column_int64(st, 2), at = (uint64_t)sqlite3_column_int64(st, 4);
    uint64_t parent = (uint64_t)sqlite3_column_int64(st, 5), pat = (uint64_t)sqlite3_column_int64(st, 6);
    uint64_t edited = (uint64_t)sqlite3_column_int64(st, 7);
    const char *hook = wa_col(st, 8), *kind = wa_col(st, 9), *icon = wa_col(st, 11);
    int action = sqlite3_column_int(st, 10);
    const char *body = (const char *)sqlite3_column_blob(st, 3);
    size_t blen = (size_t)sqlite3_column_bytes(st, 3);
    ocd_mcp_put(&x->b, "{\"type\":\"message\"");
    if (hook[0]) {
        ocd_mcp_put(&x->b, ",\"subtype\":\"bot_message\",\"username\":");
        ocd_mcp_put_str(&x->b, hook, strlen(hook));
    } else if (action) ocd_mcp_put(&x->b, ",\"subtype\":\"me_message\"");   /* a bot's too (chat.meMessage) */
    else if (strcmp(kind, "human") != 0) ocd_mcp_put(&x->b, ",\"subtype\":\"bot_message\"");
    ocd_mcp_putf(&x->b, ",\"user\":\"U%llu\",\"text\":", (unsigned long long)author);
    const char *text = body ? body : "";
    size_t tlen = body ? blen : 0;
    if (action && tlen >= 3 && strncmp(text, "/me", 3) == 0) {
        text += 3; tlen -= 3;
        while (tlen && *text == ' ') { text++; tlen--; }
    }
    owh_sb t = { 0 };
    ocd_dbw_owh_text(x->db, &t, ch, text, tlen);
    if (t.bad || !t.p) ocd_mcp_put(&x->b, "\"\"");
    else ocd_mcp_putn(&x->b, t.p, t.n);
    free(t.p);
    wa_put_ts(&x->b, "ts", at, id);
    if (parent) wa_put_ts(&x->b, "thread_ts", pat, parent);
    if (edited) {
        char ets[OCD_WEBAPI_TS_MAX];
        ocd_webapi_ts(ets, edited, id);
        ocd_mcp_putf(&x->b, ",\"edited\":{\"user\":\"U%llu\",\"ts\":\"%s\"}", (unsigned long long)author, ets);
    }
    sqlite3_stmt *q = NULL;
    if (!parent && sqlite3_prepare_v2(x->db,
            "SELECT n, k, l, COALESCE((SELECT created_at_ms FROM messages WHERE id=l),0) FROM"
            " (SELECT COUNT(*) AS n, COUNT(DISTINCT author_id) AS k, COALESCE(MAX(id),0) AS l"
            "  FROM messages r WHERE r.parent_id=?1 AND r.deleted_at_ms IS NULL);", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, (sqlite3_int64)id);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_int64(q, 0) > 0) {
            wa_put_ts(&x->b, "thread_ts", at, id);
            ocd_mcp_putf(&x->b, ",\"reply_count\":%lld,\"reply_users_count\":%lld",
                         (long long)sqlite3_column_int64(q, 0), (long long)sqlite3_column_int64(q, 1));
            wa_put_ts(&x->b, "latest_reply", (uint64_t)sqlite3_column_int64(q, 3), (uint64_t)sqlite3_column_int64(q, 2));
        }
    }
    sqlite3_finalize(q);
    q = NULL;
    if (sqlite3_prepare_v2(x->db,
            "SELECT id, filename, mime, size, created_at_ms, uploader_id FROM attachments"
            " WHERE message_id=?1 AND reclaimed_at_ms=0 ORDER BY id;", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, (sqlite3_int64)id);
        int n = 0;
        while (sqlite3_step(q) == SQLITE_ROW) {
            ocd_mcp_put(&x->b, n++ ? "," : ",\"files\":[");
            wa_put_file(x, q);
        }
        if (n) ocd_mcp_put(&x->b, "]");
    }
    sqlite3_finalize(q);
    wa_put_reactions(x, id);
    /* Its Block Kit, as it was posted (each was checked then). */
    {
        char *blocks = ocd_dbw_message_blocks(x->db, id);
        char *back = blocks && blocks[0] == '[' ? oct_blocks_read_back(blocks, strlen(blocks)) : NULL;
        if (back) { ocd_mcp_put(&x->b, ",\"blocks\":"); ocd_mcp_put(&x->b, back); }
        free(back);
        free(blocks);
    }
    /* An app's bot's: the bot and the app it is, as Bolt reads them, under
     * whatever name it posted; and the icon it posted under, if any. */
    if (strcmp(kind, "bot") == 0) wa_put_bot_fields(x, author);
    if (icon[0]) wa_put_face_icons(x, icon);
    if (!x->team[0]) ocd_dbw_team_id(x->db, x->team, sizeof x->team);
    ocd_mcp_put(&x->b, ",\"team\":");
    ocd_mcp_put_str(&x->b, x->team, strlen(x->team));
    if (extra) ocd_mcp_put(&x->b, extra);
    ocd_mcp_put(&x->b, "}");
}

static void wa_put_message(wa_ctx *x, sqlite3_stmt *st) { wa_put_message_ex(x, st, NULL); }

/* conversations.history: a channel's messages, newest first, by id, so a
 * message posted or deleted between two pages neither repeats nor vanishes. */
static void m_history(wa_ctx *x) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    unsigned lim = 0;
    uint64_t cur = 0, lid = 0, lms = 0, oid = 0, oms = 0;
    if (wa_limit(x, 100, 1000, &lim) != 0 || wa_cursor(x, 'h', &cur, NULL) != 0) return;
    if (wa_bound(x, c.id, "latest", &lid, &lms) < 0 || wa_bound(x, c.id, "oldest", &oid, &oms) < 0) return;
    int incl = x->j->wa_args ? ocd_webapi_arg_bool(x->j->wa_args, "inclusive", 0) : 0;
    if (incl < 0) { wa_fail(x, "invalid_arguments"); return; }
    sqlite3_stmt *st = NULL;
    char sql[2048];
    snprintf(sql, sizeof sql,
             "SELECT " WA_MSG_COLS WA_MSG_FROM
             " WHERE m.channel_id=?1 AND (m.parent_id IS NULL OR m.also_channel=1) AND" WA_MSG_VISIBLE("?2")
             " AND (?3=0 OR m.id < ?3) AND (?4=0 OR m.id %s ?4) AND (?5=0 OR m.created_at_ms %s ?5)"
             " AND (?6=0 OR m.id %s ?6) AND (?7=0 OR m.created_at_ms %s ?7)"
             " ORDER BY m.id DESC LIMIT ?8;",
             incl ? "<=" : "<", incl ? "<=" : "<", incl ? ">=" : ">", incl ? ">=" : ">");
    if (sqlite3_prepare_v2(x->db, sql, -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); wa_fail(x, "internal_error"); return; }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)c.id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)x->j->user_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)cur);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)lid);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)lms);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)oid);
    sqlite3_bind_int64(st, 7, (sqlite3_int64)oms);
    sqlite3_bind_int64(st, 8, (sqlite3_int64)lim + 1);
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"messages\":[");
    unsigned n = 0;
    uint64_t last = 0, first = 0;
    int more = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (n == lim) { more = 1; break; }
        if (n++) ocd_mcp_put(&x->b, ",");
        last = (uint64_t)sqlite3_column_int64(st, 0);
        if (!first) first = last;
        wa_put_message(x, st);
    }
    sqlite3_finalize(st);
    ocd_mcp_putf(&x->b, "],\"has_more\":%s", more ? "true" : "false");
    sqlite3_stmt *pc = NULL;
    if (sqlite3_prepare_v2(x->db, "SELECT COUNT(*) FROM pins WHERE channel_id=?1;", -1, &pc, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(pc, 1, (sqlite3_int64)c.id);
        if (sqlite3_step(pc) == SQLITE_ROW) ocd_mcp_putf(&x->b, ",\"pin_count\":%lld", (long long)sqlite3_column_int64(pc, 0));
    }
    sqlite3_finalize(pc);
    wa_close_page(x, more, 'h', last);
    snprintf(x->detail, sizeof x->detail, "first=%llu last=%llu count=%u", (unsigned long long)first,
             (unsigned long long)last, n);
}

/* conversations.replies: a thread, its first message then its replies in
 * order; `ts` may be the first message's or any reply's. */
static void m_replies(wa_ctx *x) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    size_t tn = 0;
    const char *ts = wa_arg(x, "ts", &tn);
    uint64_t mid = 0, parent = 0;
    if (!ts || wa_message_of(x, c.id, ts, tn, &mid, &parent) != 0) { wa_fail(x, "thread_not_found"); return; }
    uint64_t root = parent ? parent : mid;
    unsigned lim = 0;
    uint64_t cur = 0, lid = 0, lms = 0, oid = 0, oms = 0;
    if (wa_limit(x, 100, 1000, &lim) != 0 || wa_cursor(x, 'r', &cur, NULL) != 0) return;
    if (wa_bound(x, c.id, "latest", &lid, &lms) < 0 || wa_bound(x, c.id, "oldest", &oid, &oms) < 0) return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db,
            "SELECT " WA_MSG_COLS WA_MSG_FROM
            " WHERE m.channel_id=?1 AND (m.id=?3 OR m.parent_id=?3) AND" WA_MSG_VISIBLE("?2")
            " AND m.id > ?4 AND (?5=0 OR m.id <= ?5) AND (?6=0 OR m.created_at_ms <= ?6)"
            " AND (?7=0 OR m.id >= ?7 OR m.id=?3) AND (?8=0 OR m.created_at_ms >= ?8 OR m.id=?3)"
            " ORDER BY m.id ASC LIMIT ?9;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        wa_fail(x, "internal_error");
        return;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)c.id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)x->j->user_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)root);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)cur);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)lid);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)lms);
    sqlite3_bind_int64(st, 7, (sqlite3_int64)oid);
    sqlite3_bind_int64(st, 8, (sqlite3_int64)oms);
    sqlite3_bind_int64(st, 9, (sqlite3_int64)lim + 1);
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"messages\":[");
    unsigned n = 0;
    uint64_t last = 0;
    int more = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (n == lim) { more = 1; break; }
        if (n++) ocd_mcp_put(&x->b, ",");
        last = (uint64_t)sqlite3_column_int64(st, 0);
        wa_put_message(x, st);
    }
    sqlite3_finalize(st);
    if (!n && !cur) { wa_fail(x, "thread_not_found"); return; }
    ocd_mcp_putf(&x->b, "],\"has_more\":%s", more ? "true" : "false");
    wa_close_page(x, more, 'r', last);
    snprintf(x->detail, sizeof x->detail, "thread=%llu count=%u", (unsigned long long)root, n);
}

/* chat.getPermalink: the address that opens a message in the web client. */
static void m_permalink(wa_ctx *x) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    size_t tn = 0;
    const char *ts = wa_arg(x, "message_ts", &tn);
    uint64_t mid = 0;
    if (!ts || wa_message_of(x, c.id, ts, tn, &mid, NULL) != 0) { wa_fail(x, "message_not_found"); return; }
    char url[400];
    snprintf(url, sizeof url, "%s/#/c/%llu/m/%llu", x->j->wa_base ? x->j->wa_base : "", (unsigned long long)c.id,
             (unsigned long long)mid);
    ocd_webapi_open(&x->b);
    ocd_mcp_putf(&x->b, ",\"channel\":\"C%llu\",\"permalink\":", (unsigned long long)c.id);
    ocd_mcp_put_str(&x->b, url, strlen(url));
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "message=%llu", (unsigned long long)mid);
}

/* --- conversations ----------------------------------------------------------- */

#define WA_CHAN_COLS \
    "c.id, COALESCE(c.name,''), c.is_public, c.created_at_ms, COALESCE(c.archived_at_ms,0), COALESCE(c.topic,'')," \
    " COALESCE(c.description,''), COALESCE(c.created_by,0)," \
    " (SELECT COUNT(*) FROM channel_members n JOIN users nu ON nu.id=n.user_id WHERE n.channel_id=c.id AND nu.kind<>'visitor')"

static void wa_put_channel(wa_ctx *x, sqlite3_stmt *st) {
    unsigned long long id = (unsigned long long)sqlite3_column_int64(st, 0);
    int pub = sqlite3_column_int(st, 2);
    long long created = (long long)(sqlite3_column_int64(st, 3) / 1000);
    ocd_mcp_putf(&x->b, "{\"id\":\"C%llu\",\"name\":", id);
    wa_put_col(&x->b, st, 1);
    ocd_mcp_putf(&x->b, ",\"is_channel\":%s,\"is_group\":%s,\"is_im\":false,\"is_mpim\":false,\"is_private\":%s,"
                        "\"created\":%lld,\"is_archived\":%s,\"is_general\":%s,\"is_member\":true,\"name_normalized\":",
                 pub ? "true" : "false", pub ? "false" : "true", pub ? "false" : "true", created,
                 sqlite3_column_int64(st, 4) ? "true" : "false", id == OCD_DEFAULT_CHANNEL ? "true" : "false");
    wa_put_col(&x->b, st, 1);
    long long by = (long long)sqlite3_column_int64(st, 7);
    if (by) ocd_mcp_putf(&x->b, ",\"creator\":\"U%lld\"", by);
    else ocd_mcp_put(&x->b, ",\"creator\":\"\"");
    ocd_mcp_put(&x->b, ",\"topic\":{\"value\":");
    wa_put_col(&x->b, st, 5);
    ocd_mcp_put(&x->b, ",\"creator\":\"\",\"last_set\":0},\"purpose\":{\"value\":");
    wa_put_col(&x->b, st, 6);
    ocd_mcp_putf(&x->b, ",\"creator\":\"\",\"last_set\":0},\"num_members\":%lld}", (long long)sqlite3_column_int64(st, 8));
}

/* A bot's DM as the convention writes one: its kind, and for two the other
 * person, for more how many are in it. */
static void wa_put_dm(wa_ctx *x, uint64_t id, uint64_t created_ms, int members, uint64_t other) {
    int group = members > 2;
    ocd_mcp_putf(&x->b, "{\"id\":\"D%llu\",\"created\":%lld,\"is_channel\":false,\"is_group\":false,\"is_im\":%s,"
                        "\"is_mpim\":%s,\"is_private\":true,\"is_open\":true,\"is_member\":true",
                 (unsigned long long)id, (long long)(created_ms / 1000), group ? "false" : "true", group ? "true" : "false");
    if (!group) ocd_mcp_putf(&x->b, ",\"user\":\"U%llu\"", (unsigned long long)other);
    else ocd_mcp_putf(&x->b, ",\"num_members\":%d", members);
    ocd_mcp_put(&x->b, "}");
}

/* Which kinds of channel a listing asks for (`types`), within what the token
 * may read: bit 1 public, bit 2 private, bit 4 a bot's DMs of two (`im`,
 * under im:read), bit 8 its group DMs (`mpim`, under mpim:read); an agent
 * has none. -1 answered for an unknown type. */
static int wa_types(wa_ctx *x) {
    size_t n = 0;
    const char *t = wa_arg(x, "types", &n);
    int want = 0;
    if (!t || !n) want = 1;
    while (t && *t) {
        const char *e = strchr(t, ',');
        size_t l = e ? (size_t)(e - t) : strlen(t);
        while (l && *t == ' ') { t++; l--; }
        if (l == 14 && !memcmp(t, "public_channel", 14)) want |= 1;
        else if (l == 15 && !memcmp(t, "private_channel", 15)) want |= 2;
        else if (l == 2 && !memcmp(t, "im", 2)) want |= 4;
        else if (l == 4 && !memcmp(t, "mpim", 4)) want |= 8;
        else {
            wa_fail(x, "invalid_types");
            return -1;
        }
        t += l + (e ? 1 : 0);
    }
    if ((want & 1) && !wa_has(x, "channels:read")) want &= ~1;
    if ((want & 2) && !wa_has(x, "groups:read")) want &= ~2;
    if ((want & 4) && (!x->j->wa_bot || !wa_has(x, "im:read"))) want &= ~4;
    if ((want & 8) && (!x->j->wa_bot || !wa_has(x, "mpim:read"))) want &= ~8;
    return want;
}

/* conversations.list and users.conversations: the channels the agent is in --
 * and, for users.conversations of someone else, that they are in too. */
static void m_channel_list(wa_ctx *x, int of_user) {
    uint64_t who = x->j->user_id;
    if (of_user && wa_user(x, "user", 1, &who) != 0) return;
    int want = wa_types(x);
    if (want < 0) return;
    unsigned lim = 0;
    uint64_t cur = 0;
    if (wa_limit(x, 100, 1000, &lim) != 0 || wa_cursor(x, 'c', &cur, NULL) != 0) return;
    int excl = x->j->wa_args ? ocd_webapi_arg_bool(x->j->wa_args, "exclude_archived", 0) : 0;
    if (excl < 0) { wa_fail(x, "invalid_arguments"); return; }
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db,
            "SELECT " WA_CHAN_COLS ", c.kind, (SELECT COUNT(*) FROM channel_members d WHERE d.channel_id=c.id),"
            " COALESCE((SELECT MIN(o.user_id) FROM channel_members o WHERE o.channel_id=c.id AND o.user_id<>?1),0)"
            " FROM channels c JOIN channel_members cm ON cm.channel_id=c.id AND cm.user_id=?1"
            " WHERE c.e2e=0 AND c.id > ?2"
            " AND ((c.kind='channel' AND ((c.is_public=1 AND (?3 & 1)) OR (c.is_public=0 AND (?3 & 2))))"
            "      OR (c.kind='dm' AND COALESCE(cm.closed,0)=0 AND"
            "          (((?3 & 4) AND (SELECT COUNT(*) FROM channel_members d WHERE d.channel_id=c.id) <= 2) OR"
            "           ((?3 & 8) AND (SELECT COUNT(*) FROM channel_members d WHERE d.channel_id=c.id) > 2))))"
            " AND (?4=0 OR c.archived_at_ms IS NULL)"
            " AND (?5=?1 OR EXISTS(SELECT 1 FROM channel_members o WHERE o.channel_id=c.id AND o.user_id=?5))"
            " ORDER BY c.id LIMIT ?6;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        wa_fail(x, "internal_error");
        return;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)x->j->user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)cur);
    sqlite3_bind_int(st, 3, want);
    sqlite3_bind_int(st, 4, excl);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)who);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)lim + 1);
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"channels\":[");
    unsigned n = 0;
    uint64_t last = 0;
    int more = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (n == lim) { more = 1; break; }
        if (n++) ocd_mcp_put(&x->b, ",");
        last = (uint64_t)sqlite3_column_int64(st, 0);
        if (strcmp(wa_col(st, 9), "dm") == 0)
            wa_put_dm(x, last, (uint64_t)sqlite3_column_int64(st, 3), sqlite3_column_int(st, 10),
                      (uint64_t)sqlite3_column_int64(st, 11));
        else wa_put_channel(x, st);
    }
    sqlite3_finalize(st);
    ocd_mcp_put(&x->b, "]");
    wa_close_page(x, more, 'c', last);
    snprintf(x->detail, sizeof x->detail, "count=%u", n);
}

static void m_conv_info(wa_ctx *x) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    sqlite3_stmt *st = NULL;
    if (c.pfx == 'D') {
        if (sqlite3_prepare_v2(x->db, "SELECT created_at_ms, COALESCE((SELECT MIN(o.user_id) FROM channel_members o"
                                      " WHERE o.channel_id=?1 AND o.user_id<>?2),0) FROM channels WHERE id=?1;", -1, &st, NULL) != SQLITE_OK ||
            (sqlite3_bind_int64(st, 1, (sqlite3_int64)c.id), sqlite3_bind_int64(st, 2, (sqlite3_int64)x->j->user_id),
             sqlite3_step(st)) != SQLITE_ROW) {
            sqlite3_finalize(st);
            wa_fail(x, "channel_not_found");
            return;
        }
        ocd_webapi_open(&x->b);
        ocd_mcp_put(&x->b, ",\"channel\":");
        wa_put_dm(x, c.id, (uint64_t)sqlite3_column_int64(st, 0), c.members, (uint64_t)sqlite3_column_int64(st, 1));
        ocd_webapi_close(&x->b);
        sqlite3_finalize(st);
        return;
    }
    if (sqlite3_prepare_v2(x->db, "SELECT " WA_CHAN_COLS " FROM channels c WHERE c.id=?1;", -1, &st, NULL) != SQLITE_OK ||
        (sqlite3_bind_int64(st, 1, (sqlite3_int64)c.id), sqlite3_step(st)) != SQLITE_ROW) {
        sqlite3_finalize(st);
        wa_fail(x, "channel_not_found");
        return;
    }
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"channel\":");
    wa_put_channel(x, st);
    ocd_webapi_close(&x->b);
    sqlite3_finalize(st);
}

static void m_conv_members(wa_ctx *x) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    unsigned lim = 0;
    uint64_t cur = 0;
    if (wa_limit(x, 100, 1000, &lim) != 0 || wa_cursor(x, 'm', &cur, NULL) != 0) return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db,
            "SELECT cm.user_id FROM channel_members cm JOIN users u ON u.id=cm.user_id"
            " WHERE cm.channel_id=?1 AND u.kind<>'visitor' AND cm.user_id > ?2 ORDER BY cm.user_id LIMIT ?3;",
            -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        wa_fail(x, "internal_error");
        return;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)c.id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)cur);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)lim + 1);
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"members\":[");
    unsigned n = 0;
    uint64_t last = 0;
    int more = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (n == lim) { more = 1; break; }
        last = (uint64_t)sqlite3_column_int64(st, 0);
        ocd_mcp_putf(&x->b, "%s\"U%llu\"", n++ ? "," : "", (unsigned long long)last);
    }
    sqlite3_finalize(st);
    ocd_mcp_put(&x->b, "]");
    wa_close_page(x, more, 'm', last);
    snprintf(x->detail, sizeof x->detail, "count=%u", n);
}

/* --- people ------------------------------------------------------------------ */

#define WA_USER_COLS \
    "u.id, " WA_HANDLE ", COALESCE(u.display_name,''), COALESCE(u.full_name,''), u.disabled, COALESCE(u.role,'member')," \
    " u.kind, COALESCE(u.timezone,''), COALESCE(u.tz_offset_min,0), COALESCE(u.title,''), COALESCE(u.phone,'')," \
    " COALESCE(u.pronouns,''), CASE WHEN u.status_expires_ms=0 OR u.status_expires_ms > ?9 THEN COALESCE(u.status_text,'') ELSE '' END," \
    " CASE WHEN u.status_expires_ms=0 OR u.status_expires_ms > ?9 THEN COALESCE(u.status_emoji,'') ELSE '' END," \
    " u.status_expires_ms, COALESCE(u.email,''), u.created_at_ms"

static void wa_put_profile(wa_ctx *x, sqlite3_stmt *st) {
    const char *full = wa_col(st, 3), *disp = wa_col(st, 2);
    const char *real = full[0] ? full : disp;
    ocd_mcp_put(&x->b, "{\"title\":");
    wa_put_col(&x->b, st, 9);
    ocd_mcp_put(&x->b, ",\"phone\":");
    wa_put_col(&x->b, st, 10);
    ocd_mcp_put(&x->b, ",\"pronouns\":");
    wa_put_col(&x->b, st, 11);
    ocd_mcp_put(&x->b, ",\"real_name\":");
    ocd_mcp_put_str(&x->b, real, strlen(real));
    ocd_mcp_put(&x->b, ",\"real_name_normalized\":");
    ocd_mcp_put_str(&x->b, real, strlen(real));
    ocd_mcp_put(&x->b, ",\"display_name\":");
    ocd_mcp_put_str(&x->b, disp, strlen(disp));
    ocd_mcp_put(&x->b, ",\"display_name_normalized\":");
    ocd_mcp_put_str(&x->b, disp, strlen(disp));
    ocd_mcp_put(&x->b, ",\"status_text\":");
    wa_put_col(&x->b, st, 12);
    ocd_mcp_put(&x->b, ",\"status_emoji\":");
    wa_put_col(&x->b, st, 13);
    uint64_t exp = (uint64_t)sqlite3_column_int64(st, 14);
    ocd_mcp_putf(&x->b, ",\"status_expiration\":%llu", (unsigned long long)(sqlite3_column_text(st, 12) &&
                 sqlite3_column_bytes(st, 12) ? exp / 1000u : 0));
    /* An address only to a token that may read addresses. */
    if (wa_has(x, "users:read.email")) {
        ocd_mcp_put(&x->b, ",\"email\":");
        wa_put_col(&x->b, st, 15);
    }
    ocd_mcp_put(&x->b, "}");
}

static void wa_put_user(wa_ctx *x, sqlite3_stmt *st, const char *team) {
    const char *role = wa_col(st, 5), *kind = wa_col(st, 6);
    const char *full = wa_col(st, 3), *disp = wa_col(st, 2);
    const char *real = full[0] ? full : disp;
    ocd_mcp_putf(&x->b, "{\"id\":\"U%lld\",\"team_id\":", (long long)sqlite3_column_int64(st, 0));
    ocd_mcp_put_str(&x->b, team, strlen(team));
    ocd_mcp_put(&x->b, ",\"name\":");
    wa_put_col(&x->b, st, 1);
    ocd_mcp_putf(&x->b, ",\"deleted\":%s,\"real_name\":", sqlite3_column_int(st, 4) ? "true" : "false");
    ocd_mcp_put_str(&x->b, real, strlen(real));
    ocd_mcp_put(&x->b, ",\"tz\":");
    wa_put_col(&x->b, st, 7);
    ocd_mcp_putf(&x->b, ",\"tz_offset\":%lld,\"is_admin\":%s,\"is_owner\":%s,\"is_bot\":%s,\"is_app_user\":false,"
                        "\"updated\":%lld,\"profile\":",
                 (long long)sqlite3_column_int64(st, 8) * 60,
                 !strcmp(role, "admin") || !strcmp(role, "owner") ? "true" : "false",
                 !strcmp(role, "owner") ? "true" : "false", strcmp(kind, "human") ? "true" : "false",
                 (long long)(sqlite3_column_int64(st, 16) / 1000));
    wa_put_profile(x, st);
    ocd_mcp_put(&x->b, "}");
}

/* A users query of WA_USER_COLS with ?9 the clock, ?1 bound by the caller. */
static sqlite3_stmt *wa_user_stmt(wa_ctx *x, const char *where) {
    char sql[2048];
    snprintf(sql, sizeof sql, "SELECT " WA_USER_COLS " FROM users u WHERE u.kind<>'visitor' AND u.is_system=0 AND %s;", where);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db, sql, -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); return NULL; }
    sqlite3_bind_int64(st, 9, (sqlite3_int64)dbw_now_ms());
    return st;
}

static void m_users_info(wa_ctx *x, int profile_only) {
    uint64_t uid = 0;
    if (wa_user(x, "user", profile_only, &uid) != 0) return;
    sqlite3_stmt *st = wa_user_stmt(x, "u.id=?1");
    if (!st) { wa_fail(x, "internal_error"); return; }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    if (sqlite3_step(st) != SQLITE_ROW) { sqlite3_finalize(st); wa_fail(x, "user_not_found"); return; }
    char team[80];
    ocd_dbw_team_id(x->db, team, sizeof team);
    ocd_webapi_open(&x->b);
    if (profile_only) { ocd_mcp_put(&x->b, ",\"profile\":"); wa_put_profile(x, st); }
    else { ocd_mcp_put(&x->b, ",\"user\":"); wa_put_user(x, st, team); }
    ocd_webapi_close(&x->b);
    sqlite3_finalize(st);
    snprintf(x->detail, sizeof x->detail, "user=%llu", (unsigned long long)uid);
}

/* An app's bot as the convention describes it: `bot` (B and the bot's user
 * number, as auth.test gives it), or, left out, the caller's own. Its icons
 * are its picture's address, which any token may read. */
static void m_bots_info(wa_ctx *x) {
    uint64_t uid = 0;
    int rc = x->j->wa_args ? ocd_webapi_arg_id(x->j->wa_args, "bot", 'B', &uid) : 1;
    if (rc < 0) { wa_fail(x, "bot_not_found"); return; }
    if (rc == 1) {
        if (!x->j->wa_bot) { wa_fail(x, "bot_not_found"); return; }
        uid = x->j->user_id;
    }
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db,
            "SELECT i.id, COALESCE(NULLIF(u.display_name,''), i.name), u.disabled OR i.uninstalled_at_ms<>0,"
            " i.updated_at_ms, COALESCE(u.avatar_attachment_id,0)"
            " FROM app_installs i JOIN users u ON u.id=i.bot_user_id WHERE i.bot_user_id=?1 AND u.kind='bot'"
            " ORDER BY i.uninstalled_at_ms=0 DESC, i.id DESC LIMIT 1;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        wa_fail(x, "internal_error");
        return;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    if (sqlite3_step(st) != SQLITE_ROW) { sqlite3_finalize(st); wa_fail(x, "bot_not_found"); return; }
    ocd_webapi_open(&x->b);
    ocd_mcp_putf(&x->b, ",\"bot\":{\"id\":\"B%llu\",\"deleted\":%s,\"name\":", (unsigned long long)uid,
                 sqlite3_column_int(st, 2) ? "true" : "false");
    wa_put_col(&x->b, st, 1);
    ocd_mcp_putf(&x->b, ",\"updated\":%lld,\"app_id\":\"A%lld\",\"user_id\":\"U%llu\",",
                 (long long)(sqlite3_column_int64(st, 3) / 1000), (long long)sqlite3_column_int64(st, 0), (unsigned long long)uid);
    wa_put_icons(x, (uint64_t)sqlite3_column_int64(st, 4));
    ocd_mcp_put(&x->b, "}");
    ocd_webapi_close(&x->b);
    sqlite3_finalize(st);
    snprintf(x->detail, sizeof x->detail, "bot=%llu", (unsigned long long)uid);
}

static void m_users_by_email(wa_ctx *x) {
    const char *e = wa_arg(x, "email", NULL);
    sqlite3_stmt *st = e && e[0] ? wa_user_stmt(x, "u.disabled=0 AND lower(u.email)=lower(?1)") : NULL;
    if (st) sqlite3_bind_text(st, 1, e, -1, SQLITE_STATIC);
    if (!st || sqlite3_step(st) != SQLITE_ROW) { sqlite3_finalize(st); wa_fail(x, "users_not_found"); return; }
    char team[80];
    ocd_dbw_team_id(x->db, team, sizeof team);
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"user\":");
    wa_put_user(x, st, team);
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "user=%lld", (long long)sqlite3_column_int64(st, 0));
    sqlite3_finalize(st);
}

static void m_users_list(wa_ctx *x) {
    unsigned lim = 0;
    uint64_t cur = 0;
    if (wa_limit(x, 200, 1000, &lim) != 0 || wa_cursor(x, 'u', &cur, NULL) != 0) return;
    sqlite3_stmt *st = wa_user_stmt(x, "u.id > ?1 ORDER BY u.id LIMIT ?2");
    if (!st) { wa_fail(x, "internal_error"); return; }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)cur);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)lim + 1);
    char team[80];
    ocd_dbw_team_id(x->db, team, sizeof team);
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"members\":[");
    unsigned n = 0;
    uint64_t last = 0;
    int more = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (n == lim) { more = 1; break; }
        if (n++) ocd_mcp_put(&x->b, ",");
        last = (uint64_t)sqlite3_column_int64(st, 0);
        wa_put_user(x, st, team);
    }
    sqlite3_finalize(st);
    ocd_mcp_putf(&x->b, "],\"cache_ts\":%llu", (unsigned long long)(dbw_now_ms() / 1000u));
    wa_close_page(x, more, 'u', last);
    snprintf(x->detail, sizeof x->detail, "count=%u", n);
}

/* users.getPresence: the person is found here; whether they are connected is
 * the event loop's to say, which writes the answer from this one. */
static void m_users_presence(wa_ctx *x) {
    uint64_t uid = 0;
    if (wa_user(x, "user", 1, &uid) != 0) return;
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"presence\":\"away\"");
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "user=%llu", (unsigned long long)uid);
}

/* --- user groups --------------------------------------------------------------- */

static void wa_put_group_users(wa_ctx *x, uint64_t gid) {
    sqlite3_stmt *st = NULL;
    ocd_mcp_put(&x->b, "[");
    if (sqlite3_prepare_v2(x->db, "SELECT user_id FROM user_group_members WHERE group_id=?1 ORDER BY user_id;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)gid);
        for (int n = 0; sqlite3_step(st) == SQLITE_ROW; n++)
            ocd_mcp_putf(&x->b, "%s\"U%lld\"", n ? "," : "", (long long)sqlite3_column_int64(st, 0));
    }
    sqlite3_finalize(st);
    ocd_mcp_put(&x->b, "]");
}

#define WA_GROUP_COLS \
    "g.id, g.handle, g.name, COALESCE(g.description,''), COALESCE(g.created_by,0), g.created_at_ms," \
    " (SELECT COUNT(*) FROM user_group_members gm WHERE gm.group_id=g.id), COALESCE(g.disabled_at_ms,0)"

static void wa_put_group(wa_ctx *x, sqlite3_stmt *st, const char *team, int with_users) {
    uint64_t gid = (uint64_t)sqlite3_column_int64(st, 0);
    ocd_mcp_putf(&x->b, "{\"id\":\"S%llu\",\"team_id\":", (unsigned long long)gid);
    ocd_mcp_put_str(&x->b, team, strlen(team));
    ocd_mcp_put(&x->b, ",\"is_usergroup\":true,\"name\":");
    wa_put_col(&x->b, st, 2);
    ocd_mcp_put(&x->b, ",\"description\":");
    wa_put_col(&x->b, st, 3);
    ocd_mcp_put(&x->b, ",\"handle\":");
    wa_put_col(&x->b, st, 1);
    long long by = (long long)sqlite3_column_int64(st, 4);
    ocd_mcp_putf(&x->b, ",\"date_create\":%lld,\"date_update\":%lld,\"date_delete\":%lld,\"created_by\":\"%s%lld\","
                        "\"user_count\":%lld",
                 (long long)(sqlite3_column_int64(st, 5) / 1000), (long long)(sqlite3_column_int64(st, 5) / 1000),
                 (long long)(sqlite3_column_int64(st, 7) / 1000), by ? "U" : "", by,
                 (long long)sqlite3_column_int64(st, 6));
    if (with_users) { ocd_mcp_put(&x->b, ",\"users\":"); wa_put_group_users(x, gid); }
    ocd_mcp_put(&x->b, "}");
}

static void m_ug_list(wa_ctx *x) {
    int users = x->j->wa_args ? ocd_webapi_arg_bool(x->j->wa_args, "include_users", 0) : 0;
    int dis = x->j->wa_args ? ocd_webapi_arg_bool(x->j->wa_args, "include_disabled", 0) : 0;
    if (users < 0 || dis < 0) { wa_fail(x, "invalid_arguments"); return; }
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db,
            "SELECT " WA_GROUP_COLS " FROM user_groups g WHERE (?1=1 OR g.disabled_at_ms IS NULL) ORDER BY g.id;",
            -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        wa_fail(x, "internal_error");
        return;
    }
    sqlite3_bind_int(st, 1, dis);
    char team[80];
    ocd_dbw_team_id(x->db, team, sizeof team);
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"usergroups\":[");
    unsigned n = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (n++) ocd_mcp_put(&x->b, ",");
        wa_put_group(x, st, team, users);
    }
    sqlite3_finalize(st);
    ocd_mcp_put(&x->b, "]");
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "count=%u", n);
}

/* A user group named by `usergroup` (`S3`): 0 with *gid, or -1 answered. */
static int wa_group(wa_ctx *x, uint64_t *gid, int *disabled) {
    uint64_t id = 0;
    int rc = x->j->wa_args ? ocd_webapi_arg_id(x->j->wa_args, "usergroup", 'S', &id) : 1;
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (rc == 0 && sqlite3_prepare_v2(x->db, "SELECT disabled_at_ms IS NOT NULL FROM user_groups WHERE id=?1;",
                                      -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        if (sqlite3_step(st) == SQLITE_ROW) { ok = 1; if (disabled) *disabled = sqlite3_column_int(st, 0); }
    }
    sqlite3_finalize(st);
    if (!ok) { wa_fail(x, "no_such_subteam"); return -1; }
    *gid = id;
    snprintf(x->detail, sizeof x->detail, "usergroup=%llu", (unsigned long long)id);
    return 0;
}

static void m_ug_users_list(wa_ctx *x) {
    uint64_t gid = 0;
    if (wa_group(x, &gid, NULL) != 0) return;
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"users\":");
    wa_put_group_users(x, gid);
    ocd_webapi_close(&x->b);
}

/* --- do not disturb ------------------------------------------------------------ */

/* Someone's do-not-disturb as the convention says it: their daily window, as
 * the next time it starts and ends, and a snooze, from the clock now. */
static void wa_put_dnd(wa_ctx *x, uint64_t uid, int full) {
    sqlite3_stmt *st = NULL;
    int on = 0, from = 0, to = 0, off = 0;
    uint64_t until = 0, now = dbw_now_ms();
    if (sqlite3_prepare_v2(x->db, "SELECT dnd_enabled, dnd_start_min, dnd_end_min, COALESCE(tz_offset_min,0), dnd_until_ms"
                                  " FROM users WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        if (sqlite3_step(st) == SQLITE_ROW) {
            on = sqlite3_column_int(st, 0);
            from = sqlite3_column_int(st, 1);
            to = sqlite3_column_int(st, 2);
            off = sqlite3_column_int(st, 3);
            until = (uint64_t)sqlite3_column_int64(st, 4);
        }
    }
    sqlite3_finalize(st);
    long long next_start = 0, next_end = 0;
    if (on) {
        /* Today's window in the person's local day, moved on a day once it has ended. */
        long long now_s = (long long)(now / 1000u), local = now_s + (long long)off * 60;
        long long day0 = local - (local % 86400) - (long long)off * 60;
        long long s = day0 + (long long)from * 60, e = day0 + (long long)to * 60;
        if (e <= s) e += 86400;
        if (e <= now_s) { s += 86400; e += 86400; }
        next_start = s;
        next_end = e;
    }
    ocd_mcp_putf(&x->b, "\"dnd_enabled\":%s,\"next_dnd_start_ts\":%lld,\"next_dnd_end_ts\":%lld",
                 on ? "true" : "false", next_start, next_end);
    if (full) {
        int snoozed = until > now;
        ocd_mcp_putf(&x->b, ",\"snooze_enabled\":%s", snoozed ? "true" : "false");
        if (snoozed)
            ocd_mcp_putf(&x->b, ",\"snooze_endtime\":%llu,\"snooze_remaining\":%llu", (unsigned long long)(until / 1000u),
                         (unsigned long long)((until - now) / 1000u));
    }
}

static void m_dnd_info(wa_ctx *x) {
    uint64_t uid = 0;
    if (wa_user(x, "user", 1, &uid) != 0) return;
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",");
    wa_put_dnd(x, uid, 1);
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "user=%llu", (unsigned long long)uid);
}

static void m_dnd_team(wa_ctx *x) {
    const char *list = wa_arg(x, "users", NULL);
    if (!list || !list[0]) { wa_fail(x, "invalid_arguments"); return; }
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"users\":{");
    int n = 0;
    for (const char *p = list; *p;) {
        const char *e = strchr(p, ',');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        uint64_t uid = 0;
        sqlite3_stmt *st = NULL;
        int ok = ocd_webapi_id(p, l, 'U', &uid) == 0 &&
                 sqlite3_prepare_v2(x->db, "SELECT 1 FROM users WHERE id=?1 AND kind<>'visitor' AND is_system=0;", -1, &st, NULL) == SQLITE_OK &&
                 (sqlite3_bind_int64(st, 1, (sqlite3_int64)uid), sqlite3_step(st)) == SQLITE_ROW;
        sqlite3_finalize(st);
        if (ok) {
            ocd_mcp_putf(&x->b, "%s\"U%llu\":{", n++ ? "," : "", (unsigned long long)uid);
            wa_put_dnd(x, uid, 0);
            ocd_mcp_put(&x->b, "}");
        }
        p += l + (e ? 1 : 0);
        if (n >= 50) break;
    }
    ocd_mcp_put(&x->b, "}");
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "count=%d", n);
}

/* --- the workspace -------------------------------------------------------------- */

static void m_team_info(wa_ctx *x) {
    char team[80];
    ocd_dbw_team_id(x->db, team, sizeof team);
    const char *ws = ocd_config_get()->workspace_name;
    const char *base = x->j->wa_base ? x->j->wa_base : "";
    const char *host = strncmp(base, "https://", 8) == 0 ? base + 8 : base;
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"team\":{\"id\":");
    ocd_mcp_put_str(&x->b, team, strlen(team));
    ocd_mcp_put(&x->b, ",\"name\":");
    ocd_mcp_put_str(&x->b, ws && ws[0] ? ws : host, strlen(ws && ws[0] ? ws : host));
    ocd_mcp_put(&x->b, ",\"domain\":");
    ocd_mcp_put_str(&x->b, host, strlen(host));
    ocd_mcp_put(&x->b, ",\"email_domain\":\"\",\"icon\":{\"image_default\":true}}");
    ocd_webapi_close(&x->b);
}

static void m_emoji_list(wa_ctx *x) {
    sqlite3_stmt *st = NULL;
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"emoji\":{");
    int n = 0;
    const char *base = x->j->wa_base ? x->j->wa_base : "";
    if (sqlite3_prepare_v2(x->db, "SELECT name, attachment_id FROM custom_emoji ORDER BY name;", -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            char url[400];
            snprintf(url, sizeof url, "%s" OCD_WEBAPI_FILE_PATH "F%lld", base, (long long)sqlite3_column_int64(st, 1));
            if (n++) ocd_mcp_put(&x->b, ",");
            wa_put_col(&x->b, st, 0);
            ocd_mcp_put(&x->b, ":");
            ocd_mcp_put_str(&x->b, url, strlen(url));
        }
    }
    sqlite3_finalize(st);
    st = NULL;
    /* An old name answers for the emoji it was renamed to. */
    if (sqlite3_prepare_v2(x->db, "SELECT alias, name FROM custom_emoji_aliases ORDER BY alias;", -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            char a[200];
            snprintf(a, sizeof a, "alias:%s", wa_col(st, 1));
            if (n++) ocd_mcp_put(&x->b, ",");
            wa_put_col(&x->b, st, 0);
            ocd_mcp_put(&x->b, ":");
            ocd_mcp_put_str(&x->b, a, strlen(a));
        }
    }
    sqlite3_finalize(st);
    ocd_mcp_put(&x->b, "}");
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "count=%d", n);
}

/* --- reactions, pins, bookmarks: what is on a channel's messages ------------------- */

/* The message `timestamp` (or `ts`) names in the channel argument: 0 with *mid,
 * or -1 answered. */
static int wa_channel_message(wa_ctx *x, wa_chan *c, const char *arg, uint64_t *mid) {
    if (wa_channel(x, "channel", c) != 0) return -1;
    size_t n = 0;
    const char *ts = wa_arg(x, arg, &n);
    if (!ts || wa_message_of(x, c->id, ts, n, mid, NULL) != 0) { wa_fail(x, "message_not_found"); return -1; }
    snprintf(x->detail, sizeof x->detail, "message=%llu", (unsigned long long)*mid);
    return 0;
}

static sqlite3_stmt *wa_one_message(wa_ctx *x, uint64_t mid) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db, "SELECT " WA_MSG_COLS WA_MSG_FROM " WHERE m.id=?1 AND" WA_MSG_VISIBLE("?2") ";",
                           -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return NULL;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)x->j->user_id);
    if (sqlite3_step(st) != SQLITE_ROW) { sqlite3_finalize(st); return NULL; }
    return st;
}

static void m_reactions_get(wa_ctx *x) {
    wa_chan c;
    uint64_t mid = 0;
    if (wa_channel_message(x, &c, "timestamp", &mid) != 0) return;
    sqlite3_stmt *st = wa_one_message(x, mid);
    if (!st) { wa_fail(x, "message_not_found"); return; }
    ocd_webapi_open(&x->b);
    ocd_mcp_putf(&x->b, ",\"type\":\"message\",\"channel\":\"C%llu\",\"message\":", (unsigned long long)c.id);
    wa_put_message(x, st);
    sqlite3_finalize(st);
    ocd_webapi_close(&x->b);
}

/* reactions.list: the messages someone reacted to, in channels the agent is
 * in and may read, newest reaction first. */
static void m_reactions_list(wa_ctx *x) {
    uint64_t uid = 0;
    if (wa_user(x, "user", 1, &uid) != 0) return;
    unsigned lim = 0;
    uint64_t cur = 0;
    if (wa_limit(x, 100, 1000, &lim) != 0 || wa_cursor(x, 'x', &cur, NULL) != 0) return;
    int pub = wa_has(x, "channels:history"), priv = wa_has(x, "groups:history");
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db,
            "SELECT " WA_MSG_COLS WA_MSG_FROM " JOIN channels c ON c.id=m.channel_id"
            " JOIN channel_members cm ON cm.channel_id=c.id AND cm.user_id=?2"
            " WHERE m.id IN (SELECT message_id FROM reactions WHERE user_id=?1) AND c.kind='channel' AND c.e2e=0"
            " AND ((c.is_public=1 AND ?3) OR (c.is_public=0 AND ?4)) AND (?5=0 OR m.id < ?5) AND" WA_MSG_VISIBLE("?2")
            " ORDER BY m.id DESC LIMIT ?6;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        wa_fail(x, "internal_error");
        return;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)x->j->user_id);
    sqlite3_bind_int(st, 3, pub);
    sqlite3_bind_int(st, 4, priv);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)cur);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)lim + 1);
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"items\":[");
    unsigned n = 0;
    uint64_t last = 0;
    int more = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (n == lim) { more = 1; break; }
        last = (uint64_t)sqlite3_column_int64(st, 0);
        ocd_mcp_putf(&x->b, "%s{\"type\":\"message\",\"channel\":\"C%lld\",\"message\":", n++ ? "," : "",
                     (long long)sqlite3_column_int64(st, 1));
        wa_put_message(x, st);
        ocd_mcp_put(&x->b, "}");
    }
    sqlite3_finalize(st);
    ocd_mcp_put(&x->b, "]");
    wa_close_page(x, more, 'x', last);
    snprintf(x->detail, sizeof x->detail, "user=%llu count=%u", (unsigned long long)uid, n);
}

static void m_pins_list(wa_ctx *x) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db,
            "SELECT " WA_MSG_COLS ", pn.created_at_ms, COALESCE(pn.pinned_by,0)" WA_MSG_FROM
            " JOIN pins pn ON pn.message_id=m.id WHERE pn.channel_id=?1 AND" WA_MSG_VISIBLE("?2")
            " ORDER BY pn.created_at_ms DESC;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        wa_fail(x, "internal_error");
        return;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)c.id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)x->j->user_id);
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"items\":[");
    unsigned n = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        ocd_mcp_putf(&x->b, "%s{\"type\":\"message\",\"channel\":\"C%llu\",\"created\":%lld,\"created_by\":\"U%lld\",\"message\":",
                     n++ ? "," : "", (unsigned long long)c.id, (long long)(sqlite3_column_int64(st, 12) / 1000),
                     (long long)sqlite3_column_int64(st, 13));
        wa_put_message(x, st);
        ocd_mcp_put(&x->b, "}");
    }
    sqlite3_finalize(st);
    ocd_mcp_put(&x->b, "]");
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "count=%u", n);
}

static void wa_put_bookmark(wa_ctx *x, sqlite3_stmt *st) {
    /* st: id, channel_id, title, address, position, created_by, created_at_ms */
    ocd_mcp_putf(&x->b, "{\"id\":\"Bk%lld\",\"channel_id\":\"C%lld\",\"title\":", (long long)sqlite3_column_int64(st, 0),
                 (long long)sqlite3_column_int64(st, 1));
    wa_put_col(&x->b, st, 2);
    ocd_mcp_put(&x->b, ",\"link\":");
    wa_put_col(&x->b, st, 3);
    ocd_mcp_putf(&x->b, ",\"type\":\"link\",\"rank\":\"%lld\",\"created_by\":\"U%lld\",\"date_created\":%lld}",
                 (long long)sqlite3_column_int64(st, 4), (long long)sqlite3_column_int64(st, 5),
                 (long long)(sqlite3_column_int64(st, 6) / 1000));
}

static void m_bookmarks_list(wa_ctx *x) {
    wa_chan c;
    if (wa_channel(x, "channel_id", &c) != 0) return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db, "SELECT id, channel_id, title, address, position, created_by, created_at_ms"
                                  " FROM channel_bookmarks WHERE channel_id=?1 ORDER BY position;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        wa_fail(x, "internal_error");
        return;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)c.id);
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"bookmarks\":[");
    unsigned n = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (n++) ocd_mcp_put(&x->b, ",");
        wa_put_bookmark(x, st);
    }
    sqlite3_finalize(st);
    ocd_mcp_put(&x->b, "]");
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "count=%u", n);
}

/* chat.scheduledMessages.list: the agent's own messages waiting to be sent. */
static void m_scheduled_list(wa_ctx *x) {
    uint64_t only = 0;
    if (wa_arg(x, "channel", NULL)) {
        wa_chan c;
        if (wa_channel(x, "channel", &c) != 0) return;
        only = c.id;
    }
    unsigned lim = 0;
    uint64_t cur = 0;
    if (wa_limit(x, 100, 1000, &lim) != 0 || wa_cursor(x, 's', &cur, NULL) != 0) return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db,
            "SELECT s.id, s.channel_id, s.send_at_ms, s.created_ms, s.body FROM scheduled_messages s"
            " JOIN channels c ON c.id=s.channel_id JOIN channel_members cm ON cm.channel_id=c.id AND cm.user_id=s.user_id"
            " WHERE s.user_id=?1 AND s.state='pending' AND c.kind='channel' AND c.e2e=0 AND (?2=0 OR s.channel_id=?2)"
            " AND s.id > ?3 ORDER BY s.id LIMIT ?4;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        wa_fail(x, "internal_error");
        return;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)x->j->user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)only);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)cur);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)lim + 1);
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"scheduled_messages\":[");
    unsigned n = 0;
    uint64_t last = 0;
    int more = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (n == lim) { more = 1; break; }
        last = (uint64_t)sqlite3_column_int64(st, 0);
        ocd_mcp_putf(&x->b, "%s{\"id\":\"Q%llu\",\"channel_id\":\"C%lld\",\"post_at\":%lld,\"date_created\":%lld,\"text\":",
                     n++ ? "," : "", (unsigned long long)last, (long long)sqlite3_column_int64(st, 1),
                     (long long)(sqlite3_column_int64(st, 2) / 1000), (long long)(sqlite3_column_int64(st, 3) / 1000));
        owh_sb t = { 0 };
        ocd_dbw_owh_text(x->db, &t, (uint64_t)sqlite3_column_int64(st, 1), wa_col(st, 4), strlen(wa_col(st, 4)));
        if (t.bad || !t.p) ocd_mcp_put(&x->b, "\"\"");
        else ocd_mcp_putn(&x->b, t.p, t.n);
        free(t.p);
        ocd_mcp_put(&x->b, "}");
    }
    sqlite3_finalize(st);
    ocd_mcp_put(&x->b, "]");
    wa_close_page(x, more, 's', last);
    snprintf(x->detail, sizeof x->detail, "count=%u", n);
}

/* --- search ------------------------------------------------------------------ */

/* search.messages: the clients' query (words, and from:, in:, has:, is:,
 * before:, after:, on:, during:) over the channels the agent is in and holds
 * the history scope for; by relevance or by time, paged by a cursor that
 * keeps its place while messages are posted. */
static void m_search(wa_ctx *x) {
    int pub = wa_has(x, "channels:history"), priv = wa_has(x, "groups:history");
    const char *q = wa_arg(x, "query", NULL);
    if (!q || !q[0]) { wa_fail(x, "no_query"); return; }
    oct_searchq sq;
    oct_searchq_parse(q, &sq);
    char fts[1024];
    int have_text = sq.text[0] && ocd_dbw_build_fts_query(x->db, sq.text, strlen(sq.text), fts, sizeof fts) != 0;
    if (!have_text && !sq.n_filters) { wa_fail(x, "no_query"); return; }
    /* `count` is the convention's name for the page's size; `limit` is taken too. */
    uint64_t lv = 0;
    int lrc = x->j->wa_args ? ocd_webapi_arg_u64(x->j->wa_args, "count", &lv) : 1;
    if (lrc == 1 && x->j->wa_args) lrc = ocd_webapi_arg_u64(x->j->wa_args, "limit", &lv);
    if (lrc < 0) { wa_fail(x, "invalid_limit"); return; }
    unsigned lim = lrc == 1 || !lv ? 20 : lv > 50 ? 50 : (unsigned)lv;
    const char *sort = wa_arg(x, "sort", NULL), *dir = wa_arg(x, "sort_dir", NULL);
    int by_time = sort && !strcmp(sort, "timestamp");
    if (sort && !by_time && strcmp(sort, "score")) { wa_fail(x, "invalid_sort"); return; }
    if (dir && strcmp(dir, "asc") && strcmp(dir, "desc")) { wa_fail(x, "invalid_sort_dir"); return; }
    int asc = dir && !strcmp(dir, "asc");
    if (!have_text) by_time = 1;                     /* nothing ranks a search of filters alone */
    /* from: a member by handle, name, address or <@U42>; in: one of the
     * agent's channels by name or <#C7>. Either naming nobody finds nothing. */
    uint64_t from = 0, in = 0;
    int none = 0;
    if (sq.from[0]) {
        const char *h = sq.from[0] == '@' ? sq.from + 1 : sq.from;
        uint64_t id = 0;
        if (!strncmp(h, "<@", 2) && ocd_webapi_id(h + 2, strcspn(h + 2, ">|"), 'U', &id) == 0) from = id;
        else {
            sqlite3_stmt *u = NULL;
            if (sqlite3_prepare_v2(x->db, "SELECT id FROM users WHERE kind<>'visitor' AND (subject='local:'||?1"
                                          " OR lower(COALESCE(display_name,''))=lower(?1) OR lower(COALESCE(email,''))=lower(?1))"
                                          " ORDER BY id LIMIT 1;", -1, &u, NULL) == SQLITE_OK) {
                sqlite3_bind_text(u, 1, h, -1, SQLITE_STATIC);
                if (sqlite3_step(u) == SQLITE_ROW) from = (uint64_t)sqlite3_column_int64(u, 0);
            }
            sqlite3_finalize(u);
        }
        if (!from) none = 1;
    }
    if (sq.in[0]) {
        const char *h = sq.in[0] == '#' ? sq.in + 1 : sq.in;
        uint64_t id = 0;
        if (!strncmp(h, "<#", 2) && ocd_webapi_id(h + 2, strcspn(h + 2, ">|"), 'C', &id) == 0) in = id;
        else {
            sqlite3_stmt *c = NULL;
            if (sqlite3_prepare_v2(x->db, "SELECT c.id FROM channels c JOIN channel_members cm ON cm.channel_id=c.id"
                                          " AND cm.user_id=?2 WHERE c.kind='channel' AND lower(c.name)=lower(?1);",
                                   -1, &c, NULL) == SQLITE_OK) {
                sqlite3_bind_text(c, 1, h, -1, SQLITE_STATIC);
                sqlite3_bind_int64(c, 2, (sqlite3_int64)x->j->user_id);
                if (sqlite3_step(c) == SQLITE_ROW) in = (uint64_t)sqlite3_column_int64(c, 0);
            }
            sqlite3_finalize(c);
        }
        if (!in) none = 1;
    }
    uint64_t after = sq.after[0] ? oct_day_start_ms(sq.after) : 0, before = sq.before[0] ? oct_day_end_ms(sq.before) : 0;
    /* The cursor: the last result's place in this order. */
    size_t cn = 0;
    const char *cs = wa_arg(x, "cursor", &cn);
    double crank = 0;
    uint64_t cid = 0;
    int has_cur = cs && cn && strcmp(cs, "*") != 0;
    if (has_cur && ocd_webapi_cursor_rank_read(cs, cn, &crank, &cid) != 0) { wa_fail(x, "invalid_cursor"); return; }
    const char *rank = by_time ? "0" : "CAST(ROUND(bm25(messages_fts) * 1000000.0) AS INTEGER)";
    char where[2600];
    int k = snprintf(where, sizeof where,
        " FROM %s messages m %s LEFT JOIN users u ON u.id=m.author_id LEFT JOIN messages p ON p.id=m.parent_id"
        " JOIN channels c ON c.id=m.channel_id JOIN channel_members cm ON cm.channel_id=c.id AND cm.user_id=?2"
        " WHERE c.kind='channel' AND c.e2e=0 AND ((c.is_public=1 AND ?3) OR (c.is_public=0 AND ?4)) AND" WA_MSG_VISIBLE("?2")
        " AND (?5=0 OR m.author_id=?5) AND (?6=0 OR m.channel_id=?6) AND (?7=0 OR m.created_at_ms >= ?7)"
        " AND (?8=0 OR m.created_at_ms <= ?8)%s",
        have_text ? "messages_fts JOIN" : "", have_text ? "ON m.id=messages_fts.rowid" : "",
        have_text ? " AND messages_fts MATCH ?1" : " AND ?1=?1");
    if (sq.has & OCT_SQ_HAS_FILE)
        k += snprintf(where + k, sizeof where - (size_t)k, " AND EXISTS(SELECT 1 FROM attachments a WHERE a.message_id=m.id)");
    if (sq.has & OCT_SQ_HAS_IMAGE)
        k += snprintf(where + k, sizeof where - (size_t)k, " AND EXISTS(SELECT 1 FROM attachments a WHERE a.message_id=m.id AND a.mime LIKE 'image/%%')");
    if (sq.has & OCT_SQ_HAS_VIDEO)
        k += snprintf(where + k, sizeof where - (size_t)k, " AND EXISTS(SELECT 1 FROM attachments a WHERE a.message_id=m.id AND a.mime LIKE 'video/%%')");
    if (sq.has & OCT_SQ_HAS_LINK)
        k += snprintf(where + k, sizeof where - (size_t)k, " AND (CAST(m.body AS TEXT) LIKE '%%http://%%' OR CAST(m.body AS TEXT) LIKE '%%https://%%')");
    if (sq.has & OCT_SQ_HAS_REACTION)
        k += snprintf(where + k, sizeof where - (size_t)k, " AND EXISTS(SELECT 1 FROM reactions rx WHERE rx.message_id=m.id)");
    if (sq.has & OCT_SQ_HAS_PIN)
        k += snprintf(where + k, sizeof where - (size_t)k, " AND EXISTS(SELECT 1 FROM pins pn WHERE pn.message_id=m.id)");
    if (sq.has & OCT_SQ_IS_THREAD)
        k += snprintf(where + k, sizeof where - (size_t)k, " AND (m.parent_id IS NOT NULL OR EXISTS(SELECT 1 FROM messages tr"
                                                          " WHERE tr.parent_id=m.id AND tr.deleted_at_ms IS NULL))");
    if (sq.has & OCT_SQ_IS_SAVED)
        k += snprintf(where + k, sizeof where - (size_t)k, " AND EXISTS(SELECT 1 FROM saved_items sv WHERE sv.message_id=m.id AND sv.user_id=?2)");
    if (k <= 0 || (size_t)k >= sizeof where) { wa_fail(x, "internal_error"); return; }
    char sql[4096], csql[3000], pagebuf[200] = "";
    if (has_cur && by_time) snprintf(pagebuf, sizeof pagebuf, asc ? " AND m.id > ?10" : " AND m.id < ?10");
    else if (has_cur) snprintf(pagebuf, sizeof pagebuf, " AND (%s > ?9 OR (%s = ?9 AND m.id > ?10))", rank, rank);
    snprintf(sql, sizeof sql, "SELECT " WA_MSG_COLS ", %s, c.name, c.is_public%s%s ORDER BY %s LIMIT ?11;", rank, where,
             pagebuf, by_time ? (asc ? "m.id ASC" : "m.id DESC") : "12, m.id ASC");
    snprintf(csql, sizeof csql, "SELECT COUNT(*)%s;", where);
    long long total = 0;
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"query\":");
    ocd_mcp_put_str(&x->b, q, strlen(q));
    ocd_mcp_put(&x->b, ",\"messages\":{\"matches\":[");
    unsigned n = 0;
    int more = 0;
    double last_rank = 0;
    uint64_t last = 0;
    for (int pass = 0; pass < 2 && !none; pass++) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(x->db, pass ? csql : sql, -1, &st, NULL) != SQLITE_OK) {
            sqlite3_finalize(st);
            wa_fail(x, "internal_error");
            return;
        }
        sqlite3_bind_text(st, 1, have_text ? fts : "", -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)x->j->user_id);
        sqlite3_bind_int(st, 3, pub);
        sqlite3_bind_int(st, 4, priv);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)from);
        sqlite3_bind_int64(st, 6, (sqlite3_int64)in);
        sqlite3_bind_int64(st, 7, (sqlite3_int64)after);
        sqlite3_bind_int64(st, 8, (sqlite3_int64)before);
        if (!pass) {
            sqlite3_bind_double(st, 9, crank);
            sqlite3_bind_int64(st, 10, (sqlite3_int64)cid);
            sqlite3_bind_int64(st, 11, (sqlite3_int64)lim + 1);
            while (sqlite3_step(st) == SQLITE_ROW) {
                if (n == lim) { more = 1; break; }
                last = (uint64_t)sqlite3_column_int64(st, 0);
                last_rank = sqlite3_column_double(st, 12);
                ocd_mcp_buf e = { 0 };
                const char *cname = wa_col(st, 13);
                ocd_mcp_putf(&e, ",\"channel\":{\"id\":\"C%lld\",\"name\":", (long long)sqlite3_column_int64(st, 1));
                ocd_mcp_put_str(&e, cname, strlen(cname));
                ocd_mcp_putf(&e, ",\"is_private\":%s},\"permalink\":", sqlite3_column_int(st, 14) ? "false" : "true");
                char url[400];
                snprintf(url, sizeof url, "%s/#/c/%lld/m/%llu", x->j->wa_base ? x->j->wa_base : "",
                         (long long)sqlite3_column_int64(st, 1), (unsigned long long)last);
                ocd_mcp_put_str(&e, url, strlen(url));
                if (n++) ocd_mcp_put(&x->b, ",");
                wa_put_message_ex(x, st, e.failed ? NULL : e.p);
                ocd_mcp_buf_free(&e);
            }
        } else if (sqlite3_step(st) == SQLITE_ROW) total = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    ocd_mcp_putf(&x->b, "],\"total\":%lld}", total);
    char cur[OCD_WEBAPI_CURSOR_MAX] = "";
    if (more) ocd_webapi_cursor_rank(cur, last_rank, last);
    ocd_webapi_close_cursor(&x->b, cur);
    /* What was found, never what was asked. */
    snprintf(x->detail, sizeof x->detail, "results=%u", n);
}

/* --- posting and changing ---------------------------------------------------- */

/* The wire's own error for an act, as the convention names it. */
static const char *wa_wire_error(const wa_ctx *x, uint16_t code) {
    ocd_webapi_method_id m = (ocd_webapi_method_id)x->j->wa_method;
    switch (code) {
    case OCW_ERR_NOT_A_MEMBER:        return "not_in_channel";
    case OCW_ERR_UNKNOWN_CHANNEL:     return "channel_not_found";
    case OCW_ERR_UNKNOWN_MESSAGE:     return m == OCD_WA_CHAT_UNSCHEDULE ? "invalid_scheduled_message_id"
                                           : m >= OCD_WA_TODO_ADD && m <= OCD_WA_TODO_DELETE ? "not_found" : "message_not_found";
    case OCW_ERR_CHANNEL_ARCHIVED:    return "is_archived";
    case OCW_ERR_EDIT_WINDOW_CLOSED:  return "edit_window_closed";
    case OCW_ERR_INVALID_MESSAGE:     return "no_text";
    case OCW_ERR_BODY_TOO_LARGE:      return "msg_too_long";
    case OCW_ERR_INVALID_REACTION:    return "invalid_name";
    case OCW_ERR_TOO_MANY_PINS:       return "too_many_pins";
    case OCW_ERR_CHANNEL_EXISTS:      return "name_taken";
    case OCW_ERR_INVALID_CHANNEL:     return "invalid_name";
    case OCW_ERR_MEMBER_VIA_GROUP:    return "member_via_usergroup";
    case OCW_ERR_GROUP_HANDLE_TAKEN:  return "name_already_exists";
    case OCW_ERR_UNKNOWN_GROUP:       return "no_such_subteam";
    case OCW_ERR_INVALID_GROUP:       return "invalid_arguments";
    case OCW_ERR_INVALID_BOOKMARK:    return "invalid_link";
    case OCW_ERR_SEND_RATE_LIMITED:   return "ratelimited";
    case OCW_ERR_POSTING_RESTRICTED:
    case OCW_ERR_DEMO_LIMIT:          return "restricted_action";
    case OCW_ERR_DM_REFUSED:          return "user_not_visible";
    case OCW_ERR_INVALID_REMINDER:    return "invalid_arguments";
    case OCW_ERR_TODO_FULL:           return "too_many_todos";
    case OCW_ERR_FORBIDDEN:
        if (m == OCD_WA_CONV_OPEN || m == OCD_WA_CHAT_POST) return "user_not_found";
        return m == OCD_WA_CHAT_UPDATE ? "cant_update_message" : m == OCD_WA_CHAT_DELETE ? "cant_delete_message"
                                                                                           : "permission_denied";
    default:                          return "internal_error";
    }
}

/* Run `jb`, the wire's job for the act, as the writer runs the wire's: its
 * results follow this answer, so the act fans out as it would from a client
 * once the HTTP connection is answered. 0 done, or -1 answered with the
 * wire's refusal. Takes `jb`. */
static int wa_run(wa_ctx *x, ocd_job *jb, ocd_dbres **first) {
    if (!jb) { wa_fail(x, "internal_error"); return -1; }
    ocd_dbres *r = ocd_dbw_process_write(x->w, jb);
    ocd_job_free(jb);
    if (first) *first = r;
    if (!r) { wa_fail(x, "internal_error"); return -1; }
    ocd_dbres *t = x->chain;
    while (t && t->next) t = t->next;
    if (t) t->next = r; else x->chain = r;
    if (r->err_code) { wa_fail(x, wa_wire_error(x, r->err_code)); return -1; }
    return 0;
}

static ocd_job *wa_job(wa_ctx *x, int type, uint64_t channel) {
    ocd_job *jb = ocd_job_new(type, x->j->conn_id);
    if (jb) { jb->user_id = x->j->user_id; jb->channel_id = channel; }
    return jb;
}

/* The text of a post: the body the content check passed (the event loop puts
 * it there), else the `text` argument. */
/* `blocks`, read as the daemon reads Block Kit. 0 when absent; 1 with `*json`
 * (heap, NULL for an empty list) and `*form`, its text form with no last
 * newline (heap, "" for none); -1 answered invalid_blocks, saying where. */
static int wa_blocks(wa_ctx *x, char **json, char **form) {
    *json = *form = NULL;
    size_t n = 0;
    const char *s = wa_arg(x, "blocks", &n);
    if (!s) return 0;
    oct_bk_doc d;
    char err[300];
    if (oct_blocks_parse(s, n, OCT_BK_SURFACE_MESSAGE, 1, &d, err, sizeof err) != 0) {
        ocd_mcp_buf_free(&x->b);
        memset(&x->b, 0, sizeof x->b);
        ocd_mcp_put(&x->b, "{\"ok\":false,\"error\":\"invalid_blocks\",\"errors\":[");
        ocd_mcp_put_str(&x->b, err, strlen(err));
        ocd_mcp_put(&x->b, "]}");
        x->ok = 0;
        snprintf(x->detail, sizeof x->detail, "error=invalid_blocks");
        return -1;
    }
    *form = oct_blocks_text(&d);
    if (d.n) *json = strndup(s, n);
    oct_blocks_free(&d);
    if (!*form || (d.n && !*json)) { free(*json); free(*form); *json = *form = NULL; wa_fail(x, "internal_error"); return -1; }
    size_t fl = strlen(*form);
    while (fl && (*form)[fl - 1] == '\n') (*form)[--fl] = '\0';
    return 1;
}

static const char *wa_text(const wa_ctx *x, size_t *len) {
    if (x->j->body) { *len = x->j->body_len; return (const char *)x->j->body; }
    return wa_arg(x, "text", len);
}

/* `name` holding `<letters><digits>` with this prefix: 0 with *id, 1 absent, -1. */
static int wa_prefixed(const wa_ctx *x, const char *name, const char *prefix, uint64_t *id) {
    size_t n = 0, p = strlen(prefix);
    const char *s = wa_arg(x, name, &n);
    *id = 0;
    if (!s || !n) return 1;
    if (n <= p || n > p + 20 || memcmp(s, prefix, p) != 0) return -1;
    uint64_t v = 0;
    for (size_t i = p; i < n; i++) {
        if (s[i] < '0' || s[i] > '9' || v > (UINT64_MAX - 9u) / 10u) return -1;
        v = v * 10u + (uint64_t)(s[i] - '0');
    }
    if (!v) return -1;
    *id = v;
    return 0;
}

/* A message `name` (a ts) names in channel `ch`: 0 with *id (and *parent), or -1 answered. */
static int wa_ts_arg(wa_ctx *x, uint64_t ch, const char *name, uint64_t *id, uint64_t *parent) {
    size_t n = 0;
    const char *s = wa_arg(x, name, &n);
    if (!s || !n) { wa_fail(x, "invalid_arguments"); return -1; }
    if (wa_message_of(x, ch, s, n, id, parent) != 0) { wa_fail(x, "message_not_found"); return -1; }
    return 0;
}

static int wa_put_message_by_id(wa_ctx *x, uint64_t id) {
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(x->db, "SELECT " WA_MSG_COLS WA_MSG_FROM " WHERE m.id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        if (sqlite3_step(st) == SQLITE_ROW) { wa_put_message(x, st); ok = 1; }
    }
    sqlite3_finalize(st);
    if (!ok) ocd_mcp_put(&x->b, "{}");
    return ok;
}

static void wa_put_channel_by_id(wa_ctx *x, uint64_t id) {
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(x->db, "SELECT " WA_CHAN_COLS " FROM channels c WHERE c.id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        if (sqlite3_step(st) == SQLITE_ROW) { wa_put_channel(x, st); ok = 1; }
    }
    sqlite3_finalize(st);
    if (!ok) ocd_mcp_put(&x->b, "{}");
}

/* `{"ok":true,"channel":<conversation>}` */
static void wa_ok_channel(wa_ctx *x, uint64_t id) {
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"channel\":");
    wa_put_channel_by_id(x, id);
    ocd_webapi_close(&x->b);
}

static void wa_ok(wa_ctx *x) {
    ocd_webapi_open(&x->b);
    ocd_webapi_close(&x->b);
}

/* The digest of what a post asks for, under its Idempotency-Key: the same key
 * with another one is a conflict, not a replay. */
static void wa_request_digest(uint64_t thread, const char *text, size_t len, uint8_t out[OCD_SHA256_LEN]) {
    size_t n = 24 + len;
    char *buf = malloc(n);
    if (!buf) { memset(out, 0, OCD_SHA256_LEN); return; }
    int k = snprintf(buf, 24, "%llu\n", (unsigned long long)thread);
    if (len) memcpy(buf + k, text, len);
    if (ocd_sha256(buf, (size_t)k + len, out) != 0) memset(out, 0, OCD_SHA256_LEN);
    free(buf);
}

/* chat.postMessage: a message, or a reply with `thread_ts`, by the wire's SEND
 * or SEND_REPLY. An Idempotency-Key makes it one post however often it is
 * sent: the key, hashed with the token's id, is the wire's idempotency token. */
static int wa_dm_to(wa_ctx *x, wa_chan *c);

/* chat:write.customize (docs/details/APPS.md §7.3): the name and icon a bot
 * posts under, NULL each for its own. As in Slack, a value that is not one is
 * dropped and never refused: a name of control characters or none, an emoji
 * that is not a `:name:` shortcode, an address that is not https. The emoji
 * wins over the address. Without the scope, or for an agent, nothing. */
#define WA_FACE_NAME_MAX 80     /* bytes, cut at a character */
#define WA_FACE_URL_MAX  500    /* bytes */
static void wa_face(const wa_ctx *x, char **name, char **icon) {
    *name = *icon = NULL;
    if (!x->j->wa_bot || !wa_has(x, "chat:write.customize")) return;
    size_t n = 0;
    const char *v = wa_arg(x, "username", &n);
    while (v && n && *v == ' ') { v++; n--; }
    while (v && n && v[n - 1] == ' ') n--;
    int ok = v && n;
    for (size_t i = 0; ok && i < n; i++) ok = (unsigned char)v[i] >= 0x20 && v[i] != 0x7f;
    if (ok && (*name = strndup(v, n)) != NULL) (*name)[ocd_dbw_utf8_prefix_len(*name, WA_FACE_NAME_MAX)] = '\0';
    v = wa_arg(x, "icon_emoji", &n);
    if (v && n >= 3 && n <= OCW_EMOJI_NAME_MAX + 2 && v[0] == ':' && v[n - 1] == ':') {
        char e[OCW_EMOJI_NAME_MAX + 3];
        ok = 1;
        for (size_t i = 0; i < n; i++) {
            char c = v[i];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            if (i && i < n - 1)
                ok = ok && ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '+');
            e[i] = c;
        }
        e[n] = '\0';
        if (ok) *icon = strdup(e);
    }
    v = *icon ? NULL : wa_arg(x, "icon_url", &n);
    if (v && n > 8 && n <= WA_FACE_URL_MAX && strncmp(v, "https://", 8) == 0) {
        ok = 1;
        for (size_t i = 0; ok && i < n; i++)
            ok = (unsigned char)v[i] > 0x20 && v[i] != 0x7f && v[i] != '"' && v[i] != '\\' && v[i] != '<' && v[i] != '>';
        if (ok) *icon = strndup(v, n);
    }
}

static void m_post(wa_ctx *x) {
    wa_chan c;
    uint64_t to = 0;
    /* A person's id: the bot's DM with them, opened when there is none. */
    if (x->j->wa_bot && x->j->wa_args && ocd_webapi_arg_id(x->j->wa_args, "channel", 'U', &to) == 0) {
        if (wa_dm_to(x, &c) != 0) return;
    } else if (wa_channel(x, "channel", &c) != 0) return;
    size_t tl = 0;
    const char *text = wa_text(x, &tl);
    /* Blocks: their text form is the message's text when it gives none, as
     * the notification's and search's words. */
    char *bj = NULL, *bform = NULL;
    if (wa_blocks(x, &bj, &bform) < 0) return;
    if ((!text || !tl) && bform && bform[0]) { text = bform; tl = strlen(bform); }
    if (!text || !tl) { free(bj); free(bform); wa_fail(x, "no_text"); return; }
    if (tl > OCW_MAX_BODY_SIZE) { free(bj); free(bform); wa_fail(x, "msg_too_long"); return; }
    if (c.archived) { free(bj); free(bform); wa_fail(x, "is_archived"); return; }
    uint64_t root = 0, parent = 0;
    if (wa_arg(x, "thread_ts", NULL)) {
        if (wa_ts_arg(x, c.id, "thread_ts", &root, &parent) != 0) { free(bj); free(bform); wa_fail(x, "thread_not_found"); return; }
        if (parent) root = parent;                     /* a reply to a reply is to its thread */
    }
    int bc = x->j->wa_args ? ocd_webapi_arg_bool(x->j->wa_args, "reply_broadcast", 0) : 0;
    if (bc < 0) { free(bj); free(bform); wa_fail(x, "invalid_arguments"); return; }
    uint8_t digest[OCD_SHA256_LEN];
    wa_request_digest(root, text, tl, digest);
    ocd_job *jb = wa_job(x, root ? OCD_JOB_SEND_REPLY : OCD_JOB_SEND, c.id);
    if (!jb || ocd_job_set_body(jb, text, tl) != 0) { free(bj); free(bform); ocd_job_free(jb); wa_fail(x, "internal_error"); return; }
    free(bform);
    text = NULL;                                      /* the job's now, and gone with it */
    jb->blocks = bj;
    jb->parent_id = root;
    jb->also_channel = (uint8_t)(root && bc);
    wa_face(x, &jb->author_name, &jb->author_icon);
    const char *key = x->j->wa_idem;
    if (key && key[0]) {
        uint8_t idem[OCD_SHA256_LEN];
        char seed[300];
        int sn = snprintf(seed, sizeof seed, "api:%llu:%s", (unsigned long long)x->j->token_id, key);
        if (sn < 0 || (size_t)sn >= sizeof seed || ocd_sha256(seed, (size_t)sn, idem) != 0) {
            ocd_job_free(jb);
            wa_fail(x, "internal_error");
            return;
        }
        memcpy(jb->idem, idem, OCD_IDEM_LEN);
        /* The same key with another request: refused, nothing posted. */
        sqlite3_stmt *st = NULL;
        int conflict = 0;
        if (sqlite3_prepare_v2(x->db, "SELECT request_digest FROM sent_messages WHERE channel_id=?1 AND idempotency_token=?2;",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)c.id);
            sqlite3_bind_blob(st, 2, idem, OCD_IDEM_LEN, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW)
                conflict = sqlite3_column_bytes(st, 0) != OCD_SHA256_LEN ||
                           memcmp(sqlite3_column_blob(st, 0), digest, OCD_SHA256_LEN) != 0;
        }
        sqlite3_finalize(st);
        if (conflict) { ocd_job_free(jb); wa_fail(x, "idempotency_conflict"); return; }
    } else if (ocd_rand_bytes(jb->idem, OCD_IDEM_LEN) != 0) {
        ocd_job_free(jb);
        wa_fail(x, "internal_error");
        return;
    }
    uint8_t idem[OCD_IDEM_LEN];
    memcpy(idem, jb->idem, OCD_IDEM_LEN);
    ocd_dbres *r = NULL;
    if (wa_run(x, jb, &r) != 0) return;
    if (!r->duplicate) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(x->db, "UPDATE sent_messages SET request_digest=?3 WHERE channel_id=?1 AND idempotency_token=?2;",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)c.id);
            sqlite3_bind_blob(st, 2, idem, OCD_IDEM_LEN, SQLITE_STATIC);
            sqlite3_bind_blob(st, 3, digest, OCD_SHA256_LEN, SQLITE_STATIC);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
    }
    ocd_webapi_open(&x->b);
    ocd_mcp_putf(&x->b, ",\"channel\":\"%c%llu\"", c.pfx, (unsigned long long)c.id);
    wa_put_ts(&x->b, "ts", r->server_time, r->message_id);
    ocd_mcp_put(&x->b, ",\"message\":");
    wa_put_message_by_id(x, r->message_id);
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "message=%llu%s", (unsigned long long)r->message_id, r->duplicate ? " replay" : "");
}

/* chat.meMessage: a /me message, stored as one a person sends (REQ-058)
 * and read back as `me_message`. Its answer is the convention's: the
 * conversation and the message's ts. */
static void m_me(wa_ctx *x) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    size_t tl = 0;
    const char *text = wa_text(x, &tl);
    if (!text || !tl) { wa_fail(x, "no_text"); return; }
    if (tl + 4 > OCW_MAX_BODY_SIZE) { wa_fail(x, "msg_too_long"); return; }
    if (c.archived) { wa_fail(x, "is_archived"); return; }
    char *body = malloc(tl + 4);
    if (!body) { wa_fail(x, "internal_error"); return; }
    memcpy(body, "/me ", 4);
    memcpy(body + 4, text, tl);
    ocd_job *jb = wa_job(x, OCD_JOB_SEND, c.id);
    int bad = !jb || ocd_job_set_body(jb, body, tl + 4) != 0 || ocd_rand_bytes(jb->idem, OCD_IDEM_LEN) != 0;
    free(body);
    if (bad) { ocd_job_free(jb); wa_fail(x, "internal_error"); return; }
    ocd_dbres *r = NULL;
    if (wa_run(x, jb, &r) != 0) return;
    ocd_webapi_open(&x->b);
    ocd_mcp_putf(&x->b, ",\"channel\":\"%c%llu\"", c.pfx, (unsigned long long)c.id);
    wa_put_ts(&x->b, "ts", r->server_time, r->message_id);
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "message=%llu", (unsigned long long)r->message_id);
}

/* chat.update and chat.delete: the wire's EDIT and DELETE, so the author and
 * the edit window are checked as for a person. */
static void m_update(wa_ctx *x, int del) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    uint64_t id = 0;
    if (wa_ts_arg(x, c.id, "ts", &id, NULL) != 0) return;
    size_t tl = 0;
    const char *text = del ? NULL : wa_text(x, &tl);
    /* `blocks` replaces the message's, `[]` takes them away; left out, they stay. */
    char *bj = NULL, *bform = NULL;
    int has_blocks = del ? 0 : wa_blocks(x, &bj, &bform);
    if (has_blocks < 0) return;
    if (!del && (!text || !tl) && bform && bform[0]) { text = bform; tl = strlen(bform); }
    if (!del && (!text || !tl)) { free(bj); free(bform); wa_fail(x, "no_text"); return; }
    if (tl > OCW_MAX_BODY_SIZE) { free(bj); free(bform); wa_fail(x, "msg_too_long"); return; }
    ocd_job *jb = wa_job(x, del ? OCD_JOB_DELETE : OCD_JOB_EDIT, c.id);
    if (jb) jb->message_id = id;
    if (jb && !del && ocd_job_set_body(jb, text, tl) != 0) { ocd_job_free(jb); jb = NULL; }
    if (jb && has_blocks) { jb->blocks_set = 1; jb->blocks = bj; bj = NULL; }
    free(bj);
    /* What it says now, for the answer: the job goes with the run. */
    char *said = text ? strndup(text, tl) : NULL;
    free(bform);
    text = said;
    ocd_dbres *r = NULL;
    if (wa_run(x, jb, &r) != 0) { free(said); return; }
    sqlite3_stmt *st = NULL;
    uint64_t at = 0;
    if (sqlite3_prepare_v2(x->db, "SELECT created_at_ms FROM messages WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        if (sqlite3_step(st) == SQLITE_ROW) at = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    ocd_webapi_open(&x->b);
    ocd_mcp_putf(&x->b, ",\"channel\":\"%c%llu\"", c.pfx, (unsigned long long)c.id);
    wa_put_ts(&x->b, "ts", at, id);
    if (!del) {
        ocd_mcp_put(&x->b, ",\"text\":");
        ocd_mcp_put_str(&x->b, text ? text : "", text ? tl : 0);
    }
    ocd_webapi_close(&x->b);
    free(said);
    snprintf(x->detail, sizeof x->detail, "message=%llu", (unsigned long long)id);
}

/* chat.scheduleMessage: `post_at` (unix seconds) through the wire's SCHEDULE. */
static void m_schedule(wa_ctx *x) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    size_t tl = 0;
    const char *text = wa_text(x, &tl);
    if (!text || !tl) { wa_fail(x, "no_text"); return; }
    if (tl > OCW_MAX_BODY_SIZE) { wa_fail(x, "msg_too_long"); return; }
    uint64_t at = 0;
    if (!x->j->wa_args || ocd_webapi_arg_u64(x->j->wa_args, "post_at", &at) != 0 || at > UINT64_MAX / 1000u) {
        wa_fail(x, "invalid_time");
        return;
    }
    if (at * 1000u <= dbw_now_ms()) { wa_fail(x, "time_in_past"); return; }
    uint64_t root = 0, parent = 0;
    if (wa_arg(x, "thread_ts", NULL)) {
        if (wa_ts_arg(x, c.id, "thread_ts", &root, &parent) != 0) { wa_fail(x, "thread_not_found"); return; }
        if (parent) root = parent;
    }
    ocd_job *jb = wa_job(x, OCD_JOB_SCHEDULE, c.id);
    if (jb) { jb->parent_id = root; jb->sched_at_ms = at * 1000u; }
    if (jb && ocd_job_set_body(jb, text, tl) != 0) { ocd_job_free(jb); jb = NULL; }
    ocd_dbres *r = NULL;
    if (wa_run(x, jb, &r) != 0) return;
    ocd_webapi_open(&x->b);
    ocd_mcp_putf(&x->b, ",\"channel\":\"C%llu\",\"scheduled_message_id\":\"Q%llu\",\"post_at\":%llu",
                 (unsigned long long)c.id, (unsigned long long)r->sched.id, (unsigned long long)at);
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "scheduled=%llu", (unsigned long long)r->sched.id);
}

/* chat.deleteScheduledMessage: the agent's own, in that channel. */
static void m_unschedule(wa_ctx *x) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    uint64_t id = 0;
    if (wa_prefixed(x, "scheduled_message_id", "Q", &id) != 0) { wa_fail(x, "invalid_scheduled_message_id"); return; }
    sqlite3_stmt *st = NULL;
    int mine = 0;
    if (sqlite3_prepare_v2(x->db, "SELECT 1 FROM scheduled_messages WHERE id=?1 AND channel_id=?2 AND user_id=?3"
                                  " AND state='pending';", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)c.id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)x->j->user_id);
        mine = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    if (!mine) { wa_fail(x, "invalid_scheduled_message_id"); return; }
    ocd_job *jb = wa_job(x, OCD_JOB_CANCEL_SCHEDULED, 0);
    if (jb) jb->message_id = id;
    if (wa_run(x, jb, NULL) != 0) return;
    wa_ok(x);
    snprintf(x->detail, sizeof x->detail, "scheduled=%llu", (unsigned long long)id);
}

/* reactions.add and .remove: `name` on the message `timestamp` names. */
static void m_react(wa_ctx *x, int add) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    uint64_t id = 0;
    if (wa_ts_arg(x, c.id, "timestamp", &id, NULL) != 0) return;
    size_t nl = 0;
    const char *name = wa_arg(x, "name", &nl);
    if (name && nl >= 2 && name[0] == ':' && name[nl - 1] == ':') { name++; nl -= 2; }
    if (!name || !nl || nl > 64) { wa_fail(x, "invalid_name"); return; }
    char emoji[65];
    memcpy(emoji, name, nl);
    emoji[nl] = '\0';
    sqlite3_stmt *st = NULL;
    int have = 0;
    if (sqlite3_prepare_v2(x->db, "SELECT 1 FROM reactions WHERE message_id=?1 AND user_id=?2 AND emoji=?3;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)x->j->user_id);
        sqlite3_bind_text(st, 3, emoji, -1, SQLITE_STATIC);
        have = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    if (add && have) { wa_fail(x, "already_reacted"); return; }
    if (!add && !have) { wa_fail(x, "no_reaction"); return; }
    ocd_job *jb = wa_job(x, OCD_JOB_REACT, c.id);
    if (jb) {
        jb->message_id = id;
        jb->react_op = add ? OCW_REACT_ADD : OCW_REACT_REMOVE;
        if (!(jb->emoji = strdup(emoji))) { ocd_job_free(jb); jb = NULL; }
    }
    if (wa_run(x, jb, NULL) != 0) return;
    wa_ok(x);
    snprintf(x->detail, sizeof x->detail, "message=%llu", (unsigned long long)id);
}

/* pins.add and .remove. */
static void m_pin(wa_ctx *x, int add) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    uint64_t id = 0;
    if (wa_ts_arg(x, c.id, "timestamp", &id, NULL) != 0) return;
    sqlite3_stmt *st = NULL;
    int have = 0;
    if (sqlite3_prepare_v2(x->db, "SELECT 1 FROM pins WHERE message_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        have = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    if (add && have) { wa_fail(x, "already_pinned"); return; }
    if (!add && !have) { wa_fail(x, "no_pin"); return; }
    ocd_job *jb = wa_job(x, OCD_JOB_PIN, c.id);
    if (jb) { jb->message_id = id; jb->pin_op = add ? OCW_PIN_ADD : OCW_PIN_REMOVE; }
    if (wa_run(x, jb, NULL) != 0) return;
    wa_ok(x);
    snprintf(x->detail, sizeof x->detail, "message=%llu", (unsigned long long)id);
}

static void wa_put_bookmark_by_id(wa_ctx *x, uint64_t id) {
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(x->db, "SELECT id, channel_id, title, address, position, created_by, created_at_ms"
                                  " FROM channel_bookmarks WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        if (sqlite3_step(st) == SQLITE_ROW) { wa_put_bookmark(x, st); ok = 1; }
    }
    sqlite3_finalize(st);
    if (!ok) ocd_mcp_put(&x->b, "{}");
}

/* bookmarks.add, .edit, .remove: the wire's SET_BOOKMARK and REMOVE_BOOKMARK.
 * A link is the only kind; an edit keeps what it does not name. */
static void m_bookmark(wa_ctx *x, int op) {
    wa_chan c;
    if (wa_channel(x, "channel_id", &c) != 0) return;
    uint64_t id = 0;
    if (op != 0 && wa_prefixed(x, "bookmark_id", "Bk", &id) != 0) { wa_fail(x, "invalid_bookmark_id"); return; }
    char title[OCW_MAX_BOOKMARK_TITLE * 4 + 1] = "", *link = NULL;
    if (id) {
        sqlite3_stmt *st = NULL;
        int found = 0;
        if (sqlite3_prepare_v2(x->db, "SELECT title, address FROM channel_bookmarks WHERE id=?1 AND channel_id=?2;",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)c.id);
            if (sqlite3_step(st) == SQLITE_ROW) {
                found = 1;
                snprintf(title, sizeof title, "%s", wa_col(st, 0));
                link = strdup(wa_col(st, 1));
            }
        }
        sqlite3_finalize(st);
        if (!found) { free(link); wa_fail(x, "not_found"); return; }
    }
    if (op == 2) {
        free(link);
        ocd_job *jb = wa_job(x, OCD_JOB_REMOVE_BOOKMARK, c.id);
        if (jb) jb->bm_id = id;
        if (wa_run(x, jb, NULL) != 0) return;
        wa_ok(x);
        snprintf(x->detail, sizeof x->detail, "bookmark=%llu", (unsigned long long)id);
        return;
    }
    const char *type = wa_arg(x, "type", NULL);
    if (op == 0 && type && strcmp(type, "link") != 0) { free(link); wa_fail(x, "invalid_type"); return; }
    size_t n = 0;
    const char *t = wa_arg(x, "title", &n);
    if (t) {
        if (n >= sizeof title) n = sizeof title - 1;   /* past its bound the wire refuses it */
        memcpy(title, t, n);
        title[n] = '\0';
    }
    const char *l = wa_arg(x, "link", &n);
    if (l) { free(link); link = strndup(l, n); }
    if (!link || !link[0]) { free(link); wa_fail(x, "invalid_link"); return; }
    if (!title[0]) { free(link); wa_fail(x, "invalid_title"); return; }
    ocd_job *jb = wa_job(x, OCD_JOB_SET_BOOKMARK, c.id);
    if (jb) {
        jb->bm_id = id;
        jb->bm_title = strdup(title);
        jb->bm_address = link;
        link = NULL;
        if (!jb->bm_title || !jb->bm_address) { ocd_job_free(jb); jb = NULL; }
    }
    free(link);
    if (wa_run(x, jb, NULL) != 0) return;
    if (!id) {
        /* The one just added: the writer is single, so the channel's newest. */
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(x->db, "SELECT MAX(id) FROM channel_bookmarks WHERE channel_id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)c.id);
            if (sqlite3_step(st) == SQLITE_ROW) id = (uint64_t)sqlite3_column_int64(st, 0);
        }
        sqlite3_finalize(st);
    }
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"bookmark\":");
    wa_put_bookmark_by_id(x, id);
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "bookmark=%llu", (unsigned long long)id);
}

static void wa_ok_group(wa_ctx *x, uint64_t gid) {
    sqlite3_stmt *st = NULL;
    char team[80];
    ocd_dbw_team_id(x->db, team, sizeof team);
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"usergroup\":");
    if (sqlite3_prepare_v2(x->db, "SELECT " WA_GROUP_COLS " FROM user_groups g WHERE g.id=?1;", -1, &st, NULL) == SQLITE_OK &&
        (sqlite3_bind_int64(st, 1, (sqlite3_int64)gid), sqlite3_step(st)) == SQLITE_ROW)
        wa_put_group(x, st, team, 1);
    else ocd_mcp_put(&x->b, "{}");
    sqlite3_finalize(st);
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "usergroup=%llu", (unsigned long long)gid);
}

/* `users`: a comma-separated list of people. Heap ids (count in *n), or NULL
 * answered; an empty list is an empty array when `empty` allows it. */
static uint64_t *wa_users(wa_ctx *x, size_t max, size_t *n, int empty) {
    size_t len = 0;
    const char *s = wa_arg(x, "users", &len);
    *n = 0;
    if (!s || !len) {
        if (empty) return calloc(1, sizeof(uint64_t));
        wa_fail(x, "no_user");
        return NULL;
    }
    uint64_t *ids = calloc(max ? max : 1, sizeof *ids);
    if (!ids) { wa_fail(x, "internal_error"); return NULL; }
    for (size_t i = 0; i < len;) {
        size_t e = i;
        while (e < len && s[e] != ',') e++;
        size_t a = i, b = e;
        while (a < b && s[a] == ' ') a++;
        while (b > a && s[b - 1] == ' ') b--;
        uint64_t id = 0;
        if (b > a) {
            if (ocd_webapi_id(s + a, b - a, 'U', &id) != 0) { free(ids); wa_fail(x, "user_not_found"); return NULL; }
            sqlite3_stmt *st = NULL;
            int ok = 0;
            if (sqlite3_prepare_v2(x->db, "SELECT 1 FROM users WHERE id=?1 AND kind<>'visitor' AND is_system=0;",
                                   -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
                ok = sqlite3_step(st) == SQLITE_ROW;
            }
            sqlite3_finalize(st);
            if (!ok) { free(ids); wa_fail(x, "user_not_found"); return NULL; }
            int dup = 0;
            for (size_t k = 0; k < *n; k++) dup |= ids[k] == id;
            if (!dup) {
                if (*n == max) { free(ids); wa_fail(x, "too_many_users"); return NULL; }
                ids[(*n)++] = id;
            }
        }
        i = e + 1;
    }
    if (!*n && !empty) { free(ids); wa_fail(x, "no_user"); return NULL; }
    return ids;
}

/* usergroups.create and .update: the wire's CREATE_GROUP and UPDATE_GROUP,
 * so who may manage groups is the wire's rule (REQ-307). */
static void m_ug_write(wa_ctx *x, int create) {
    uint64_t gid = 0;
    char *have[3] = { NULL, NULL, NULL };
    if (!create) {
        if (wa_group(x, &gid, NULL) != 0) return;
        ocd_group_row g;
        if (!ocd_dbw_load_group(x->db, gid, &g)) { wa_fail(x, "no_such_subteam"); return; }
        have[0] = strdup(g.handle); have[1] = strdup(g.name); have[2] = strdup(g.description);
        ocd_dbw_group_row_free(&g);
    }
    static const char *const ARGS[3] = { "handle", "name", "description" };
    char *v[3] = { NULL, NULL, NULL };
    for (int i = 0; i < 3; i++) {
        size_t n = 0;
        const char *s = wa_arg(x, ARGS[i], &n);
        v[i] = s ? strndup(s, n) : have[i] ? strdup(have[i]) : strdup("");
        free(have[i]);
    }
    if (!v[0] || !v[1] || !v[2]) { for (int i = 0; i < 3; i++) free(v[i]); wa_fail(x, "internal_error"); return; }
    if (create && !v[1][0]) { for (int i = 0; i < 3; i++) free(v[i]); wa_fail(x, "invalid_name"); return; }
    /* The convention's handle may be left out: the name, as a handle. */
    if (!v[0][0]) {
        free(v[0]);
        v[0] = strdup(v[1]);
        for (char *p = v[0]; p && *p; p++) *p = *p == ' ' ? '-' : (char)tolower((unsigned char)*p);
    }
    ocd_job *jb = wa_job(x, create ? OCD_JOB_CREATE_GROUP : OCD_JOB_UPDATE_GROUP, 0);
    if (jb) { jb->group_id = gid; jb->grp_handle = v[0]; jb->grp_name = v[1]; jb->grp_desc = v[2]; }
    else for (int i = 0; i < 3; i++) free(v[i]);
    ocd_dbres *r = NULL;
    if (wa_run(x, jb, &r) != 0) return;
    if (create) gid = r->n_groups ? r->groups[0].id : 0;
    wa_ok_group(x, gid);
}

/* usergroups.disable and .enable. A disabled group keeps its people and its
 * handle, and is mentioned by nobody until it is enabled again. */
static void m_ug_disable(wa_ctx *x, int disable) {
    uint64_t gid = 0;
    if (wa_group(x, &gid, NULL) != 0) return;
    ocd_job *jb = wa_job(x, OCD_JOB_UPDATE_GROUP, 0);
    if (!jb) { wa_fail(x, "internal_error"); return; }
    jb->group_id = gid;
    ocd_dbres *r = ocd_dbw_process_group_disable(x->db, jb, disable);
    ocd_job_free(jb);
    if (!r) { wa_fail(x, "internal_error"); return; }
    ocd_dbres *t = x->chain;
    while (t && t->next) t = t->next;
    if (t) t->next = r; else x->chain = r;
    if (r->err_code) { wa_fail(x, wa_wire_error(x, r->err_code)); return; }
    wa_ok_group(x, gid);
}

/* usergroups.users.update: the group's people become exactly `users`, by one
 * GROUP_ADD_MEMBERS that also names those to take out. */
static void m_ug_users_update(wa_ctx *x) {
    uint64_t gid = 0;
    if (wa_group(x, &gid, NULL) != 0) return;
    size_t n = 0, nhave = 0;
    uint64_t *want = wa_users(x, OCW_MAX_GROUP_MEMBERS, &n, 0);
    if (!want) return;
    uint64_t *have = ocd_dbw_ids_of(x->db, "SELECT user_id FROM user_group_members WHERE group_id=?1;", gid, &nhave);
    uint64_t *add = calloc(n + 1, sizeof *add), *rem = calloc(nhave + 1, sizeof *rem);
    size_t na = 0, nr = 0;
    if (!add || !rem) { free(want); free(have); free(add); free(rem); wa_fail(x, "internal_error"); return; }
    for (size_t i = 0; i < n; i++) {
        int in = 0;
        for (size_t k = 0; k < nhave; k++) in |= have[k] == want[i];
        if (!in) add[na++] = want[i];
    }
    for (size_t k = 0; k < nhave; k++) {
        int in = 0;
        for (size_t i = 0; i < n; i++) in |= have[k] == want[i];
        if (!in) rem[nr++] = have[k];
    }
    free(want);
    free(have);
    /* One change, as Slack's: those taken out and those put in together, so
     * one subteam_members_changed carries both. */
    int fail = 0;
    if (na || nr) {
        ocd_job *jb = wa_job(x, OCD_JOB_GROUP_ADD_MEMBERS, 0);
        if (jb) {
            jb->group_id = gid;
            jb->grp_uids = malloc((na ? na : 1) * sizeof *jb->grp_uids);
            jb->grp_rm_uids = malloc((nr ? nr : 1) * sizeof *jb->grp_rm_uids);
            if (!jb->grp_uids || !jb->grp_rm_uids) { ocd_job_free(jb); jb = NULL; }
            else {
                memcpy(jb->grp_uids, add, na * sizeof *add);
                jb->n_grp_uids = (uint16_t)na;
                memcpy(jb->grp_rm_uids, rem, nr * sizeof *rem);
                jb->n_grp_rm_uids = (uint16_t)nr;
            }
        }
        fail = wa_run(x, jb, NULL) != 0;
    }
    free(add);
    free(rem);
    if (!fail) wa_ok_group(x, gid);
}

/* conversations.invite: each of `users` by the wire's INVITE_CHANNEL. */
static void m_invite(wa_ctx *x) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    if (c.archived) { wa_fail(x, "is_archived"); return; }
    size_t n = 0;
    uint64_t *ids = wa_users(x, 1000, &n, 0);
    if (!ids) return;
    for (size_t i = 0; i < n; i++) {
        if (ids[i] == x->j->user_id) { free(ids); wa_fail(x, "cant_invite_self"); return; }
        if (ocd_dbw_is_member(x->db, c.id, ids[i])) { free(ids); wa_fail(x, "already_in_channel"); return; }
    }
    for (size_t i = 0; i < n; i++) {
        ocd_job *jb = wa_job(x, OCD_JOB_INVITE_CHANNEL, c.id);
        if (jb) jb->target_user_id = ids[i];
        if (wa_run(x, jb, NULL) != 0) { free(ids); return; }
    }
    free(ids);
    wa_ok_channel(x, c.id);
    snprintf(x->detail, sizeof x->detail, "users=%zu", n);
}

/* conversations.kick: `user`, by the wire's REMOVE_CHANNEL. */
static void m_kick(wa_ctx *x) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    uint64_t uid = 0;
    if (wa_user(x, "user", 0, &uid) != 0) return;
    if (uid == x->j->user_id) { wa_fail(x, "cant_kick_self"); return; }
    if (!ocd_dbw_is_member(x->db, c.id, uid)) { wa_fail(x, "not_in_channel"); return; }
    ocd_job *jb = wa_job(x, OCD_JOB_REMOVE_CHANNEL, c.id);
    if (jb) jb->target_user_id = uid;
    if (wa_run(x, jb, NULL) != 0) return;
    wa_ok(x);
    snprintf(x->detail, sizeof x->detail, "user=%llu", (unsigned long long)uid);
}

/* --- an app's bot's (docs/details/APPS.md §4) ---------------------------------- */

/* The DM of the bot and `ids` (n others): found, or opened by the wire's
 * OPEN_DM or OPEN_GROUP_DM, so a block or a closed door refuses it as it
 * would a person. 0 with *c (and *had 1 when it was there), or -1 answered. */
static int wa_open_dm(wa_ctx *x, const uint64_t *ids, size_t n, wa_chan *c, int *had) {
    memset(c, 0, sizeof *c);
    c->pfx = 'D';
    const char *need = n > 1 ? "mpim:write" : "im:write";
    if (!wa_has(x, need)) { wa_missing(x, need); return -1; }
    uint64_t all[OCW_MAX_GROUP_DM + 1];
    size_t k = 0;
    all[k++] = x->j->user_id;
    for (size_t i = 0; i < n; i++)
        if (ids[i] != x->j->user_id) all[k++] = ids[i];
    if (k < 2) { wa_fail(x, "cannot_dm_bot"); return -1; }   /* only itself */
    for (size_t a = 0; a < k; a++)
        for (size_t b = a + 1; b < k; b++)
            if (all[b] < all[a]) { uint64_t t = all[a]; all[a] = all[b]; all[b] = t; }
    char key[24 * (OCW_MAX_GROUP_DM + 1)];
    size_t at = 0;
    for (size_t i = 0; i < k; i++) at += (size_t)snprintf(key + at, sizeof key - at, "%s%llu", i ? "," : "", (unsigned long long)all[i]);
    sqlite3_stmt *st = NULL;
    uint64_t was = 0;
    if (sqlite3_prepare_v2(x->db, "SELECT id FROM channels WHERE kind='dm' AND dm_key=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) was = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    ocd_job *jb = wa_job(x, k > 2 ? OCD_JOB_OPEN_GROUP_DM : OCD_JOB_OPEN_DM, 0);
    if (jb && k > 2) {
        for (size_t i = 0; i < k; i++)
            if (all[i] != x->j->user_id) jb->group_uids[jb->n_group_uids++] = all[i];
    } else if (jb) jb->target_user_id = all[0] == x->j->user_id ? all[1] : all[0];
    ocd_dbres *r = NULL;
    if (wa_run(x, jb, &r) != 0) return -1;
    c->id = r->channel_id;
    c->members = (int)k;
    if (had) *had = was != 0 && was == c->id;
    snprintf(x->target, sizeof x->target, "D%llu", (unsigned long long)c->id);
    return 0;
}

/* `channel` naming a person (`U42`): the bot's DM with them. */
static int wa_dm_to(wa_ctx *x, wa_chan *c) {
    uint64_t uid = 0;
    if (wa_user(x, "channel", 0, &uid) != 0) return -1;
    return wa_open_dm(x, &uid, 1, c, NULL);
}

/* conversations.open: `users`, one to eight people; the same DM each time.
 * `channel` (a D id the bot is in) asks for that one again. */
static void m_conv_open(wa_ctx *x) {
    wa_chan c;
    int had = 0;
    uint64_t named = 0;
    if (x->j->wa_args && ocd_webapi_arg_id(x->j->wa_args, "channel", 'D', &named) == 0) {
        sqlite3_stmt *st = NULL;
        int ok = 0;
        if (sqlite3_prepare_v2(x->db, "SELECT 1 FROM channels c JOIN channel_members m ON m.channel_id=c.id AND m.user_id=?2"
                                      " WHERE c.id=?1 AND c.kind='dm' AND c.e2e=0;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)named);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)x->j->user_id);
            ok = sqlite3_step(st) == SQLITE_ROW;
        }
        sqlite3_finalize(st);
        if (!ok) { wa_fail(x, "channel_not_found"); return; }
        c.id = named;
        had = 1;
    } else {
        size_t n = 0;
        uint64_t *ids = wa_users(x, OCW_MAX_GROUP_DM, &n, 0);
        if (!ids) return;
        int rc = wa_open_dm(x, ids, n, &c, &had);
        free(ids);
        if (rc != 0) return;
    }
    sqlite3_stmt *st = NULL;
    long long created = 0;
    int members = 0;
    if (sqlite3_prepare_v2(x->db, "SELECT created_at_ms, (SELECT COUNT(*) FROM channel_members WHERE channel_id=?1)"
                                  " FROM channels WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)c.id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            created = (long long)(sqlite3_column_int64(st, 0) / 1000);
            members = sqlite3_column_int(st, 1);
        }
    }
    sqlite3_finalize(st);
    ocd_webapi_open(&x->b);
    if (had) ocd_mcp_put(&x->b, ",\"no_op\":true,\"already_open\":true");
    ocd_mcp_putf(&x->b, ",\"channel\":{\"id\":\"D%llu\",\"created\":%lld,\"is_im\":%s,\"is_mpim\":%s,\"is_open\":true}",
                 (unsigned long long)c.id, created, members > 2 ? "false" : "true", members > 2 ? "true" : "false");
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "dm=%llu members=%d%s", (unsigned long long)c.id, members, had ? " again" : "");
}

/* conversations.close: the bot's DM leaves its list, by the wire's SET_CLOSED. */
static void m_conv_close(wa_ctx *x) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    if (c.pfx != 'D') { wa_fail(x, "method_not_supported_for_channel_type"); return; }
    ocd_job *jb = wa_job(x, OCD_JOB_SET_CLOSED, c.id);
    if (jb) jb->conv_close = 1;
    if (wa_run(x, jb, NULL) != 0) return;
    wa_ok(x);
}

/* conversations.join: a public channel, by the wire's JOIN_CHANNEL. */
static void m_conv_join(wa_ctx *x) {
    if (!wa_has(x, "channels:join")) { wa_missing(x, "channels:join"); return; }
    uint64_t id = 0;
    int rc = x->j->wa_args ? ocd_webapi_arg_id(x->j->wa_args, "channel", 'C', &id) : 1;
    sqlite3_stmt *st = NULL;
    int found = 0, pub = 0, archived = 0, member = 0;
    char name[160] = "";
    if (rc == 0 && sqlite3_prepare_v2(x->db,
            "SELECT c.is_public, c.archived_at_ms IS NOT NULL, COALESCE(c.name,''),"
            " EXISTS(SELECT 1 FROM channel_members m WHERE m.channel_id=c.id AND m.user_id=?2)"
            " FROM channels c WHERE c.id=?1 AND c.kind='channel' AND c.e2e=0;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)x->j->user_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            pub = sqlite3_column_int(st, 0);
            archived = sqlite3_column_int(st, 1);
            snprintf(name, sizeof name, "%s", wa_col(st, 2));
            member = sqlite3_column_int(st, 3);
            found = pub || member;            /* a private one it is not in is not there */
        }
    }
    sqlite3_finalize(st);
    if (!found) { wa_fail(x, "channel_not_found"); return; }
    snprintf(x->target, sizeof x->target, "#%s", name);
    if (!pub) { wa_fail(x, "method_not_supported_for_channel_type"); return; }
    if (archived) { wa_fail(x, "is_archived"); return; }
    if (!member && wa_run(x, wa_job(x, OCD_JOB_JOIN_CHANNEL, id), NULL) != 0) return;
    ocd_webapi_open(&x->b);
    if (member) ocd_mcp_put(&x->b, ",\"warning\":\"already_in_channel\"");
    ocd_mcp_put(&x->b, ",\"channel\":");
    wa_put_channel_by_id(x, id);
    ocd_webapi_close(&x->b);
}

/* conversations.create: `name`, public unless `is_private`, by the wire's
 * CREATE_CHANNEL; the bot is in it and manages it. */
static void m_conv_create(wa_ctx *x) {
    size_t n = 0;
    const char *name = wa_arg(x, "name", &n);
    if (!name || !n) { wa_fail(x, "invalid_name_required"); return; }
    if (n > OCW_MAX_CHANNEL_NAME) { wa_fail(x, "invalid_name_maxlength"); return; }
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)name[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch >= 0x80)) {
            wa_fail(x, "invalid_name_specials");
            return;
        }
    }
    int priv = x->j->wa_args ? ocd_webapi_arg_bool(x->j->wa_args, "is_private", 0) : 0;
    if (priv < 0) { wa_fail(x, "invalid_arguments"); return; }
    const char *need = priv ? "groups:write" : "channels:manage";
    if (!wa_has(x, need)) { wa_missing(x, need); return; }
    ocd_job *jb = wa_job(x, OCD_JOB_CREATE_CHANNEL, 0);
    if (jb && !(jb->ch_name = strndup(name, n))) { ocd_job_free(jb); jb = NULL; }
    if (jb) jb->ch_is_public = (uint8_t)!priv;
    ocd_dbres *r = NULL;
    if (wa_run(x, jb, &r) != 0) return;
    snprintf(x->target, sizeof x->target, "#%.*s", (int)n, name);
    wa_ok_channel(x, r->channel_id);
}

/* chat.postEphemeral: a message `user` alone sees, in a conversation the
 * two share, never stored; gone when their client reloads. The loop sends it
 * to their connections (OCD_RES_EPHEMERAL); one with none sees nothing. */
static void m_ephemeral(wa_ctx *x) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    uint64_t uid = 0;
    if (wa_user(x, "user", 0, &uid) != 0) return;
    if (!ocd_dbw_is_member(x->db, c.id, uid)) { wa_fail(x, "user_not_in_channel"); return; }
    size_t tl = 0;
    const char *text = wa_text(x, &tl);
    char *bj = NULL, *bform = NULL;
    if (wa_blocks(x, &bj, &bform) < 0) return;
    if ((!text || !tl) && bform && bform[0]) { text = bform; tl = strlen(bform); }
    /* Its text and blocks travel in one frame: together, a message's size. */
    if (!text || !tl) { free(bj); free(bform); wa_fail(x, "no_text"); return; }
    if (tl + (bj ? strlen(bj) : 0) > OCW_MAX_BODY_SIZE) { free(bj); free(bform); wa_fail(x, "msg_too_long"); return; }
    if (c.archived) { free(bj); free(bform); wa_fail(x, "is_archived"); return; }
    uint64_t root = 0, parent = 0;
    if (wa_arg(x, "thread_ts", NULL)) {
        if (wa_ts_arg(x, c.id, "thread_ts", &root, &parent) != 0) { free(bj); free(bform); wa_fail(x, "thread_not_found"); return; }
        if (parent) root = parent;
    }
    ocd_dbres *r = calloc(1, sizeof *r);
    uint64_t eid = 0;
    if (!r || ocd_rand_bytes(&eid, sizeof eid) != 0 || !(r->body = malloc(tl))) {
        free(bj); free(bform); ocd_dbres_free(r); wa_fail(x, "internal_error"); return;
    }
    eid >>= 12;                                       /* a ts's fraction holds it */
    memcpy(r->body, text, tl);
    r->body_len = tl;
    r->blocks = bj;
    free(bform);
    wa_face(x, &r->author_name, &r->author_icon);
    r->type = OCD_RES_EPHEMERAL;
    r->user_id = uid;
    r->channel_id = c.id;
    r->author_id = x->j->user_id;
    r->server_time = dbw_now_ms();
    r->parent_id = root;
    r->message_id = eid;
    ocd_webapi_open(&x->b);
    wa_put_ts(&x->b, "message_ts", r->server_time, eid);
    ocd_webapi_close(&x->b);
    ocd_dbres *t = x->chain;
    while (t && t->next) t = t->next;
    if (t) t->next = r; else x->chain = r;
    snprintf(x->detail, sizeof x->detail, "to=%llu", (unsigned long long)uid);
}

static void m_leave(wa_ctx *x) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    if (c.id == OCD_DEFAULT_CHANNEL) { wa_fail(x, "cant_leave_general"); return; }
    if (wa_run(x, wa_job(x, OCD_JOB_LEAVE_CHANNEL, c.id), NULL) != 0) return;
    wa_ok(x);
}

/* rename, archive, unarchive, setTopic, setPurpose: the wire's UPDATE_CHANNEL,
 * whose rules say who may (REQ-034/035). */
static void m_conv_update(wa_ctx *x, uint8_t op, const char *arg) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    if (op == OCW_CHUP_ARCHIVE && c.archived) { wa_fail(x, "already_archived"); return; }
    if (op == OCW_CHUP_UNARCHIVE && !c.archived) { wa_fail(x, "not_archived"); return; }
    if (op == OCW_CHUP_ARCHIVE && c.id == OCD_DEFAULT_CHANNEL) { wa_fail(x, "cant_archive_general"); return; }
    size_t n = 0;
    const char *v = arg ? wa_arg(x, arg, &n) : "";
    if (!v) { wa_fail(x, op == OCW_CHUP_RENAME ? "invalid_name" : "invalid_arguments"); return; }
    ocd_job *jb = wa_job(x, OCD_JOB_UPDATE_CHANNEL, c.id);
    if (jb) {
        jb->chup_op = op;
        if (!(jb->ch_name = strndup(v, n))) { ocd_job_free(jb); jb = NULL; }
    }
    if (wa_run(x, jb, NULL) != 0) return;
    if (op == OCW_CHUP_ARCHIVE || op == OCW_CHUP_UNARCHIVE) { wa_ok(x); return; }
    if (op == OCW_CHUP_TOPIC || op == OCW_CHUP_DESCRIPTION) {
        ocd_webapi_open(&x->b);
        ocd_mcp_put(&x->b, ",\"channel\":");
        wa_put_channel_by_id(x, c.id);
        ocd_webapi_close(&x->b);
        return;
    }
    wa_ok_channel(x, c.id);
}

/* conversations.mark: the agent's read cursor, by the wire's SET_READ_CURSOR. */
static void m_mark(wa_ctx *x) {
    wa_chan c;
    if (wa_channel(x, "channel", &c) != 0) return;
    uint64_t id = 0;
    if (wa_ts_arg(x, c.id, "ts", &id, NULL) != 0) return;
    ocd_job *jb = wa_job(x, OCD_JOB_SET_READ_CURSOR, c.id);
    if (jb) jb->message_id = id;
    if (wa_run(x, jb, NULL) != 0) return;
    wa_ok(x);
}

/* --- the methods ------------------------------------------------------------ */

/* auth.test: who the token is, and where. */
static void m_auth_test(wa_ctx *x) {
    sqlite3_stmt *st = NULL;
    char team[80];
    ocd_dbw_team_id(x->db, team, sizeof team);
    const char *ws = ocd_config_get()->workspace_name;
    if (sqlite3_prepare_v2(x->db, "SELECT " WA_HANDLE " FROM users u WHERE u.id=?1;", -1, &st, NULL) != SQLITE_OK ||
        (sqlite3_bind_int64(st, 1, (sqlite3_int64)x->j->user_id), sqlite3_step(st)) != SQLITE_ROW) {
        sqlite3_finalize(st);
        wa_fail(x, "invalid_auth");
        return;
    }
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"url\":");
    char url[320];
    snprintf(url, sizeof url, "%s/", x->j->wa_base ? x->j->wa_base : "");
    ocd_mcp_put_str(&x->b, url, strlen(url));
    ocd_mcp_put(&x->b, ",\"team\":");
    ocd_mcp_put_str(&x->b, ws ? ws : "", ws ? strlen(ws) : 0);
    ocd_mcp_put(&x->b, ",\"user\":");
    wa_put_col(&x->b, st, 0);
    ocd_mcp_put(&x->b, ",\"team_id\":");
    ocd_mcp_put_str(&x->b, team, strlen(team));
    ocd_mcp_putf(&x->b, ",\"user_id\":\"U%llu\",\"is_enterprise_install\":false", (unsigned long long)x->j->user_id);
    /* An app's bot: its bot id too, which Bolt keeps beside the user id
     * (APPS.md §4.2), B and the same number as everywhere it is named. */
    if (ocd_dbw_user_kind_is(x->db, x->j->user_id, "bot"))
        ocd_mcp_putf(&x->b, ",\"bot_id\":\"B%llu\"", (unsigned long long)x->j->user_id);
    ocd_webapi_close(&x->b);
    sqlite3_finalize(st);
}

/* --- a person's own: reminders, to-dos, presence and profile (API.md §8.8) ----
 *
 * Called with an app's user token, as its person; with an agent's token, as
 * the agent. Each write runs the job a client's frame runs, so it makes the
 * same checks and its change reaches the person's clients the same way. */

/* auth.revoke: the user token the call is made with, ended (with `test`, not). */
static void m_auth_revoke(wa_ctx *x) {
    int test = x->j->wa_args ? ocd_webapi_arg_bool(x->j->wa_args, "test", 0) : 0;
    uint64_t id = x->j->token_id & ~OCD_TOKEN_ID_USER, install = 0, user = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db, "SELECT install_id, user_id FROM app_user_tokens WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            install = (uint64_t)sqlite3_column_int64(st, 0);
            user = (uint64_t)sqlite3_column_int64(st, 1);
        }
    }
    sqlite3_finalize(st);
    if (!(x->j->token_id & OCD_TOKEN_ID_USER) || !install || user != x->j->user_id) { wa_fail(x, "invalid_auth"); return; }
    if (!test) ocd_dbw_user_tokens_revoke(x->db, install, user, user, "auth.revoke");
    ocd_webapi_open(&x->b);
    ocd_mcp_putf(&x->b, ",\"revoked\":%s", test ? "false" : "true");
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "install=%llu%s", (unsigned long long)install, test ? " test=1" : "");
}

static const char *const WA_REPEAT[] = { "none", "daily", "weekdays", "weekly", "monthly" };

/* `{"id":"Rm…",...}`: one reminder, as the convention describes it. */
static void wa_put_reminder(wa_ctx *x, sqlite3_stmt *st) {
    uint64_t id = (uint64_t)sqlite3_column_int64(st, 0), user = (uint64_t)sqlite3_column_int64(st, 1),
             ch = (uint64_t)sqlite3_column_int64(st, 2), at = (uint64_t)sqlite3_column_int64(st, 4);
    const char *rep = wa_col(st, 5);
    ocd_mcp_putf(&x->b, "{\"id\":\"Rm%llu\",\"creator\":\"U%llu\"", (unsigned long long)id, (unsigned long long)x->j->user_id);
    if (user) ocd_mcp_putf(&x->b, ",\"user\":\"U%llu\"", (unsigned long long)user);
    if (ch) ocd_mcp_putf(&x->b, ",\"channel\":\"C%llu\"", (unsigned long long)ch);
    ocd_mcp_put(&x->b, ",\"text\":");
    wa_put_col(&x->b, st, 3);
    int recurring = rep[0] && strcmp(rep, "none") != 0;
    ocd_mcp_putf(&x->b, ",\"recurring\":%s", recurring ? "true" : "false");
    if (recurring) {
        ocd_mcp_put(&x->b, ",\"recurrence\":");
        ocd_mcp_put_str(&x->b, rep, strlen(rep));
    }
    ocd_mcp_putf(&x->b, ",\"time\":%llu,\"complete_ts\":0}", (unsigned long long)(at / 1000u));
}

#define WA_REM_COLS "id, target_user_id, target_channel_id, text, next_at_ms, repeat"

/* The caller's reminder `reminder` names (Rm…): its row in *st, or -1 answered not_found. */
static int wa_reminder(wa_ctx *x, sqlite3_stmt **st) {
    uint64_t id = 0;
    *st = NULL;
    if (wa_prefixed(x, "reminder", "Rm", &id) != 0) { wa_fail(x, "not_found"); return -1; }
    if (sqlite3_prepare_v2(x->db, "SELECT " WA_REM_COLS " FROM reminders WHERE id=?1 AND creator_id=?2;", -1, st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(*st, 1, (sqlite3_int64)id);
        sqlite3_bind_int64(*st, 2, (sqlite3_int64)x->j->user_id);
        if (sqlite3_step(*st) == SQLITE_ROW) return 0;
    }
    sqlite3_finalize(*st);
    *st = NULL;
    wa_fail(x, "not_found");
    return -1;
}

static void m_rem_info(wa_ctx *x) {
    sqlite3_stmt *st = NULL;
    if (wa_reminder(x, &st) != 0) return;
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"reminder\":");
    wa_put_reminder(x, st);
    ocd_webapi_close(&x->b);
    sqlite3_finalize(st);
}

static void m_rem_list(wa_ctx *x) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db, "SELECT " WA_REM_COLS " FROM reminders WHERE creator_id=?1 ORDER BY next_at_ms, id LIMIT ?2;",
                           -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); wa_fail(x, "internal_error"); return; }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)x->j->user_id);
    sqlite3_bind_int(st, 2, (int)OCW_MAX_REMINDERS);
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"reminders\":[");
    int n = 0;
    while (sqlite3_step(st) == SQLITE_ROW) { if (n++) ocd_mcp_put(&x->b, ","); wa_put_reminder(x, st); }
    ocd_mcp_put(&x->b, "]");
    ocd_webapi_close(&x->b);
    sqlite3_finalize(st);
    snprintf(x->detail, sizeof x->detail, "count=%d", n);
}

/* `recurrence`: OpenChime's own words (daily, weekdays, weekly, monthly), or
 * the convention's object, {"frequency":"daily"|"weekly"|"monthly"} with, for
 * weekly, `weekdays` naming one day or Monday to Friday. Absent: none. 0 with
 * *repeat, or -1 answered invalid_arguments. */
static int wa_recurrence(wa_ctx *x, uint8_t *repeat) {
    size_t n = 0;
    const char *s = wa_arg(x, "recurrence", &n);
    *repeat = OCW_REPEAT_NONE;
    if (!s || !n) return 0;
    if (s[0] != '{') {
        for (uint8_t k = 1; k <= OCW_REPEAT_MONTHLY; k++)
            if (strlen(WA_REPEAT[k]) == n && !memcmp(WA_REPEAT[k], s, n)) { *repeat = k; return 0; }
        wa_fail(x, "invalid_arguments");
        return -1;
    }
    oct_json d;
    char freq[16] = "";
    if (oct_json_parse(&d, s, n) != 0) { wa_fail(x, "invalid_arguments"); return -1; }
    int ok = d.n > 0 && d.t[0].type == JSMN_OBJECT && oct_json_get_str(&d, 0, "frequency", freq, sizeof freq) == 0;
    int wd = ok ? oct_json_get(&d, 0, "weekdays") : -1, days = 0, mask = 0;
    if (wd >= 0) {
        static const char *const DAY[] = { "monday", "tuesday", "wednesday", "thursday", "friday", "saturday", "sunday" };
        if (d.t[wd].type != JSMN_ARRAY) ok = 0;
        for (int k = 0, i = wd + 1; ok && k < d.t[wd].size; k++, i = oct_json_skip(&d, i)) {
            char day[16] = "";
            int hit = -1;
            if (oct_json_str(&d, i, day, sizeof day) == 0)
                for (int q = 0; q < 7; q++) if (!strcmp(day, DAY[q])) hit = q;
            if (hit < 0 || (mask & (1 << hit))) ok = 0;
            else { mask |= 1 << hit; days++; }
        }
    }
    oct_json_free(&d);
    if (ok && !strcmp(freq, "daily") && wd < 0) *repeat = OCW_REPEAT_DAILY;
    else if (ok && !strcmp(freq, "monthly") && wd < 0) *repeat = OCW_REPEAT_MONTHLY;
    else if (ok && !strcmp(freq, "weekly") && (wd < 0 || days == 1)) *repeat = OCW_REPEAT_WEEKLY;
    else if (ok && !strcmp(freq, "weekly") && mask == 0x1f) *repeat = OCW_REPEAT_WEEKDAYS;
    else { wa_fail(x, "invalid_arguments"); return -1; }
    return 0;
}

static void m_rem_add(wa_ctx *x) {
    size_t tl = 0;
    const char *text = wa_arg(x, "text", &tl);
    if (!text || !tl) { wa_fail(x, "no_text"); return; }
    uint64_t t = 0, uid = 0, now = dbw_now_ms();
    if (!x->j->wa_args || ocd_webapi_arg_u64(x->j->wa_args, "time", &t) != 0 || !t) { wa_fail(x, "cannot_parse"); return; }
    /* Seconds from now when within a day, as the convention reads it; else a Unix time. */
    uint64_t at = t <= 86400u ? now + t * 1000u : t * 1000u;
    if (at <= now) { wa_fail(x, "time_in_past"); return; }
    if (wa_user(x, "user", 1, &uid) != 0) return;
    uint8_t repeat = OCW_REPEAT_NONE;
    if (wa_recurrence(x, &repeat) != 0) return;
    ocd_job *jb = wa_job(x, OCD_JOB_SET_REMINDER, 0);
    if (jb) {
        jb->rem_op = OCW_REMINDER_SET;
        jb->rem_user = uid;
        jb->rem_at = at;
        jb->rem_repeat = repeat;
        jb->rem_text = strndup(text, tl);
        if (!jb->rem_text) { ocd_job_free(jb); jb = NULL; }
    }
    if (wa_run(x, jb, NULL) != 0) return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db, "SELECT " WA_REM_COLS " FROM reminders WHERE creator_id=?1 ORDER BY id DESC LIMIT 1;", -1, &st,
                           NULL) != SQLITE_OK || (sqlite3_bind_int64(st, 1, (sqlite3_int64)x->j->user_id), sqlite3_step(st)) != SQLITE_ROW) {
        sqlite3_finalize(st);
        wa_fail(x, "internal_error");
        return;
    }
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"reminder\":");
    wa_put_reminder(x, st);
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "reminder=%llu", (unsigned long long)sqlite3_column_int64(st, 0));
    sqlite3_finalize(st);
}

/* reminders.complete and .delete: a reminder done with comes no more, so
 * both end it; one that repeats is deleted, not completed. */
static void m_rem_end(wa_ctx *x, int complete) {
    sqlite3_stmt *st = NULL;
    if (wa_reminder(x, &st) != 0) return;
    uint64_t id = (uint64_t)sqlite3_column_int64(st, 0);
    int recurring = strcmp(wa_col(st, 5), "none") != 0 && wa_col(st, 5)[0];
    sqlite3_finalize(st);
    if (complete && recurring) { wa_fail(x, "cant_complete_recurring"); return; }
    ocd_job *jb = wa_job(x, OCD_JOB_SET_REMINDER, 0);
    if (jb) { jb->rem_op = OCW_REMINDER_DELETE; jb->message_id = id; }
    if (wa_run(x, jb, NULL) != 0) return;
    wa_ok(x);
    snprintf(x->detail, sizeof x->detail, "reminder=%llu", (unsigned long long)id);
}

/* `{"id":"Td…",...}`: one to-do. */
static void wa_put_todo(wa_ctx *x, const ocd_todo_row *t) {
    ocd_mcp_putf(&x->b, "{\"id\":\"Td%llu\",\"text\":", (unsigned long long)t->id);
    ocd_mcp_put_str(&x->b, t->text ? t->text : "", t->text ? strlen(t->text) : 0);
    ocd_mcp_putf(&x->b, ",\"due\":%llu,\"done\":%s,\"date_done\":%llu,\"created\":%llu}", (unsigned long long)(t->due_ms / 1000u),
                 t->done_at_ms ? "true" : "false", (unsigned long long)(t->done_at_ms / 1000u),
                 (unsigned long long)(t->created_at_ms / 1000u));
}

static void m_todo_list(wa_ctx *x) {
    int done = x->j->wa_args ? ocd_webapi_arg_bool(x->j->wa_args, "include_done", 0) : 0;
    ocd_dbres tmp;
    memset(&tmp, 0, sizeof tmp);
    ocd_dbw_todos_of(x->db, x->j->user_id, &tmp);
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"todos\":[");
    int n = 0;
    for (size_t i = 0; i < tmp.n_todos; i++) {
        if (!done && tmp.todos[i].done_at_ms) continue;
        if (n++) ocd_mcp_put(&x->b, ",");
        wa_put_todo(x, &tmp.todos[i]);
    }
    ocd_mcp_put(&x->b, "]");
    ocd_webapi_close(&x->b);
    for (size_t i = 0; i < tmp.n_todos; i++) free(tmp.todos[i].text);
    free(tmp.todos);
    snprintf(x->detail, sizeof x->detail, "count=%d", n);
}

/* Run SET_TODO `op` on to-do `id` with `text`, `due_ms` and `remind_ms`, and
 * answer the to-do as it is after (none for a deletion). */
static void wa_todo_run(wa_ctx *x, uint8_t op, uint64_t id, const char *text, size_t tl, uint64_t due_ms, uint64_t remind_ms) {
    ocd_job *jb = wa_job(x, OCD_JOB_SET_TODO, 0);
    if (jb) {
        jb->todo_op = op;
        jb->todo_id = id;
        jb->todo_due_ms = due_ms;
        jb->remind_at_ms = remind_ms;
        if (tl && ocd_job_set_body(jb, text, tl) != 0) { ocd_job_free(jb); jb = NULL; }
    }
    if (!jb) { wa_fail(x, "internal_error"); return; }
    /* SET_TODO's answer is its type: TODO_ITEM done, LIST_ERR refused, whose
     * code it carries either way. */
    ocd_dbres *first = ocd_dbw_process_write(x->w, jb);
    ocd_job_free(jb);
    if (!first) { wa_fail(x, "internal_error"); return; }
    ocd_dbres *t = x->chain;
    while (t && t->next) t = t->next;
    if (t) t->next = first; else x->chain = first;
    if (first->type != OCD_RES_TODO_ITEM) { wa_fail(x, wa_wire_error(x, first->err_code ? first->err_code : OCW_ERR_INTERNAL)); return; }
    first->err_code = 0;
    if (op == OCW_TODO_DELETE) wa_ok(x);
    else {
        ocd_webapi_open(&x->b);
        ocd_mcp_put(&x->b, ",\"todo\":");
        wa_put_todo(x, &first->todo_item);
        ocd_webapi_close(&x->b);
    }
    snprintf(x->detail, sizeof x->detail, "todo=%llu", (unsigned long long)first->todo_item.id);
}

/* The caller's to-do `todo` names (Td…): 0 with its text (heap), due and
 * reminder, or -1 answered not_found. */
static int wa_todo(wa_ctx *x, uint64_t *id, char **text, uint64_t *due, uint64_t *remind) {
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (wa_prefixed(x, "todo", "Td", id) == 0 &&
        sqlite3_prepare_v2(x->db, "SELECT text, COALESCE(due_ms,0), COALESCE(remind_at_ms,0) FROM todo_items WHERE id=?1 AND user_id=?2;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)*id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)x->j->user_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            ok = 1;
            if (text) *text = strdup(wa_col(st, 0));
            if (due) *due = (uint64_t)sqlite3_column_int64(st, 1);
            if (remind) *remind = (uint64_t)sqlite3_column_int64(st, 2);
        }
    }
    sqlite3_finalize(st);
    if (!ok) { wa_fail(x, "not_found"); return -1; }
    return 0;
}

static void m_todo_add(wa_ctx *x) {
    size_t tl = 0;
    const char *text = wa_arg(x, "text", &tl);
    uint64_t due = 0;
    if (!text || !tl) { wa_fail(x, "no_text"); return; }
    if (tl > OCW_TODO_TEXT_MAX) { wa_fail(x, "msg_too_long"); return; }
    if (x->j->wa_args && ocd_webapi_arg_u64(x->j->wa_args, "due", &due) < 0) { wa_fail(x, "invalid_arguments"); return; }
    wa_todo_run(x, OCW_TODO_ADD, 0, text, tl, due * 1000u, 0);
}

static void m_todo_edit(wa_ctx *x) {
    uint64_t id = 0, due = 0, remind = 0, nd = 0;
    char *old = NULL;
    if (wa_todo(x, &id, &old, &due, &remind) != 0) return;
    size_t tl = 0;
    const char *text = wa_arg(x, "text", &tl);
    int dr = x->j->wa_args ? ocd_webapi_arg_u64(x->j->wa_args, "due", &nd) : 1;
    if (dr < 0) { free(old); wa_fail(x, "invalid_arguments"); return; }
    if (dr == 0) due = nd * 1000u;
    if (!text || !tl) { text = old; tl = strlen(old ? old : ""); }
    if (tl > OCW_TODO_TEXT_MAX) { free(old); wa_fail(x, "msg_too_long"); return; }
    wa_todo_run(x, OCW_TODO_EDIT, id, text, tl, due, remind);
    free(old);
}

static void m_todo_complete(wa_ctx *x) {
    uint64_t id = 0;
    if (wa_todo(x, &id, NULL, NULL, NULL) != 0) return;
    int done = x->j->wa_args ? ocd_webapi_arg_bool(x->j->wa_args, "done", 1) : 1;
    wa_todo_run(x, done ? OCW_TODO_DONE : OCW_TODO_UNDONE, id, NULL, 0, 0, 0);
}

static void m_todo_delete(wa_ctx *x) {
    uint64_t id = 0;
    if (wa_todo(x, &id, NULL, NULL, NULL) != 0) return;
    wa_todo_run(x, OCW_TODO_DELETE, id, NULL, 0, 0, 0);
}

/* users.profile.set: the caller's profile, through the jobs a client's
 * profile screen and status picker run. The fields it changes are those
 * given in `profile` (or `name` and `value`); the rest stay as they are. */
typedef struct {
    char *v[7];          /* real_name, title, phone, pronouns, status_text, status_emoji, status_expiration */
    int   set[7];
    uint64_t field[16];  /* custom fields: Xf<id> */
    char *fval[16];
    int   nf;
} wa_profile_in;
static const char *const WA_PF[7] = { "real_name", "title", "phone", "pronouns", "status_text", "status_emoji", "status_expiration" };

/* One field `name` = `value` (`n` bytes) into `in`: 0, or -1 for a name not known. */
static int wa_profile_put(wa_profile_in *in, const char *name, size_t nl, const char *value, size_t n) {
    for (int k = 0; k < 7; k++)
        if (strlen(WA_PF[k]) == nl && !memcmp(WA_PF[k], name, nl)) {
            free(in->v[k]);
            in->v[k] = strndup(value, n);
            in->set[k] = 1;
            return in->v[k] ? 0 : -1;
        }
    uint64_t id = 0;
    if (nl > 2 && name[0] == 'X' && name[1] == 'f' && in->nf < 16) {
        for (size_t i = 2; i < nl; i++) {
            if (name[i] < '0' || name[i] > '9' || id > UINT64_MAX / 10u - 9u) return -1;
            id = id * 10u + (uint64_t)(name[i] - '0');
        }
        if (!id || !(in->fval[in->nf] = strndup(value, n))) return -1;
        in->field[in->nf++] = id;
        return 0;
    }
    return -1;
}

static void wa_profile_free(wa_profile_in *in) {
    for (int k = 0; k < 7; k++) free(in->v[k]);
    for (int k = 0; k < in->nf; k++) free(in->fval[k]);
}

/* `profile`, a JSON object: its known fields, its `fields` {"Xf…":{"value":…}},
 * and `first_name` and `last_name` together as the real name when it is not
 * given. 0, or -1. */
static int wa_profile_json(wa_profile_in *in, const char *s, size_t n) {
    oct_json d;
    if (oct_json_parse(&d, s, n) != 0) return -1;
    int rc = d.n > 0 && d.t[0].type == JSMN_OBJECT ? 0 : -1;
    char first[160] = "", last[160] = "";
    int named = 0;
    for (int k = 0, i = 1; rc == 0 && k < d.t[0].size; k++) {
        char key[48] = "", val[1024] = "";
        int v = i + 1;
        if (oct_json_str(&d, i, key, sizeof key) != 0) { rc = -1; break; }
        if (!strcmp(key, "fields") && d.t[v].type == JSMN_OBJECT) {
            for (int q = 0, f = v + 1; rc == 0 && q < d.t[v].size; q++) {
                char fid[32] = "", fv[1024] = "";
                if (oct_json_str(&d, f, fid, sizeof fid) != 0 || oct_json_get_str(&d, f + 1, "value", fv, sizeof fv) != 0 ||
                    wa_profile_put(in, fid, strlen(fid), fv, strlen(fv)) != 0)
                    rc = -1;
                f = oct_json_skip(&d, f + 1);
            }
        } else if (!strcmp(key, "first_name") || !strcmp(key, "last_name")) {
            if (oct_json_str(&d, v, !strcmp(key, "first_name") ? first : last, 160) != 0) rc = -1;
            named = 1;
        } else if (d.t[v].type == JSMN_STRING || d.t[v].type == JSMN_PRIMITIVE) {
            if ((d.t[v].type == JSMN_STRING ? oct_json_str(&d, v, val, sizeof val)
                                            : snprintf(val, sizeof val, "%.*s", d.t[v].end - d.t[v].start, s + d.t[v].start) < 0) != 0)
                rc = -1;
            /* A field the convention has and this workspace does not is let be. */
            else if (wa_profile_put(in, key, strlen(key), val, strlen(val)) != 0 && (key[0] == 'X' && key[1] == 'f')) rc = -1;
        }
        i = oct_json_skip(&d, v);
    }
    oct_json_free(&d);
    if (rc == 0 && named && !in->set[0]) {
        char full[330];
        snprintf(full, sizeof full, "%s%s%s", first, first[0] && last[0] ? " " : "", last);
        if (wa_profile_put(in, "real_name", 9, full, strlen(full)) != 0) rc = -1;
    }
    return rc;
}

static void m_profile_set(wa_ctx *x) {
    wa_profile_in in;
    memset(&in, 0, sizeof in);
    size_t pl = 0, nl = 0, vl = 0;
    const char *pj = wa_arg(x, "profile", &pl), *name = wa_arg(x, "name", &nl), *value = wa_arg(x, "value", &vl);
    int bad = 0;
    if (pj && pl) bad = wa_profile_json(&in, pj, pl) != 0;
    else if (name && nl) bad = wa_profile_put(&in, name, nl, value ? value : "", value ? vl : 0) != 0;
    else bad = 1;
    if (bad) { wa_profile_free(&in); wa_fail(x, "invalid_profile"); return; }
    /* What the profile holds now, so the screen's one write keeps what is not changed. */
    sqlite3_stmt *st = NULL;
    char *cur[9] = { 0 };
    uint64_t exp_ms = 0;
    if (sqlite3_prepare_v2(x->db, "SELECT COALESCE(full_name,''), COALESCE(title,''), COALESCE(phone,''), COALESCE(pronouns,''),"
                                  " COALESCE(status_text,''), COALESCE(status_emoji,''), COALESCE(status_expires_ms,0),"
                                  " COALESCE(timezone,''), COALESCE(pronunciation,'') FROM users WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)x->j->user_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            for (int k = 0; k < 9; k++) if (k != 6) cur[k] = strdup(wa_col(st, k));
            exp_ms = (uint64_t)sqlite3_column_int64(st, 6);
        }
    }
    sqlite3_finalize(st);
    int ok = cur[0] != NULL;
    if (ok && (in.set[0] || in.set[1] || in.set[2] || in.set[3])) {
        ocd_job *jb = wa_job(x, OCD_JOB_SET_PROFILE, 0);
        if (jb) {
            jb->pf_full_name = strdup(in.set[0] ? in.v[0] : cur[0]);
            jb->pf_title = strdup(in.set[1] ? in.v[1] : cur[1]);
            jb->pf_phone = strdup(in.set[2] ? in.v[2] : cur[2]);
            jb->pf_pronouns = strdup(in.set[3] ? in.v[3] : cur[3]);
            jb->pf_timezone = strdup(cur[7]);
            jb->pf_pronunciation = strdup(cur[8]);
            jb->pf_voice_id = strdup("");
        }
        ok = wa_run(x, jb, NULL) == 0;
    }
    if (ok && (in.set[4] || in.set[5] || in.set[6])) {
        uint64_t e = exp_ms;
        if (in.set[6]) {
            char *end = NULL;
            unsigned long long v = strtoull(in.v[6], &end, 10);
            if (!in.v[6][0] || !end || *end) { ok = 0; wa_fail(x, "invalid_profile"); }
            else e = (uint64_t)v * 1000u;
        }
        ocd_job *jb = ok ? wa_job(x, OCD_JOB_SET_STATUS, 0) : NULL;
        if (jb) {
            const char *emoji = in.set[5] ? in.v[5] : cur[5];
            ocd_job_set_body(jb, emoji, strlen(emoji));
            jb->ch_name = strdup(in.set[4] ? in.v[4] : cur[4]);
            jb->message_id = e;
        }
        if (ok) ok = wa_run(x, jb, NULL) == 0;
    }
    for (int k = 0; ok && k < in.nf; k++) {
        ocd_job *jb = wa_job(x, OCD_JOB_SET_PROFILE_FIELD_VALUE, 0);
        if (jb) { jb->message_id = in.field[k]; jb->pf_name = strdup(in.fval[k]); }
        ok = wa_run(x, jb, NULL) == 0;
    }
    for (int k = 0; k < 9; k++) free(cur[k]);
    wa_profile_free(&in);
    if (!ok) { if (x->ok) wa_fail(x, "internal_error"); return; }
    st = wa_user_stmt(x, "u.id=?1");
    if (!st) { wa_fail(x, "internal_error"); return; }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)x->j->user_id);
    if (sqlite3_step(st) != SQLITE_ROW) { sqlite3_finalize(st); wa_fail(x, "internal_error"); return; }
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"profile\":");
    wa_put_profile(x, st);
    ocd_webapi_close(&x->b);
    sqlite3_finalize(st);
}

/* --- files (API.md §9) ------------------------------------------------------ */

/* A file the agent (?9) may see: one shared on a message in a channel it is
 * in, or its own upload, finished and not yet shared or deleted. */
#define WA_FILE_SEEN                                                                                     \
    " a.sha256 IS NOT NULL AND a.reclaimed_at_ms=0 AND ("                                                \
    "  (a.message_id IS NOT NULL AND EXISTS(SELECT 1 FROM channel_members cm JOIN channels c"            \
    "     ON c.id=cm.channel_id WHERE cm.channel_id=a.channel_id AND cm.user_id=?9"                        \
    "     AND c.kind='channel' AND c.e2e=0))"                                                             \
    "  OR (a.message_id IS NULL AND a.uploader_id=?9 AND a.created_at_ms>0"                               \
    "      AND COALESCE(a.detached_at_ms,0)=0"                                                           \
    "      AND NOT EXISTS(SELECT 1 FROM api_uploads u WHERE u.attachment_id=a.id)))"

#define WA_FILE_COLS "a.id, a.filename, a.mime, a.size, a.created_at_ms, a.uploader_id, a.message_id, a.channel_id"

int ocd_dbw_webapi_file_seen(sqlite3 *db, uint64_t attachment_id, uint64_t agent) {
    sqlite3_stmt *st = NULL;
    int seen = 0;
    /* Or a bot's picture, which anyone may see (its icons, bots.info). */
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM attachments a WHERE a.id=?1 AND (" WA_FILE_SEEN
                               " OR (a.sha256 IS NOT NULL AND a.reclaimed_at_ms=0 AND EXISTS(SELECT 1 FROM users av"
                               "     WHERE av.avatar_attachment_id=a.id AND av.kind='bot')));", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)attachment_id);
        sqlite3_bind_int64(st, 9, (sqlite3_int64)agent);
        seen = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return seen;
}

/* A file, as wa_put_file writes it, with where it is shared. */
static void wa_put_file_ex(wa_ctx *x, sqlite3_stmt *f) {
    size_t mark = x->b.len;
    wa_put_file(x, f);
    if (x->b.failed || x->b.len <= mark) return;
    x->b.len--;                                      /* reopen the object */
    if (sqlite3_column_type(f, 6) != SQLITE_NULL)
        ocd_mcp_putf(&x->b, ",\"channels\":[\"C%lld\"],\"is_public\":true,\"shares\":{}}",
                     (long long)sqlite3_column_int64(f, 7));
    else
        ocd_mcp_put(&x->b, ",\"channels\":[],\"is_public\":false}");
}

/* `file`, "F<id>", that the agent may see: 0 with the row stepped in *st, or -1 answered. */
static int wa_file(wa_ctx *x, const char *arg, sqlite3_stmt **st) {
    uint64_t id = 0;
    *st = NULL;
    int rc = x->j->wa_args ? ocd_webapi_arg_id(x->j->wa_args, arg, 'F', &id) : 1;
    if (rc == 1) { wa_fail(x, "invalid_arguments"); return -1; }
    if (rc == 0 && sqlite3_prepare_v2(x->db, "SELECT " WA_FILE_COLS " FROM attachments a WHERE a.id=?1 AND" WA_FILE_SEEN ";",
                                      -1, st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(*st, 1, (sqlite3_int64)id);
        sqlite3_bind_int64(*st, 9, (sqlite3_int64)x->j->user_id);
        if (sqlite3_step(*st) == SQLITE_ROW) return 0;
    }
    sqlite3_finalize(*st);
    *st = NULL;
    wa_fail(x, "file_not_found");
    return -1;
}

/* files.info: one file the agent can see. */
static void m_files_info(wa_ctx *x) {
    sqlite3_stmt *st = NULL;
    if (wa_file(x, "file", &st) != 0) return;
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"file\":");
    wa_put_file_ex(x, st);
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "file=%lld", (long long)sqlite3_column_int64(st, 0));
    sqlite3_finalize(st);
}

/* files.list: the files the agent can see, newest first, a page of `count`. */
static void m_files_list(wa_ctx *x) {
    uint64_t ch = 0, user = 0, from = 0, to = 0, count = 100, page = 1;
    const ocd_webapi_args *a = x->j->wa_args;
    if (a && wa_arg(x, "channel", NULL)) {
        wa_chan c;
        if (wa_channel(x, "channel", &c) != 0) return;
        ch = c.id;
    }
    if (a && wa_arg(x, "user", NULL) && wa_user(x, "user", 0, &user) != 0) return;
    if (a && (ocd_webapi_arg_u64(a, "ts_from", &from) < 0 || ocd_webapi_arg_u64(a, "ts_to", &to) < 0 ||
              ocd_webapi_arg_u64(a, "count", &count) < 0 || ocd_webapi_arg_u64(a, "page", &page) < 0)) {
        wa_fail(x, "invalid_arguments");
        return;
    }
    if (!count) count = 100;
    if (count > 1000) count = 1000;
    if (!page) page = 1;
    size_t tl = 0;
    const char *types = wa_arg(x, "types", &tl);
    int images = 0;
    if (types && tl) {
        if (tl == 6 && memcmp(types, "images", 6) == 0) images = 1;
        else if (!(tl == 3 && memcmp(types, "all", 3) == 0)) { wa_fail(x, "invalid_types"); return; }
    }
    static const char WHERE[] =
        " FROM attachments a WHERE" WA_FILE_SEEN
        " AND (?1=0 OR a.channel_id=?1 AND a.message_id IS NOT NULL) AND (?2=0 OR a.uploader_id=?2)"
        " AND (?3=0 OR a.created_at_ms>=?3*1000) AND (?4=0 OR a.created_at_ms<?4*1000)"
        " AND (?5=0 OR a.mime LIKE 'image/%')";
    sqlite3_stmt *st = NULL;
    long long total = 0;
    char sql[1400];
    snprintf(sql, sizeof sql, "SELECT COUNT(*)%s;", WHERE);
    st = NULL;
    if (sqlite3_prepare_v2(x->db, sql, -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); wa_fail(x, "internal_error"); return; }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)ch);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)user);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)from);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)to);
    sqlite3_bind_int(st, 5, images);
    sqlite3_bind_int64(st, 9, (sqlite3_int64)x->j->user_id);
    if (sqlite3_step(st) == SQLITE_ROW) total = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    snprintf(sql, sizeof sql, "SELECT " WA_FILE_COLS "%s ORDER BY a.created_at_ms DESC, a.id DESC LIMIT ?6 OFFSET ?7;", WHERE);
    st = NULL;
    if (sqlite3_prepare_v2(x->db, sql, -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); wa_fail(x, "internal_error"); return; }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)ch);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)user);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)from);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)to);
    sqlite3_bind_int(st, 5, images);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)count);
    sqlite3_bind_int64(st, 7, (sqlite3_int64)((page - 1) * count));
    sqlite3_bind_int64(st, 9, (sqlite3_int64)x->j->user_id);
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"files\":[");
    int n = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (n++) ocd_mcp_put(&x->b, ",");
        wa_put_file_ex(x, st);
    }
    sqlite3_finalize(st);
    long long pages = total ? (total + (long long)count - 1) / (long long)count : 0;
    ocd_mcp_putf(&x->b, "],\"paging\":{\"count\":%llu,\"total\":%lld,\"page\":%llu,\"pages\":%lld}",
                 (unsigned long long)count, total, (unsigned long long)page, pages);
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "results=%d", n);
}

/* files.getUploadURLExternal: a pending upload, its address good once for
 * OCD_WEBAPI_UPLOAD_TTL_MS. The row waits, as a client's does, until its bytes
 * arrive; it is the agent's alone until files.completeUploadExternal shares it,
 * and an upload never shared is collected as a client's is. Its channel is
 * #general until it is shared, which nothing reads while it is pending. */
static void m_files_upload_url(wa_ctx *x) {
    size_t fl = 0;
    const char *fn = wa_arg(x, "filename", &fl);
    uint64_t len = 0;
    int lr = x->j->wa_args ? ocd_webapi_arg_u64(x->j->wa_args, "length", &len) : 1;
    if (!fn || !fl || fl > 255 || memchr(fn, '\0', fl) || lr != 0 || !len) { wa_fail(x, "invalid_arguments"); return; }
    if (len > OCW_MAX_ATTACHMENT_SIZE) { wa_fail(x, "file_too_large"); return; }
    const char *mime = ocd_webapi_mime_for(fn, fl);
    size_t al = 0;
    const char *alt = wa_arg(x, "alt_txt", &al);
    if (!alt || strncmp(mime, "image/", 6) != 0) { alt = ""; al = 0; }
    if (al > 1000) { wa_fail(x, "invalid_arguments"); return; }
    uint8_t rnd[16 + 32 + OCD_IDEM_LEN];
    if (ocd_rand_bytes(rnd, sizeof rnd) != 0) { wa_fail(x, "internal_error"); return; }
    char key[33], ticket[OCD_WEBAPI_TICKET_LEN + 1];
    for (size_t i = 0; i < 16; i++) snprintf(key + 2 * i, 3, "%02x", rnd[i]);
    for (size_t i = 0; i < 32; i++) snprintf(ticket + 2 * i, 3, "%02x", rnd[16 + i]);
    uint8_t th[OCD_SHA256_LEN];
    if (ocd_sha256(ticket, OCD_WEBAPI_TICKET_LEN, th) != 0) { wa_fail(x, "internal_error"); return; }
    char *name = strndup(fn, fl), *altz = strndup(alt, al);
    sqlite3_stmt *st = NULL;
    int ok = name && altz && sqlite3_exec(x->db, "SAVEPOINT wa_upload;", NULL, NULL, NULL) == SQLITE_OK;
    int open = ok;
    uint64_t aid = 0;
    if (ok && sqlite3_prepare_v2(x->db,
            "INSERT INTO attachments(channel_id, message_id, uploader_id, storage_key, filename, mime, size,"
            " sha256, created_at_ms, idem_token, alt_text) VALUES(?1, NULL, ?2, ?3, ?4, ?5, ?6, NULL, ?7, ?8, ?9);",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)OCD_DEFAULT_CHANNEL);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)x->j->user_id);
        sqlite3_bind_text(st, 3, key, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 4, name, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 5, mime, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 6, (sqlite3_int64)len);
        sqlite3_bind_int64(st, 7, (sqlite3_int64)dbw_now_ms());
        sqlite3_bind_blob(st, 8, rnd + 48, OCD_IDEM_LEN, SQLITE_STATIC);
        sqlite3_bind_text(st, 9, altz, -1, SQLITE_STATIC);
        ok = sqlite3_step(st) == SQLITE_DONE;
        aid = (uint64_t)sqlite3_last_insert_rowid(x->db);
    } else ok = 0;
    sqlite3_finalize(st);
    st = NULL;
    if (ok && sqlite3_prepare_v2(x->db, "INSERT INTO api_uploads(attachment_id, ticket_hash, token_id, expires_at_ms)"
                                        " VALUES(?1, ?2, ?3, ?4);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)aid);
        sqlite3_bind_blob(st, 2, th, OCD_SHA256_LEN, SQLITE_STATIC);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)x->j->token_id);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)(dbw_now_ms() + OCD_WEBAPI_UPLOAD_TTL_MS));
        ok = sqlite3_step(st) == SQLITE_DONE;
    } else ok = 0;
    sqlite3_finalize(st);
    if (open) sqlite3_exec(x->db, ok ? "RELEASE wa_upload;" : "ROLLBACK TO wa_upload; RELEASE wa_upload;", NULL, NULL, NULL);
    free(name);
    free(altz);
    if (!ok) { wa_fail(x, "internal_error"); return; }
    char url[400];
    snprintf(url, sizeof url, "%s" OCD_WEBAPI_UPLOAD_PATH "%s", x->j->wa_base ? x->j->wa_base : "", ticket);
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"upload_url\":");
    ocd_mcp_put_str(&x->b, url, strlen(url));
    ocd_mcp_putf(&x->b, ",\"file_id\":\"F%llu\"", (unsigned long long)aid);
    ocd_webapi_close(&x->b);
    snprintf(x->detail, sizeof x->detail, "file=%llu size=%llu", (unsigned long long)aid, (unsigned long long)len);
}

ocd_dbres *ocd_dbw_process_webapi_upload(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_WEBAPI_UPLOAD;
    r->conn_id = j->conn_id;
    r->err_code = OCW_ERR_UNKNOWN_ATTACHMENT;
    uint8_t th[OCD_SHA256_LEN];
    if (!j->token || j->token_len != OCD_WEBAPI_TICKET_LEN || ocd_sha256(j->token, j->token_len, th) != 0) return r;
    sqlite3_stmt *st = NULL;
    /* Taken once: the row goes whether or not it is still good. The token
     * that asked must still be there, and the upload not yet sent. */
    if (sqlite3_prepare_v2(db,
            "SELECT u.attachment_id, u.token_id, u.expires_at_ms, a.storage_key, a.size, a.filename, a.mime,"
            " a.uploader_id, a.sha256 IS NULL, EXISTS(SELECT 1 FROM principal_tokens t WHERE t.id=u.token_id"
            " AND t.user_id=a.uploader_id)"
            " FROM api_uploads u JOIN attachments a ON a.id=u.attachment_id WHERE u.ticket_hash=?1;",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_blob(st, 1, th, OCD_SHA256_LEN, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW && (uint64_t)sqlite3_column_int64(st, 2) > dbw_now_ms() &&
            sqlite3_column_int(st, 8) && sqlite3_column_int(st, 9)) {
            r->attachment_id = (uint64_t)sqlite3_column_int64(st, 0);
            r->message_id = (uint64_t)sqlite3_column_int64(st, 1);
            r->storage_key = strdup(wa_col(st, 3));
            r->att_size = (uint64_t)sqlite3_column_int64(st, 4);
            r->filename = strdup(wa_col(st, 5));
            r->mime = strdup(wa_col(st, 6));
            r->user_id = (uint64_t)sqlite3_column_int64(st, 7);
            r->err_code = r->storage_key && r->filename && r->mime ? 0 : OCW_ERR_INTERNAL;
        }
    }
    sqlite3_finalize(st);
    st = NULL;
    if (sqlite3_prepare_v2(db, "DELETE FROM api_uploads WHERE ticket_hash=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_blob(st, 1, th, OCD_SHA256_LEN, SQLITE_STATIC);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    return r;
}

/* files.completeUploadExternal: the agent's finished uploads, shared into a
 * channel as one message of its own (with `initial_comment`, in `thread_ts`)
 * through the wire's SEND, so the post is checked and fanned out as a
 * client's is; without a channel they stay the agent's, unshared. */
static void m_files_complete(wa_ctx *x) {
    size_t fl = 0;
    const char *files = wa_arg(x, "files", &fl);
    if (!files || !fl) { wa_fail(x, "invalid_arguments"); return; }
    uint64_t ids[OCW_MAX_ATTACH];
    size_t n = 0;
    {
        oct_json d;
        if (oct_json_parse(&d, files, fl) != 0) { wa_fail(x, "invalid_arguments"); return; }
        int bad = d.n < 1 || d.t[0].type != JSMN_ARRAY || d.t[0].size < 1 || d.t[0].size > (int)OCW_MAX_ATTACH;
        for (int i = 1; !bad && i < d.n && n < OCW_MAX_ATTACH;) {
            if (d.t[i].type != JSMN_OBJECT) { bad = 1; break; }
            int k = oct_json_get(&d, i, "id");
            char v[32];
            uint64_t id = 0;
            if (k < 0 || oct_json_str(&d, k, v, sizeof v) != 0 || v[0] != 'F' || !v[1]) { bad = 1; break; }
            for (const char *p = v + 1; *p; p++) {
                if (*p < '0' || *p > '9' || id > (UINT64_MAX - 9u) / 10u) { bad = 1; break; }
                id = id * 10u + (uint64_t)(*p - '0');
            }
            if (bad || !id) { bad = 1; break; }
            for (size_t q = 0; q < n; q++) if (ids[q] == id) bad = 1;
            ids[n++] = id;
            i = oct_json_skip(&d, i);
        }
        oct_json_free(&d);
        if (bad || !n) { wa_fail(x, "invalid_arguments"); return; }
    }
    /* Each the agent's own, its bytes all here, not yet shared. */
    for (size_t i = 0; i < n; i++) {
        sqlite3_stmt *st = NULL;
        int ok = 0;
        if (sqlite3_prepare_v2(x->db, "SELECT 1 FROM attachments a WHERE a.id=?1 AND a.uploader_id=?9 AND a.message_id IS NULL"
                                      " AND" WA_FILE_SEEN ";", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)ids[i]);
            sqlite3_bind_int64(st, 9, (sqlite3_int64)x->j->user_id);
            ok = sqlite3_step(st) == SQLITE_ROW;
        }
        sqlite3_finalize(st);
        if (!ok) { wa_fail(x, "file_not_found"); return; }
    }
    const char *chan = wa_arg(x, "channel_id", NULL) ? "channel_id" : wa_arg(x, "channels", NULL) ? "channels" : NULL;
    uint64_t mid = 0;
    if (chan) {
        wa_chan c;
        if (wa_channel(x, chan, &c) != 0) return;
        if (c.archived) { wa_fail(x, "is_archived"); return; }
        size_t tl = 0;
        const char *text = x->j->body ? (const char *)x->j->body : wa_arg(x, "initial_comment", &tl);
        if (x->j->body) tl = x->j->body_len;
        if (!text) tl = 0;
        if (tl > OCW_MAX_BODY_SIZE) { wa_fail(x, "msg_too_long"); return; }
        uint64_t root = 0, parent = 0;
        if (wa_arg(x, "thread_ts", NULL)) {
            if (wa_ts_arg(x, c.id, "thread_ts", &root, &parent) != 0) { wa_fail(x, "thread_not_found"); return; }
            if (parent) root = parent;
        }
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(x->db, "UPDATE attachments SET channel_id=?1 WHERE id=?2 AND message_id IS NULL;", -1, &st,
                               NULL) == SQLITE_OK) {
            for (size_t i = 0; i < n; i++) {
                sqlite3_reset(st);
                sqlite3_bind_int64(st, 1, (sqlite3_int64)c.id);
                sqlite3_bind_int64(st, 2, (sqlite3_int64)ids[i]);
                sqlite3_step(st);
            }
        }
        sqlite3_finalize(st);
        ocd_job *jb = wa_job(x, root ? OCD_JOB_SEND_REPLY : OCD_JOB_SEND, c.id);
        if (jb && tl && ocd_job_set_body(jb, text, tl) != 0) { ocd_job_free(jb); jb = NULL; }
        if (jb && ocd_rand_bytes(jb->idem, OCD_IDEM_LEN) != 0) { ocd_job_free(jb); jb = NULL; }
        if (jb) {
            jb->parent_id = root;
            for (size_t i = 0; i < n; i++) jb->attach_ids[i] = ids[i];
            jb->n_attach = (uint16_t)n;
        }
        ocd_dbres *r = NULL;
        if (wa_run(x, jb, &r) != 0) return;
        mid = r->message_id;
    }
    ocd_webapi_open(&x->b);
    ocd_mcp_put(&x->b, ",\"files\":[");
    for (size_t i = 0; i < n; i++) {
        sqlite3_stmt *st = NULL;
        if (i) ocd_mcp_put(&x->b, ",");
        if (sqlite3_prepare_v2(x->db, "SELECT " WA_FILE_COLS " FROM attachments a WHERE a.id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)ids[i]);
            if (sqlite3_step(st) == SQLITE_ROW) wa_put_file_ex(x, st);
            else ocd_mcp_put(&x->b, "{}");
        }
        sqlite3_finalize(st);
    }
    ocd_mcp_put(&x->b, "]");
    ocd_webapi_close(&x->b);
    if (mid) snprintf(x->detail, sizeof x->detail, "message=%llu files=%zu", (unsigned long long)mid, n);
    else snprintf(x->detail, sizeof x->detail, "files=%zu", n);
}

/* files.delete: the agent's own file. One shared is removed as a client
 * removes it, by deleting the message it was shared on through the wire's
 * DELETE -- kept to be restored as any deleted file is (REQ-052); one never
 * shared is let go, and collected as an upload never shared is. */
static void m_files_delete(wa_ctx *x) {
    sqlite3_stmt *st = NULL;
    if (wa_file(x, "file", &st) != 0) return;
    uint64_t id = (uint64_t)sqlite3_column_int64(st, 0), owner = (uint64_t)sqlite3_column_int64(st, 5);
    int shared = sqlite3_column_type(st, 6) != SQLITE_NULL;
    uint64_t mid = (uint64_t)sqlite3_column_int64(st, 6), ch = (uint64_t)sqlite3_column_int64(st, 7);
    sqlite3_finalize(st);
    st = NULL;
    if (owner != x->j->user_id) { wa_fail(x, "cant_delete_file"); return; }
    if (shared) {
        ocd_job *jb = wa_job(x, OCD_JOB_DELETE, ch);
        if (jb) jb->message_id = mid;
        if (wa_run(x, jb, NULL) != 0) return;
        snprintf(x->detail, sizeof x->detail, "file=%llu message=%llu", (unsigned long long)id, (unsigned long long)mid);
    } else {
        if (sqlite3_prepare_v2(x->db, "UPDATE attachments SET created_at_ms=0 WHERE id=?1 AND message_id IS NULL;", -1, &st,
                               NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        snprintf(x->detail, sizeof x->detail, "file=%llu", (unsigned long long)id);
    }
    wa_ok(x);
}

/* apps.connections.open (APPS.md §5.3): the caller's install, live and on
 * Socket Mode; the address is the loop's to make. */
static void m_apps_conn_open(wa_ctx *x) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(x->db, "SELECT id FROM app_installs WHERE bot_user_id=?1 AND uninstalled_at_ms=0"
                                  " AND quarantined_at_ms=0 AND type='external' AND delivery='socket';", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)x->j->user_id);
        if (sqlite3_step(st) == SQLITE_ROW) x->install = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    if (!x->install) { wa_fail(x, "invalid_auth"); return; }
    wa_ok(x);
    snprintf(x->detail, sizeof x->detail, "install=%llu", (unsigned long long)x->install);
}

/* views.open, views.push, views.update, views.publish (APPS.md §7.2): the
 * answer the views writer makes, and the view, to whom it shows, behind it. */
static void m_views(wa_ctx *x) {
    ocd_dbres *r = calloc(1, sizeof *r);
    char *answer = NULL;
    if (!r) { wa_fail(x, "internal_error"); return; }
    r->type = OCD_RES_APP_VIEW;
    int rc = ocd_dbw_views_call(x->db, x->j->wa_method, x->j->user_id, x->j->wa_args, x->j->target_user_id, r, &answer);
    ocd_mcp_buf_free(&x->b);
    memset(&x->b, 0, sizeof x->b);
    if (answer) ocd_mcp_put(&x->b, answer);
    free(answer);
    if (rc != 0) {
        ocd_dbres_free(r);
        x->ok = 0;
        snprintf(x->detail, sizeof x->detail, "views");
        return;
    }
    snprintf(x->detail, sizeof x->detail, "view=%llu", (unsigned long long)r->message_id);
    r->next = x->chain;
    x->chain = r;
}

ocd_dbres *ocd_dbw_process_webapi_read(sqlite3 *db, const ocd_job *j) {
    wa_ctx x;
    wa_begin(&x, db, j);
    switch ((ocd_webapi_method_id)j->wa_method) {
    case OCD_WA_AUTH_TEST:            m_auth_test(&x); break;
    case OCD_WA_CONV_LIST:            m_channel_list(&x, 0); break;
    case OCD_WA_USERS_CONVERSATIONS:  m_channel_list(&x, 1); break;
    case OCD_WA_CONV_INFO:            m_conv_info(&x); break;
    case OCD_WA_CONV_MEMBERS:         m_conv_members(&x); break;
    case OCD_WA_CONV_HISTORY:         m_history(&x); break;
    case OCD_WA_CONV_REPLIES:         m_replies(&x); break;
    case OCD_WA_SEARCH_MESSAGES:      m_search(&x); break;
    case OCD_WA_CHAT_PERMALINK:       m_permalink(&x); break;
    case OCD_WA_CHAT_SCHEDULED_LIST:  m_scheduled_list(&x); break;
    case OCD_WA_USERS_INFO:           m_users_info(&x, 0); break;
    case OCD_WA_BOTS_INFO:            m_bots_info(&x); break;
    case OCD_WA_USERS_PROFILE:        m_users_info(&x, 1); break;
    case OCD_WA_USERS_LIST:           m_users_list(&x); break;
    case OCD_WA_USERS_PRESENCE:       m_users_presence(&x); break;
    case OCD_WA_USERS_BY_EMAIL:       m_users_by_email(&x); break;
    case OCD_WA_UG_LIST:              m_ug_list(&x); break;
    case OCD_WA_UG_USERS_LIST:        m_ug_users_list(&x); break;
    case OCD_WA_DND_INFO:             m_dnd_info(&x); break;
    case OCD_WA_DND_TEAM:             m_dnd_team(&x); break;
    case OCD_WA_TEAM_INFO:            m_team_info(&x); break;
    case OCD_WA_EMOJI_LIST:           m_emoji_list(&x); break;
    case OCD_WA_REACT_GET:            m_reactions_get(&x); break;
    case OCD_WA_REACT_LIST:           m_reactions_list(&x); break;
    case OCD_WA_PINS_LIST:            m_pins_list(&x); break;
    case OCD_WA_BM_LIST:              m_bookmarks_list(&x); break;
    case OCD_WA_FILES_INFO:           m_files_info(&x); break;
    case OCD_WA_FILES_LIST:           m_files_list(&x); break;
    case OCD_WA_APPS_CONN_OPEN:       m_apps_conn_open(&x); break;
    case OCD_WA_REM_INFO:             m_rem_info(&x); break;
    case OCD_WA_REM_LIST:             m_rem_list(&x); break;
    case OCD_WA_TODO_LIST:            m_todo_list(&x); break;
    default:                          wa_fail(&x, "unknown_method"); break;
    }
    return wa_done(&x);
}

ocd_dbres *ocd_dbw_process_webapi_write(ocd_dbwriter *w, const ocd_job *j) {
    wa_ctx x;
    wa_begin(&x, w->db, j);
    x.w = w;
    switch ((ocd_webapi_method_id)j->wa_method) {
    case OCD_WA_CHAT_POST:            m_post(&x); break;
    case OCD_WA_CHAT_ME:              m_me(&x); break;
    case OCD_WA_CHAT_UPDATE:          m_update(&x, 0); break;
    case OCD_WA_CHAT_DELETE:          m_update(&x, 1); break;
    case OCD_WA_CHAT_SCHEDULE:        m_schedule(&x); break;
    case OCD_WA_CHAT_UNSCHEDULE:      m_unschedule(&x); break;
    case OCD_WA_REACT_ADD:            m_react(&x, 1); break;
    case OCD_WA_REACT_REMOVE:         m_react(&x, 0); break;
    case OCD_WA_PINS_ADD:             m_pin(&x, 1); break;
    case OCD_WA_PINS_REMOVE:          m_pin(&x, 0); break;
    case OCD_WA_BM_ADD:               m_bookmark(&x, 0); break;
    case OCD_WA_BM_EDIT:              m_bookmark(&x, 1); break;
    case OCD_WA_BM_REMOVE:            m_bookmark(&x, 2); break;
    case OCD_WA_UG_CREATE:            m_ug_write(&x, 1); break;
    case OCD_WA_UG_UPDATE:            m_ug_write(&x, 0); break;
    case OCD_WA_UG_DISABLE:           m_ug_disable(&x, 1); break;
    case OCD_WA_UG_ENABLE:            m_ug_disable(&x, 0); break;
    case OCD_WA_UG_USERS_UPDATE:      m_ug_users_update(&x); break;
    case OCD_WA_CONV_INVITE:          m_invite(&x); break;
    case OCD_WA_CONV_KICK:            m_kick(&x); break;
    case OCD_WA_CONV_LEAVE:           m_leave(&x); break;
    case OCD_WA_CONV_OPEN:            m_conv_open(&x); break;
    case OCD_WA_CONV_CLOSE:           m_conv_close(&x); break;
    case OCD_WA_CONV_JOIN:            m_conv_join(&x); break;
    case OCD_WA_CONV_CREATE:          m_conv_create(&x); break;
    case OCD_WA_CHAT_EPHEMERAL:       m_ephemeral(&x); break;
    case OCD_WA_CONV_RENAME:          m_conv_update(&x, OCW_CHUP_RENAME, "name"); break;
    case OCD_WA_CONV_ARCHIVE:         m_conv_update(&x, OCW_CHUP_ARCHIVE, NULL); break;
    case OCD_WA_CONV_UNARCHIVE:       m_conv_update(&x, OCW_CHUP_UNARCHIVE, NULL); break;
    case OCD_WA_CONV_TOPIC:           m_conv_update(&x, OCW_CHUP_TOPIC, "topic"); break;
    case OCD_WA_CONV_PURPOSE:         m_conv_update(&x, OCW_CHUP_DESCRIPTION, "purpose"); break;
    case OCD_WA_CONV_MARK:            m_mark(&x); break;
    case OCD_WA_FILES_UPLOAD_URL:     m_files_upload_url(&x); break;
    case OCD_WA_FILES_COMPLETE:       m_files_complete(&x); break;
    case OCD_WA_FILES_DELETE:         m_files_delete(&x); break;
    case OCD_WA_VIEWS_OPEN: case OCD_WA_VIEWS_PUSH: case OCD_WA_VIEWS_UPDATE: case OCD_WA_VIEWS_PUBLISH:
                                      m_views(&x); break;
    case OCD_WA_AUTH_REVOKE:          m_auth_revoke(&x); break;
    case OCD_WA_REM_ADD:              m_rem_add(&x); break;
    case OCD_WA_REM_COMPLETE:         m_rem_end(&x, 1); break;
    case OCD_WA_REM_DELETE:           m_rem_end(&x, 0); break;
    case OCD_WA_TODO_ADD:             m_todo_add(&x); break;
    case OCD_WA_TODO_EDIT:            m_todo_edit(&x); break;
    case OCD_WA_TODO_COMPLETE:        m_todo_complete(&x); break;
    case OCD_WA_TODO_DELETE:          m_todo_delete(&x); break;
    case OCD_WA_USERS_PROFILE_SET:    m_profile_set(&x); break;
    default: wa_fail(&x, "unknown_method"); break;
    }
    return wa_done(&x);
}
