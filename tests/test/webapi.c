/* The HTTP API's pure parts (libs/openchimed/src/ocd/webapi.c, docs/details/API.md):
 * a message's ts written, and a ts or a plain time read back; ids; a request's
 * arguments from a query, a form or JSON; the method table; cursors; and the
 * answers, errors and limit headers. */

#include "ocd/webapi.h"
#include "oct/blocks.h"
#include "ocw/scopes.h"
#include "check.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int parse(const char *s, uint64_t *sec, uint64_t *frac, int *nd) {
    return ocd_webapi_ts_parse(s, strlen(s), sec, frac, nd);
}

static void test_ts(void) {
    char ts[OCD_WEBAPI_TS_MAX];
    /* The second it was posted, then the id padded to six digits. */
    CHECK(ocd_webapi_ts(ts, 1730295731482ull, 90211) == 17 && strcmp(ts, "1730295731.090211") == 0);
    CHECK(ocd_webapi_ts(ts, 1730295731999ull, 7) > 0 && strcmp(ts, "1730295731.000007") == 0);
    /* An id past six digits keeps every digit. */
    CHECK(ocd_webapi_ts(ts, 1730295731000ull, 12345678) > 0 && strcmp(ts, "1730295731.12345678") == 0);

    uint64_t sec = 0, frac = 0;
    int nd = 0;
    /* Read back, it names its message, and only in its own second. */
    CHECK(parse("1730295731.090211", &sec, &frac, &nd) == 0 && sec == 1730295731u && frac == 90211 && nd == 6);
    CHECK(ocd_webapi_ts_names(sec, frac, nd, 90211, 1730295731482ull));
    CHECK(!ocd_webapi_ts_names(sec, frac, nd, 90211, 1730295732000ull));
    CHECK(!ocd_webapi_ts_names(sec, frac, nd, 90212, 1730295731482ull));
    CHECK(parse("1730295731.12345678", &sec, &frac, &nd) == 0 && frac == 12345678 && nd == 8);
    CHECK(ocd_webapi_ts_names(sec, frac, nd, 12345678, 1730295731000ull));

    /* A plain time: whole seconds, or a fraction too short to be a ts. */
    CHECK(parse("1730292131", &sec, &frac, &nd) == 0 && sec == 1730292131u && nd == 0);
    CHECK(!ocd_webapi_ts_names(sec, frac, nd, 0, 1730292131000ull));
    CHECK(parse("1730292131.123", &sec, &frac, &nd) == 0 && frac == 123 && nd == 3);
    CHECK(!ocd_webapi_ts_names(sec, frac, nd, 123, 1730292131000ull));

    /* Anything else is refused. */
    const char *bad[] = { "", ".5", "5.", "1.2.3", "-1", "+1", "1e9", " 1", "1 ", "abc",
                          "123456789012345678901", "1.123456789012345678901" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) CHECK(parse(bad[i], &sec, &frac, &nd) == -1);
    CHECK(ocd_webapi_ts_parse(NULL, 0, &sec, &frac, &nd) == -1);
}

static void test_ids(void) {
    uint64_t id = 0;
    CHECK(ocd_webapi_id("U42", 3, 'U', &id) == 0 && id == 42);
    CHECK(ocd_webapi_id("C7", 2, 'C', &id) == 0 && id == 7);
    CHECK(ocd_webapi_id("C7", 2, 'U', &id) == -1);
    CHECK(ocd_webapi_id("U", 1, 'U', &id) == -1);
    CHECK(ocd_webapi_id("U4x", 3, 'U', &id) == -1);
    CHECK(ocd_webapi_id("S0", 2, 'S', &id) == -1 && ocd_webapi_id("C000", 4, 'C', &id) == -1);   /* no row is 0 */
    CHECK(ocd_webapi_id("42", 2, 'U', &id) == -1);
    CHECK(ocd_webapi_id("U99999999999999999999", 21, 'U', &id) == -1);   /* past 64 bits */
}

/* Blocks as the web API gives them back: as sent, but a layout without a
 * fallback given "fallback":[]; nothing else touched. */
