/* The HTTP API's pure parts: see webapi.h. */

#include "ocd/webapi.h"

#include "ocd/jwt.h"     /* ocd_base64url_encode / _decode */
#include "oct/json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- a message's ts --------------------------------------------------------- */

size_t ocd_webapi_ts(char out[OCD_WEBAPI_TS_MAX], uint64_t created_ms, uint64_t id) {
    int n = snprintf(out, OCD_WEBAPI_TS_MAX, "%llu.%06llu", (unsigned long long)(created_ms / 1000u),
                     (unsigned long long)id);
    return n > 0 && n < OCD_WEBAPI_TS_MAX ? (size_t)n : 0;
}

/* Up to 20 digits at `s`, as a number: the count read, or -1 for none, too
 * many, or a value past 64 bits. */
static int digits(const char *s, size_t len, uint64_t *v) {
    size_t i = 0;
    uint64_t x = 0;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        uint64_t d = (uint64_t)(s[i] - '0');
        if (i == 20 || x > (UINT64_MAX - d) / 10u) return -1;
        x = x * 10u + d;
        i++;
    }
    if (i == 0) return -1;
    *v = x;
    return (int)i;
}

int ocd_webapi_ts_parse(const char *s, size_t len, uint64_t *sec, uint64_t *frac, int *frac_digits) {
    if (!s) return -1;
    uint64_t whole = 0, part = 0;
    int a = digits(s, len, &whole);
    if (a < 0) return -1;
    int b = 0;
    if ((size_t)a < len) {
        if (s[a] != '.') return -1;
        b = digits(s + a + 1, len - (size_t)a - 1, &part);
        if (b < 0 || (size_t)a + 1 + (size_t)b != len) return -1;
    }
    *sec = whole;
    *frac = part;
    *frac_digits = b;
    return 0;
}

int ocd_webapi_ts_names(uint64_t sec, uint64_t frac, int frac_digits, uint64_t id, uint64_t created_ms) {
    return frac_digits >= 6 && frac == id && sec == created_ms / 1000u;
}

/* --- ids -------------------------------------------------------------------- */

int ocd_webapi_id(const char *s, size_t len, char kind, uint64_t *id) {
    if (!s || len < 2 || s[0] != kind) return -1;
    uint64_t v = 0;
    int n = digits(s + 1, len - 1, &v);
    if (n < 0 || (size_t)n != len - 1) return -1;
    *id = v;
    return 0;
}

/* --- the arguments ---------------------------------------------------------- */

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Percent-decode a form's part ('+' a space) into a new string: NULL when it
 * is malformed, holds a NUL, or memory runs out. */
static char *form_decode(const char *s, size_t n, size_t *outlen) {
    char *o = malloc(n + 1);
    if (!o) return NULL;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '+') c = ' ';
        else if (c == '%') {
            if (i + 2 >= n) { free(o); return NULL; }
            int h = hexval(s[i + 1]), l = hexval(s[i + 2]);
            if (h < 0 || l < 0) { free(o); return NULL; }
            c = (char)(h * 16 + l);
            i += 2;
        }
        if (c == '\0') { free(o); return NULL; }
        o[k++] = c;
    }
    o[k] = '\0';
    if (outlen) *outlen = k;
    return o;
}

static int has_arg(const ocd_webapi_args *a, const char *name) {
    for (size_t i = 0; i < a->n; i++)
        if (strcmp(a->a[i].name, name) == 0) return 1;
    return 0;
}

/* Add `name` = `value` (both taken), keeping a first value: 0, or -1 when the
 * table is full (both freed). */
static int add_arg(ocd_webapi_args *a, char *name, char *value, size_t vlen) {
    if (has_arg(a, name)) { free(name); free(value); return 0; }
    if (a->n == OCD_WEBAPI_ARGS_MAX) { free(name); free(value); return -1; }
    a->a[a->n].name = name;
    a->a[a->n].value = value;
    a->a[a->n].value_len = vlen;
    a->n++;
    return 0;
}

static int read_form(const char *s, size_t n, ocd_webapi_args *out) {
    size_t i = 0;
    while (i < n) {
        size_t e = i;
        while (e < n && s[e] != '&') e++;
        if (e > i) {
            size_t eq = i;
            while (eq < e && s[eq] != '=') eq++;
            size_t nl = 0, vl = 0;
            char *name = form_decode(s + i, eq - i, &nl);
            char *value = form_decode(eq < e ? s + eq + 1 : "", eq < e ? e - eq - 1 : 0, &vl);
            if (!name || !value || !nl) { free(name); free(value); return -1; }
            if (add_arg(out, name, value, vl) != 0) return -1;
        }
        i = e + 1;
    }
    return 0;
}

static int read_json(const char *s, size_t n, ocd_webapi_args *out) {
    oct_json d;
    if (oct_json_parse(&d, s, n) != 0) return -1;
    int rc = -1;
    if (d.n < 1 || d.t[0].type != JSMN_OBJECT) goto done;
    for (int i = 1; i < d.n;) {
        if (d.t[i].type != JSMN_STRING || i + 1 >= d.n) goto done;
        size_t kraw = (size_t)(d.t[i].end - d.t[i].start);
        char *name = malloc(kraw + 1);
        if (!name || oct_json_str(&d, i, name, kraw + 1) != 0 || !name[0]) { free(name); goto done; }
        int v = i + 1;
        const jsmntok_t *t = &d.t[v];
        size_t raw = (size_t)(t->end - t->start);
        char *value = malloc(raw + 1);
        size_t vl = 0;
        if (!value) { free(name); goto done; }
        if (t->type == JSMN_STRING) {
            long u = oct_json_unescape(s + t->start, raw, value, raw + 1);
            if (u < 0 || memchr(value, '\0', (size_t)u)) { free(name); free(value); goto done; }
            vl = (size_t)u;
        } else {
            memcpy(value, s + t->start, raw);
            vl = raw;
        }
        value[vl] = '\0';
        if (add_arg(out, name, value, vl) != 0) goto done;
        i = oct_json_skip(&d, v);
    }
    rc = 0;
done:
    oct_json_free(&d);
    return rc;
}

int ocd_webapi_args_read(const char *query, size_t qlen, const char *body, size_t blen, int is_json, int is_form,
                        ocd_webapi_args *out) {
    memset(out, 0, sizeof *out);
    if (query && qlen && read_form(query, qlen, out) != 0) return -1;
    if (!body || !blen) return 0;
    if (is_json) return read_json(body, blen, out);
    if (is_form) return read_form(body, blen, out);
    return -1;
}

void ocd_webapi_args_free(ocd_webapi_args *a) {
    for (size_t i = 0; i < a->n; i++) { free(a->a[i].name); free(a->a[i].value); }
    a->n = 0;
}

const char *ocd_webapi_get(const ocd_webapi_args *a, const char *name, size_t *len) {
    for (size_t i = 0; i < a->n; i++)
        if (strcmp(a->a[i].name, name) == 0) {
            if (len) *len = a->a[i].value_len;
            return a->a[i].value;
        }
    return NULL;
}

int ocd_webapi_arg_u64(const ocd_webapi_args *a, const char *name, uint64_t *v) {
    size_t n = 0;
    const char *s = ocd_webapi_get(a, name, &n);
    if (!s) return 1;
    uint64_t x = 0;
    int k = digits(s, n, &x);
    if (k < 0 || (size_t)k != n) return -1;
    *v = x;
    return 0;
}

int ocd_webapi_arg_bool(const ocd_webapi_args *a, const char *name, int dflt) {
    const char *s = ocd_webapi_get(a, name, NULL);
    if (!s) return dflt;
    if (!strcmp(s, "true") || !strcmp(s, "1")) return 1;
    if (!strcmp(s, "false") || !strcmp(s, "0")) return 0;
    return -1;
}

int ocd_webapi_arg_id(const ocd_webapi_args *a, const char *name, char kind, uint64_t *id) {
    size_t n = 0;
    const char *s = ocd_webapi_get(a, name, &n);
    if (!s) return 1;
    return ocd_webapi_id(s, n, kind, id) == 0 ? 0 : -1;
}

/* --- the methods ------------------------------------------------------------ */