static void test_blocks_read_back(void) {
    static const char WITH[] = "[{\"type\":\"layout\",\"label\":\"Board\",\"rows\":[{\"items\":[{\"block\":{\"type\":\"divider\"}}]}],\"fallback\":[{\"type\":\"section\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"Board\"}}]}]";
    char *t = oct_blocks_read_back(WITH, strlen(WITH));
    CHECK(t && !strcmp(t, WITH));
    free(t);
    static const char NONE[] = "[{\"type\":\"layout\",\"label\":\"Board\",\"rows\":[{\"items\":[{\"block\":{\"type\":\"divider\"}}]}]}]";
    t = oct_blocks_read_back(NONE, strlen(NONE));
    CHECK(t && !strcmp(t, "[{\"type\":\"layout\",\"label\":\"Board\",\"rows\":[{\"items\":[{\"block\":{\"type\":\"divider\"}}]}],\"fallback\":[]}]"));
    free(t);
    t = oct_blocks_read_back("[{\"type\":\"layout\"}]", 19);
    CHECK(t && !strcmp(t, "[{\"type\":\"layout\",\"fallback\":[]}]"));
    free(t);
    t = oct_blocks_read_back("[{\"type\":\"divider\"}]", 20);
    CHECK(t && !strcmp(t, "[{\"type\":\"divider\"}]"));
    free(t);
    CHECK(oct_blocks_read_back("[{", 2) == NULL);
}

static void test_args(void) {
    ocd_webapi_args a;
    size_t n = 0;
    /* A form: decoded, '+' a space, the first of a name twice. */
    const char *form = "channel=C7&text=ship+it%2C+%3C%40U42%3E&text=again&thread_ts=1730295731.090211";
    CHECK(ocd_webapi_args_read(NULL, 0, form, strlen(form), 0, 1, &a) == 0 && a.n == 3);
    CHECK(strcmp(ocd_webapi_get(&a, "text", &n), "ship it, <@U42>") == 0 && n == 15);
    uint64_t ch = 0;
    CHECK(ocd_webapi_arg_id(&a, "channel", 'C', &ch) == 0 && ch == 7);
    CHECK(ocd_webapi_arg_id(&a, "user", 'U', &ch) == 1);
    CHECK(ocd_webapi_get(&a, "missing", NULL) == NULL);
    ocd_webapi_args_free(&a);

    /* A query, then a JSON body: strings unescaped, numbers and literals as
     * their text, objects and arrays as their JSON. */
    const char *q = "limit=20&cursor=abc";
    const char *js = "{\"channel\":\"C7\",\"text\":\"a \\\"quote\\\"\\n\",\"limit\":99,"
                     "\"unfurl_links\":false,\"blocks\":[{\"type\":\"divider\"}],\"meta\":{\"a\":1}}";
    CHECK(ocd_webapi_args_read(q, strlen(q), js, strlen(js), 1, 0, &a) == 0);
    uint64_t lim = 0;
    CHECK(ocd_webapi_arg_u64(&a, "limit", &lim) == 0 && lim == 20);        /* the query's comes first */
    CHECK(strcmp(ocd_webapi_get(&a, "text", NULL), "a \"quote\"\n") == 0);
    CHECK(ocd_webapi_arg_bool(&a, "unfurl_links", 1) == 0);
    CHECK(ocd_webapi_arg_bool(&a, "absent", 1) == 1 && ocd_webapi_arg_bool(&a, "absent", 0) == 0);
    CHECK(strcmp(ocd_webapi_get(&a, "blocks", NULL), "[{\"type\":\"divider\"}]") == 0);
    CHECK(strcmp(ocd_webapi_get(&a, "meta", NULL), "{\"a\":1}") == 0);
    CHECK(ocd_webapi_arg_bool(&a, "channel", 0) == -1);
    CHECK(ocd_webapi_arg_u64(&a, "channel", &lim) == -1);
    ocd_webapi_args_free(&a);

    /* Refused: a body neither JSON nor a form, a JSON that is no object, a
     * broken escape, a NUL, too many arguments. */
    CHECK(ocd_webapi_args_read(NULL, 0, "hello", 5, 0, 0, &a) == -1); ocd_webapi_args_free(&a);
    CHECK(ocd_webapi_args_read(NULL, 0, "[1,2]", 5, 1, 0, &a) == -1); ocd_webapi_args_free(&a);
    CHECK(ocd_webapi_args_read(NULL, 0, "{\"a\":", 5, 1, 0, &a) == -1); ocd_webapi_args_free(&a);
    CHECK(ocd_webapi_args_read(NULL, 0, "a=%4", 4, 0, 1, &a) == -1); ocd_webapi_args_free(&a);
    CHECK(ocd_webapi_args_read(NULL, 0, "a=%zz", 5, 0, 1, &a) == -1); ocd_webapi_args_free(&a);
    CHECK(ocd_webapi_args_read(NULL, 0, "a=%00", 5, 0, 1, &a) == -1); ocd_webapi_args_free(&a);
    CHECK(ocd_webapi_args_read(NULL, 0, "=x", 2, 0, 1, &a) == -1); ocd_webapi_args_free(&a);
    char many[1024] = "";
    size_t at = 0;
    for (int i = 0; i <= OCD_WEBAPI_ARGS_MAX; i++) at += (size_t)snprintf(many + at, sizeof many - at, "%sa%d=1", i ? "&" : "", i);
    CHECK(ocd_webapi_args_read(NULL, 0, many, at, 0, 1, &a) == -1); ocd_webapi_args_free(&a);
    /* No body at all is no arguments, not an error. */
    CHECK(ocd_webapi_args_read(NULL, 0, NULL, 0, 0, 0, &a) == 0 && a.n == 0); ocd_webapi_args_free(&a);
}

static void test_methods(void) {
    size_t n = 0;
    for (const ocd_webapi_method *m; (m = ocd_webapi_method_at(n)); n++) {
        CHECK(ocd_webapi_method_find(m->name, strlen(m->name)) == m);
        /* Every scope a method needs is in the catalog a token is minted from. */
        CHECK(!m->scope || ocw_scope_find(m->scope, strlen(m->scope)));
        CHECK(!m->scope_private || ocw_scope_find(m->scope_private, strlen(m->scope_private)));
        CHECK(m->id > 0 && m->id < OCD_WA_N);
    }
    CHECK(n == (size_t)OCD_WA_N - 1);
    const ocd_webapi_method *m = ocd_webapi_method_find("chat.postMessage", 16);
    CHECK(m && m->bucket == OCD_WEBAPI_POST && strcmp(m->scope, "chat:write") == 0);
    m = ocd_webapi_method_find("conversations.history", 21);
    CHECK(m && m->bucket == OCD_WEBAPI_READ && strcmp(m->scope_private, "groups:history") == 0);
    m = ocd_webapi_method_find("search.messages", 15);
    CHECK(m && m->bucket == OCD_WEBAPI_SEARCH);
    m = ocd_webapi_method_find("auth.test", 9);
    CHECK(m && !m->scope && m->bucket == OCD_WEBAPI_FREE);
    CHECK(ocd_webapi_method_find("chat.postmessage", 16) == NULL);
    /* An app's bot's alone: in the table, and kept from an agent's token. */
    m = ocd_webapi_method_find("conversations.open", 18);
    CHECK(m && m->bucket == OCD_WEBAPI_POST && strcmp(m->scope, "im:write") == 0 && strcmp(m->scope_private, "mpim:write") == 0);
    CHECK(ocd_webapi_bot_only(m->id));
    m = ocd_webapi_method_find("conversations.join", 18);
    CHECK(m && strcmp(m->scope, "channels:join") == 0 && ocd_webapi_bot_only(m->id));
    m = ocd_webapi_method_find("conversations.create", 20);
    CHECK(m && ocd_webapi_bot_only(m->id) && !ocd_webapi_bot_only(OCD_WA_CHAT_POST) && !ocd_webapi_bot_only(OCD_WA_CHAT_EPHEMERAL));
    CHECK(ocd_webapi_method_find(NULL, 0) == NULL);
    /* A bot described, and a /me message, as the convention has them. */
    m = ocd_webapi_method_find("bots.info", 9);
    CHECK(m && m->id == OCD_WA_BOTS_INFO && m->bucket == OCD_WEBAPI_READ && strcmp(m->scope, "users:read") == 0 &&
          !ocd_webapi_bot_only(m->id));
    /* A bot reads its DMs by the DM scopes; nothing else does. */
    const char *im = NULL, *mp = NULL;
    CHECK(ocd_webapi_dm_scopes(OCD_WA_CONV_LIST, &im, &mp) && strcmp(im, "im:read") == 0 && strcmp(mp, "mpim:read") == 0);
    CHECK(ocd_webapi_dm_scopes(OCD_WA_USERS_CONVERSATIONS, &im, &mp) && strcmp(im, "im:read") == 0);
    CHECK(ocd_webapi_dm_scopes(OCD_WA_CONV_HISTORY, &im, &mp) && strcmp(im, "im:history") == 0 && strcmp(mp, "mpim:history") == 0);
    CHECK(ocd_webapi_dm_scopes(OCD_WA_CONV_REPLIES, &im, &mp) && !ocd_webapi_dm_scopes(OCD_WA_CHAT_POST, &im, &mp) && !im && !mp);
    CHECK(ocw_scope_find("im:read", 7) && ocw_scope_find("mpim:read", 9) && ocw_scope_find("mpim:history", 12));
    m = ocd_webapi_method_find("chat.meMessage", 14);
    CHECK(m && m->id == OCD_WA_CHAT_ME && m->bucket == OCD_WEBAPI_POST && strcmp(m->scope, "chat:write") == 0);
}