#define R OCD_WEBAPI_READ
#define S OCD_WEBAPI_SEARCH
#define P OCD_WEBAPI_POST
#define F OCD_WEBAPI_FREE

static const ocd_webapi_method METHODS[] = {
    { "auth.test",                     OCD_WA_AUTH_TEST,          NULL,                NULL,              F },
    { "api.test",                      OCD_WA_API_TEST,           NULL,                NULL,              F },
    { "chat.postMessage",              OCD_WA_CHAT_POST,          "chat:write",        NULL,              P },
    { "chat.update",                   OCD_WA_CHAT_UPDATE,        "chat:write",        NULL,              P },
    { "chat.delete",                   OCD_WA_CHAT_DELETE,        "chat:write",        NULL,              P },
    { "chat.postEphemeral",            OCD_WA_CHAT_EPHEMERAL,     "chat:write",        NULL,              P },
    { "chat.scheduleMessage",          OCD_WA_CHAT_SCHEDULE,      "chat:write",        NULL,              P },
    { "chat.deleteScheduledMessage",   OCD_WA_CHAT_UNSCHEDULE,    "chat:write",        NULL,              P },
    { "chat.scheduledMessages.list",   OCD_WA_CHAT_SCHEDULED_LIST, "chat:write",       NULL,              R },
    { "chat.getPermalink",             OCD_WA_CHAT_PERMALINK,     NULL,                NULL,              R },
    { "conversations.list",            OCD_WA_CONV_LIST,          "channels:read",     "groups:read",     R },
    { "conversations.info",            OCD_WA_CONV_INFO,          "channels:read",     "groups:read",     R },
    { "conversations.members",         OCD_WA_CONV_MEMBERS,       "channels:read",     "groups:read",     R },
    { "users.conversations",           OCD_WA_USERS_CONVERSATIONS, "channels:read",    "groups:read",     R },
    { "conversations.history",         OCD_WA_CONV_HISTORY,       "channels:history",  "groups:history",  R },
    { "conversations.replies",         OCD_WA_CONV_REPLIES,       "channels:history",  "groups:history",  R },
    { "search.messages",               OCD_WA_SEARCH_MESSAGES,    "channels:history",  "groups:history",  S },
    { "conversations.invite",          OCD_WA_CONV_INVITE,        "channels:manage",   "groups:write",    P },
    { "conversations.kick",            OCD_WA_CONV_KICK,          "channels:manage",   "groups:write",    P },
    { "conversations.leave",           OCD_WA_CONV_LEAVE,         "channels:manage",   "groups:write",    P },
    { "conversations.rename",          OCD_WA_CONV_RENAME,        "channels:manage",   "groups:write",    P },
    { "conversations.archive",         OCD_WA_CONV_ARCHIVE,       "channels:manage",   "groups:write",    P },
    { "conversations.unarchive",       OCD_WA_CONV_UNARCHIVE,     "channels:manage",   "groups:write",    P },
    { "conversations.setTopic",        OCD_WA_CONV_TOPIC,         "channels:manage",   "groups:write",    P },
    { "conversations.setPurpose",      OCD_WA_CONV_PURPOSE,       "channels:manage",   "groups:write",    P },
    { "conversations.mark",            OCD_WA_CONV_MARK,          "channels:manage",   "groups:write",    P },
    { "users.info",                    OCD_WA_USERS_INFO,         "users:read",        NULL,              R },
    { "users.list",                    OCD_WA_USERS_LIST,         "users:read",        NULL,              R },
    { "users.getPresence",             OCD_WA_USERS_PRESENCE,     "users:read",        NULL,              R },
    { "users.lookupByEmail",           OCD_WA_USERS_BY_EMAIL,     "users:read.email",  NULL,              R },
    { "users.profile.get",             OCD_WA_USERS_PROFILE,      "users.profile:read", NULL,             R },
    { "usergroups.list",               OCD_WA_UG_LIST,            "usergroups:read",   NULL,              R },
    { "usergroups.users.list",         OCD_WA_UG_USERS_LIST,      "usergroups:read",   NULL,              R },
    { "usergroups.create",             OCD_WA_UG_CREATE,          "usergroups:write",  NULL,              P },
    { "usergroups.update",             OCD_WA_UG_UPDATE,          "usergroups:write",  NULL,              P },
    { "usergroups.disable",            OCD_WA_UG_DISABLE,         "usergroups:write",  NULL,              P },
    { "usergroups.enable",             OCD_WA_UG_ENABLE,          "usergroups:write",  NULL,              P },
    { "usergroups.users.update",       OCD_WA_UG_USERS_UPDATE,    "usergroups:write",  NULL,              P },
    { "dnd.info",                      OCD_WA_DND_INFO,           "dnd:read",          NULL,              R },
    { "dnd.teamInfo",                  OCD_WA_DND_TEAM,           "dnd:read",          NULL,              R },
    { "reactions.get",                 OCD_WA_REACT_GET,          "reactions:read",    NULL,              R },
    { "reactions.list",                OCD_WA_REACT_LIST,         "reactions:read",    NULL,              R },
    { "reactions.add",                 OCD_WA_REACT_ADD,          "reactions:write",   NULL,              P },
    { "reactions.remove",              OCD_WA_REACT_REMOVE,       "reactions:write",   NULL,              P },
    { "pins.list",                     OCD_WA_PINS_LIST,          "pins:read",         NULL,              R },
    { "pins.add",                      OCD_WA_PINS_ADD,           "pins:write",        NULL,              P },
    { "pins.remove",                   OCD_WA_PINS_REMOVE,        "pins:write",        NULL,              P },
    { "bookmarks.list",                OCD_WA_BM_LIST,            "bookmarks:read",    NULL,              R },
    { "bookmarks.add",                 OCD_WA_BM_ADD,             "bookmarks:write",   NULL,              P },
    { "bookmarks.edit",                OCD_WA_BM_EDIT,            "bookmarks:write",   NULL,              P },
    { "bookmarks.remove",              OCD_WA_BM_REMOVE,          "bookmarks:write",   NULL,              P },
    { "files.list",                    OCD_WA_FILES_LIST,         "files:read",        NULL,              R },
    { "files.info",                    OCD_WA_FILES_INFO,         "files:read",        NULL,              R },
    { "files.getUploadURLExternal",    OCD_WA_FILES_UPLOAD_URL,   "files:write",       NULL,              P },
    { "files.completeUploadExternal",  OCD_WA_FILES_COMPLETE,     "files:write",       NULL,              P },
    { "files.delete",                  OCD_WA_FILES_DELETE,       "files:write",       NULL,              P },
    { "team.info",                     OCD_WA_TEAM_INFO,          "team:read",         NULL,              R },
    { "emoji.list",                    OCD_WA_EMOJI_LIST,         "emoji:read",        NULL,              R },
    /* An app's bot's alone (ocd_webapi_bot_only). A DM of two asks `im:write`,
     * of more `mpim:write`: the job tells which. */
    { "conversations.open",            OCD_WA_CONV_OPEN,          "im:write",          "mpim:write",      P },
    { "conversations.close",           OCD_WA_CONV_CLOSE,         "im:write",          "mpim:write",      P },
    { "conversations.join",            OCD_WA_CONV_JOIN,          "channels:join",     NULL,              P },
    { "conversations.create",          OCD_WA_CONV_CREATE,        "channels:manage",   "groups:write",    P },
    { "apps.connections.open",         OCD_WA_APPS_CONN_OPEN,     NULL,                NULL,              R },
    /* A bot's views (APPS.md §7.2): a modal opened or pushed with a
     * trigger_id, a view updated, a person's Home tab published. */
    { "views.open",                    OCD_WA_VIEWS_OPEN,         NULL,                NULL,              P },
    { "views.push",                    OCD_WA_VIEWS_PUSH,         NULL,                NULL,              P },
    { "views.update",                  OCD_WA_VIEWS_UPDATE,       NULL,                NULL,              P },
    { "views.publish",                 OCD_WA_VIEWS_PUBLISH,      NULL,                NULL,              P },
    /* An app's bot, as the convention describes one; a /me message. */
    { "bots.info",                     OCD_WA_BOTS_INFO,          "users:read",        NULL,              R },
    { "chat.meMessage",                OCD_WA_CHAT_ME,            "chat:write",        NULL,              P },
};