static void test_cursors(void) {
    char c[OCD_WEBAPI_CURSOR_MAX];
    uint64_t a = 0, b = 0;
    CHECK(ocd_webapi_cursor(c, 'h', 90211, 7) > 0 && !strchr(c, ':'));
    CHECK(ocd_webapi_cursor_read(c, strlen(c), 'h', &a, &b) == 0 && a == 90211 && b == 7);
    CHECK(ocd_webapi_cursor_read(c, strlen(c), 'u', &a, &b) == -1);       /* another list's */
    CHECK(ocd_webapi_cursor_read("bm90IGEgY3Vyc29y", 16, 'h', &a, &b) == -1);
    CHECK(ocd_webapi_cursor_read("", 0, 'h', &a, &b) == -1);
    double r = 0;
    CHECK(ocd_webapi_cursor_rank(c, -1.25, 42) > 0);
    CHECK(ocd_webapi_cursor_rank_read(c, strlen(c), &r, &a) == 0 && r == -1.25 && a == 42);
    CHECK(ocd_webapi_cursor_read(c, strlen(c), 'h', &a, &b) == -1);
}

/* An upload's type, from its name, as a client declares it. */
static void test_mime(void) {
    CHECK(strcmp(ocd_webapi_mime_for("a.png", 5), "image/png") == 0);
    CHECK(strcmp(ocd_webapi_mime_for("Photo.JPEG", 10), "image/jpeg") == 0);
    CHECK(strcmp(ocd_webapi_mime_for("clip.mp4", 8), "video/mp4") == 0);
    CHECK(strcmp(ocd_webapi_mime_for("x.tar.gz", 8), "application/gzip") == 0);
    CHECK(strcmp(ocd_webapi_mime_for("report.pdfx", 11), "application/octet-stream") == 0);
    CHECK(strcmp(ocd_webapi_mime_for("README", 6), "application/octet-stream") == 0);
    CHECK(strcmp(ocd_webapi_mime_for("a.png.exe", 5), "image/png") == 0);   /* only `len` bytes are the name */
    CHECK(strcmp(ocd_webapi_mime_for("trailing.", 9), "application/octet-stream") == 0);
}

static void test_answers(void) {
    ocd_mcp_buf b = { 0 };
    ocd_webapi_open(&b);
    ocd_mcp_put(&b, ",\"x\":1");
    ocd_webapi_close_cursor(&b, "abc");
    CHECK(b.p && strcmp(b.p, "{\"ok\":true,\"x\":1,\"response_metadata\":{\"next_cursor\":\"abc\"}}") == 0);
    ocd_mcp_buf_free(&b);
    memset(&b, 0, sizeof b);
    ocd_webapi_error(&b, "channel_not_found");
    CHECK(b.p && strcmp(b.p, "{\"ok\":false,\"error\":\"channel_not_found\"}") == 0);
    ocd_mcp_buf_free(&b);
    memset(&b, 0, sizeof b);
    ocd_webapi_missing_scope(&b, "chat:write", "channels:history groups:history");
    CHECK(b.p && strcmp(b.p, "{\"ok\":false,\"error\":\"missing_scope\",\"needed\":\"chat:write\","
                            "\"provided\":\"channels:history,groups:history\"}") == 0);
    ocd_mcp_buf_free(&b);
    char h[160];
    CHECK(ocd_webapi_limit_headers(h, sizeof h, 60, 12, 23) > 0 &&
          strcmp(h, "RateLimit-Limit: 60\r\nRateLimit-Remaining: 12\r\nRateLimit-Reset: 23\r\n") == 0);
}

/* `form` as a form body, held to method `name`'s declared arguments: the
 * error, or "" when none; `*which` the argument. */