#undef R
#undef S
#undef P
#undef F

_Static_assert(sizeof METHODS / sizeof METHODS[0] == OCD_WA_N - 1, "a method with no row, or a row with no method");

int ocd_webapi_bot_only(ocd_webapi_method_id id) {
    return id == OCD_WA_CONV_OPEN || id == OCD_WA_CONV_CLOSE || id == OCD_WA_CONV_JOIN || id == OCD_WA_CONV_CREATE ||
           id == OCD_WA_VIEWS_OPEN || id == OCD_WA_VIEWS_PUSH || id == OCD_WA_VIEWS_UPDATE || id == OCD_WA_VIEWS_PUBLISH;
}

int ocd_webapi_app_level_only(ocd_webapi_method_id id) { return id == OCD_WA_APPS_CONN_OPEN; }

int ocd_webapi_dm_scopes(ocd_webapi_method_id id, const char **im, const char **mpim) {
    if (id == OCD_WA_CONV_LIST || id == OCD_WA_USERS_CONVERSATIONS || id == OCD_WA_CONV_INFO || id == OCD_WA_CONV_MEMBERS) {
        *im = "im:read"; *mpim = "mpim:read";
        return 1;
    }
    if (id == OCD_WA_CONV_HISTORY || id == OCD_WA_CONV_REPLIES) {
        *im = "im:history"; *mpim = "mpim:history";
        return 1;
    }
    *im = *mpim = NULL;
    return 0;
}