static const char *checked(const char *name, const char *form, const char **which) {
    static char out[64];
    ocd_webapi_args a;
    out[0] = '\0';
    *which = NULL;
    if (ocd_webapi_args_read(NULL, 0, form, strlen(form), 0, 1, &a) != 0) return "unreadable";
    const char *e = ocd_webapi_args_check(ocd_webapi_method_find(name, strlen(name)), &a, which);
    snprintf(out, sizeof out, "%s", e ? e : "");
    ocd_webapi_args_free(&a);
    return out;
}

static void test_args_check(void) {
    const char *w = NULL;
    /* Every method declares what it reads, each argument once and with a line. */
    for (size_t i = 0; ocd_webapi_method_at(i); i++) {
        const ocd_webapi_method *m = ocd_webapi_method_at(i);
        CHECK(m->args != NULL && m->about && m->about[0]);
        for (const ocd_webapi_argdef *d = m->args; d && d->name; d++) {
            CHECK(d->about && d->about[0]);
            CHECK(!d->required || d->missing);                       /* a required one says how it is refused */
            CHECK(d->type != OCD_WA_ARG_ID || (d->kinds && d->kinds[0]));
            for (const ocd_webapi_argdef *e = d + 1; e->name; e++) CHECK(strcmp(d->name, e->name) != 0);
        }
    }
    /* Absent, refused as each method's handler refuses it today. */
    CHECK(strcmp(checked("chat.postMessage", "text=hi", &w), "channel_not_found") == 0 && strcmp(w, "channel") == 0);
    CHECK(strcmp(checked("chat.update", "channel=C7", &w), "invalid_arguments") == 0 && strcmp(w, "ts") == 0);
    CHECK(strcmp(checked("users.info", "", &w), "user_not_found") == 0);
    CHECK(strcmp(checked("search.messages", "query=", &w), "no_query") == 0);      /* empty is absent */
    CHECK(strcmp(checked("conversations.create", "is_private=true", &w), "invalid_name_required") == 0);
    CHECK(strcmp(checked("chat.scheduleMessage", "channel=C7&text=x", &w), "invalid_time") == 0);
    /* Present and not of its form. */
    CHECK(strcmp(checked("chat.postMessage", "channel=general", &w), "channel_not_found") == 0);
    CHECK(strcmp(checked("chat.postMessage", "channel=C7&thread_ts=yesterday", &w), "thread_not_found") == 0);
    CHECK(strcmp(checked("chat.postMessage", "channel=C7&reply_broadcast=maybe", &w), "invalid_arguments") == 0);
    CHECK(strcmp(checked("conversations.history", "channel=C7&limit=ten", &w), "invalid_limit") == 0 &&
          strcmp(w, "limit") == 0);
    CHECK(strcmp(checked("chat.update", "channel=C7&ts=1.2.3", &w), "message_not_found") == 0);
    CHECK(strcmp(checked("users.info", "user=C7", &w), "user_not_found") == 0);
    CHECK(strcmp(checked("files.info", "file=U3", &w), "file_not_found") == 0);
    /* What a handler takes passes: the forms each allows, and what it decides itself. */
    CHECK(strcmp(checked("chat.postMessage", "channel=C7&text=hi&thread_ts=1730295731.090211&reply_broadcast=1", &w), "") == 0);
    CHECK(strcmp(checked("chat.postMessage", "channel=D9&text=hi", &w), "") == 0);
    CHECK(strcmp(checked("chat.postMessage", "channel=U4&text=hi", &w), "") == 0);
    CHECK(strcmp(checked("chat.postMessage", "channel=C7", &w), "") == 0);           /* no text: the handler's no_text */
    CHECK(strcmp(checked("conversations.history", "channel=C7&oldest=1730295731&limit=", &w), "") == 0);
    CHECK(strcmp(checked("search.messages", "query=ship&sort=anything", &w), "") == 0);
    CHECK(strcmp(checked("users.getPresence", "", &w), "") == 0 && w == NULL);
    CHECK(strcmp(checked("auth.test", "anything=1", &w), "") == 0);                 /* others are not refused */
    CHECK(ocd_webapi_args_check(NULL, NULL, &w) == NULL);
}

int run_webapi_tests(void) {
    test_ts();
    test_ids();
    test_args();
    test_blocks_read_back();
    test_methods();
    test_args_check();
    test_cursors();
    test_answers();
    test_mime();
    return failures;
}