const ocd_webapi_method *ocd_webapi_method_find(const char *name, size_t len) {
    if (!name) return NULL;
    for (size_t i = 0; i < sizeof METHODS / sizeof METHODS[0]; i++)
        if (strlen(METHODS[i].name) == len && memcmp(METHODS[i].name, name, len) == 0) return &METHODS[i];
    return NULL;
}

const ocd_webapi_method *ocd_webapi_method_at(size_t i) {
    return i < sizeof METHODS / sizeof METHODS[0] ? &METHODS[i] : NULL;
}

/* --- cursors ---------------------------------------------------------------- */

static size_t cursor_of(char out[OCD_WEBAPI_CURSOR_MAX], const char *plain, size_t n) {
    if (n * 4 / 3 + 4 >= OCD_WEBAPI_CURSOR_MAX) { out[0] = '\0'; return 0; }
    size_t k = ocd_base64url_encode((const uint8_t *)plain, n, out);
    out[k] = '\0';
    return k;
}

/* A cursor's text, decoded into `plain`: its length, or -1. */
static long cursor_plain(const char *s, size_t len, char *plain, size_t cap) {
    if (!s || !len) return -1;
    long n = ocd_base64url_decode(s, len, (uint8_t *)plain, cap - 1);
    if (n <= 0) return -1;
    plain[n] = '\0';
    return n;
}

size_t ocd_webapi_cursor(char out[OCD_WEBAPI_CURSOR_MAX], char kind, uint64_t a, uint64_t b) {
    char plain[64];
    int n = snprintf(plain, sizeof plain, "%c:%llu:%llu", kind, (unsigned long long)a, (unsigned long long)b);
    return n > 0 ? cursor_of(out, plain, (size_t)n) : 0;
}

int ocd_webapi_cursor_read(const char *s, size_t len, char kind, uint64_t *a, uint64_t *b) {
    char plain[64];
    long n = cursor_plain(s, len, plain, sizeof plain);
    if (n < 5 || plain[0] != kind || plain[1] != ':') return -1;
    const char *p = plain + 2;
    const char *colon = strchr(p, ':');
    if (!colon) return -1;
    uint64_t x = 0, y = 0;
    int k = digits(p, (size_t)(colon - p), &x);
    if (k < 0 || p + k != colon) return -1;
    size_t rest = strlen(colon + 1);
    k = digits(colon + 1, rest, &y);
    if (k < 0 || (size_t)k != rest) return -1;
    *a = x;
    *b = y;
    return 0;
}

size_t ocd_webapi_cursor_rank(char out[OCD_WEBAPI_CURSOR_MAX], double rank, uint64_t id) {
    char plain[64];
    int n = snprintf(plain, sizeof plain, "r:%.17g:%llu", rank, (unsigned long long)id);
    return n > 0 && (size_t)n < sizeof plain ? cursor_of(out, plain, (size_t)n) : 0;
}

int ocd_webapi_cursor_rank_read(const char *s, size_t len, double *rank, uint64_t *id) {
    char plain[64];
    long n = cursor_plain(s, len, plain, sizeof plain);
    if (n < 5 || plain[0] != 'r' || plain[1] != ':') return -1;
    double r = 0;
    unsigned long long x = 0;
    char tail = 0;
    if (sscanf(plain + 2, "%lf:%llu%c", &r, &x, &tail) != 2) return -1;
    *rank = r;
    *id = x;
    return 0;
}

/* --- answers ---------------------------------------------------------------- */

void ocd_webapi_open(ocd_mcp_buf *b) { ocd_mcp_put(b, "{\"ok\":true"); }

void ocd_webapi_close_cursor(ocd_mcp_buf *b, const char *next) {
    ocd_mcp_put(b, ",\"response_metadata\":{\"next_cursor\":");
    ocd_mcp_put_str(b, next ? next : "", next ? strlen(next) : 0);
    ocd_mcp_put(b, "}}");
}

void ocd_webapi_close(ocd_mcp_buf *b) { ocd_mcp_put(b, "}"); }

void ocd_webapi_error(ocd_mcp_buf *b, const char *code) {
    ocd_mcp_put(b, "{\"ok\":false,\"error\":");
    ocd_mcp_put_str(b, code, strlen(code));
    ocd_mcp_put(b, "}");
}

void ocd_webapi_missing_scope(ocd_mcp_buf *b, const char *needed, const char *provided) {
    ocd_mcp_put(b, "{\"ok\":false,\"error\":\"missing_scope\",\"needed\":");
    ocd_mcp_put_str(b, needed, strlen(needed));
    /* The token's scopes, as the convention lists them: by commas. */
    ocd_mcp_put(b, ",\"provided\":\"");
    for (const char *p = provided ? provided : ""; *p; p++) {
        char c = *p == ' ' ? ',' : *p;
        if (c == '"' || c == '\\' || (unsigned char)c < 0x20) continue;
        ocd_mcp_putn(b, &c, 1);
    }
    ocd_mcp_put(b, "\"}");
}

size_t ocd_webapi_limit_headers(char *out, size_t cap, unsigned limit, unsigned remaining, unsigned reset_s) {
    int n = snprintf(out, cap, "RateLimit-Limit: %u\r\nRateLimit-Remaining: %u\r\nRateLimit-Reset: %u\r\n", limit,
                     remaining, reset_s);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

const char *ocd_webapi_mime_for(const char *name, size_t len) {
    static const struct { const char *ext, *mime; } T[] = {
        { "png", "image/png" },   { "jpg", "image/jpeg" }, { "jpeg", "image/jpeg" },
        { "gif", "image/gif" },   { "bmp", "image/bmp" },  { "webp", "image/webp" },
        { "svg", "image/svg+xml" },
        { "pdf", "application/pdf" },
        { "txt", "text/plain" },  { "md",  "text/markdown" }, { "csv", "text/csv" },
        { "log", "text/plain" },
        { "json", "application/json" }, { "xml", "application/xml" },
        { "zip", "application/zip" },   { "gz",  "application/gzip" },
        { "mp4", "video/mp4" },   { "webm", "video/webm" },
        { "mp3", "audio/mpeg" },  { "wav",  "audio/wav" },  { "ogg", "audio/ogg" },
    };
    size_t dot = len;
    for (size_t i = 0; i < len; i++) if (name[i] == '.') dot = i;
    if (dot == len) return "application/octet-stream";
    const char *e = name + dot + 1;
    size_t el = len - dot - 1;
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        size_t k = 0;
        while (k < el && T[i].ext[k] && (e[k] | 0x20) == T[i].ext[k]) k++;
        if (k == el && !T[i].ext[k]) return T[i].mime;
    }
    return "application/octet-stream";
}
