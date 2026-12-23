/* An app's manifest (libs/ocwire/src/ocw/manifest.c, docs/details/APPS.md §3):
 * what the daemon's validator accepts and reads, what it refuses and the field
 * its message names; the cases it shares with every other validator; the event
 * catalog's scopes; calendar expressions; and `openchimed --check-app` on a
 * file. */

#include "ocw/manifest.h"
#include "ocd/apppkg.h"
#include "check.h"
#include "testenv.h"

#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The external app of APPS.md §3.2. */
static const char STANDUP[] =
    "{\"schema\":1,\"id\":\"standup\",\"name\":\"Standup\","
    "\"description\":\"Asks the team for a daily update and posts a summary.\",\"icon\":\"icon.png\","
    "\"version\":\"1.4.0\",\"developer\":{\"name\":\"Example Tools\",\"url\":\"https://tools.example\"},"
    "\"type\":\"external\",\"scopes\":[\"chat:write\",\"commands\",\"channels:history\",\"channels:read\","
    "\"app_mentions:read\",\"users:read\"],"
    "\"commands\":[{\"name\":\"standup\",\"description\":\"Post your update\",\"usage_hint\":\"[text]\",\"scope\":\"channel\"}],"
    "\"events\":[\"app_mention\",\"member_joined_channel\"],\"delivery\":\"http\","
    "\"urls\":{\"events\":\"https://tools.example/standup/events\","
    "\"interactivity\":\"https://tools.example/standup/interactive\","
    "\"commands\":\"https://tools.example/standup/commands\","
    "\"redirect\":[\"https://tools.example/standup/oauth/callback\"]},\"blocks\":\"2026-10\"}";

/* The in-workspace app of APPS.md §3.3. */
static const char ONCALL[] =
    "{\"schema\":1,\"id\":\"oncall\",\"name\":\"On call\","
    "\"description\":\"Pages whoever is on call when a channel asks for help.\",\"version\":\"0.3.1\","
    "\"developer\":{\"name\":\"Ops team\",\"email\":\"ops@example.org\"},\"type\":\"in-workspace\","
    "\"scopes\":[\"chat:write\",\"app_mentions:read\",\"users:read\"],\"events\":[\"app_mention\"],"
    "\"entry\":\"main.js\",\"outbound_hosts\":[\"api.pager.example\",\"*.pager.example\"],"
    "\"secrets\":[{\"name\":\"PAGER_KEY\",\"description\":\"The paging service's API key\"}],"
    "\"schedules\":[{\"name\":\"handover\",\"cron\":\"0 9 * * 1\"},{\"name\":\"tick\",\"every\":300}],"
    "\"inbound_webhook\":true,"
    "\"auth_providers\":[{\"id\":\"pager\",\"name\":\"Pager\",\"authorize_url\":\"https://pager.example/auth\","
    "\"token_url\":\"https://pager.example/token\",\"scopes\":[\"read\",\"write\"]}]}";

/* A small valid external app, its last fields `tail` (without a leading comma). */
static char *ext(const char *tail) {
    static char buf[4096];
    snprintf(buf, sizeof buf,
             "{\"schema\":1,\"id\":\"tiny\",\"name\":\"Tiny\",\"description\":\"A tiny app.\",\"version\":\"1.0.0\","
             "\"developer\":{\"name\":\"Me\",\"email\":\"me@example.org\"},\"type\":\"external\","
             "\"delivery\":\"socket\"%s%s}", tail[0] ? "," : "", tail);
    return buf;
}

/* A small valid in-workspace app, with `tail`. */
static char *inws(const char *tail) {
    static char buf[4096];
    snprintf(buf, sizeof buf,
             "{\"schema\":1,\"id\":\"tiny\",\"name\":\"Tiny\",\"description\":\"A tiny app.\",\"version\":\"1.0.0\","
             "\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"in-workspace\","
             "\"entry\":\"src/main.js\"%s%s}", tail[0] ? "," : "", tail);
    return buf;
}

/* Whether `js` is refused with a message holding `why`; says what it got when not. */
static int refused(const char *js, const char *why) {
    ocw_manifest m;
    char err[OCW_MANIFEST_ERR_MAX];
    int rc = ocw_manifest_parse(js, strlen(js), &m, err, sizeof err);
    if (rc == 0) { ocw_manifest_free(&m); printf("    accepted, expected \"%s\"\n", why); return 0; }
    if (!strstr(err, why)) { printf("    refused \"%s\", expected \"%s\"\n", err, why); return 0; }
    return m.id == NULL && m.n_commands == 0;   /* nothing left behind */
}

static int accepted(const char *js) {
    ocw_manifest m;
    char err[OCW_MANIFEST_ERR_MAX];
    if (ocw_manifest_parse(js, strlen(js), &m, err, sizeof err) != 0) { printf("    refused: %s\n", err); return 0; }
    ocw_manifest_free(&m);
    return 1;
}

/* The two examples of the reference, read field by field. */
static void test_reads_examples(void) {
    ocw_manifest m;
    char err[OCW_MANIFEST_ERR_MAX];
    CHECK(ocw_manifest_parse(STANDUP, strlen(STANDUP), &m, err, sizeof err) == 0);
    CHECK(m.schema == 1 && strcmp(m.id, "standup") == 0 && strcmp(m.name, "Standup") == 0);
    CHECK(strcmp(m.icon, "icon.png") == 0 && strcmp(m.version, "1.4.0") == 0);
    CHECK(strcmp(m.dev_name, "Example Tools") == 0 && strcmp(m.dev_url, "https://tools.example") == 0 && !m.dev_email);
    CHECK(m.type == OCW_APP_EXTERNAL && m.delivery == OCW_DELIVERY_HTTP);
    /* Scopes in the catalog's order, whatever the manifest's. */
    CHECK(strcmp(m.scopes, "chat:write channels:read channels:history users:read app_mentions:read commands") == 0);
    CHECK(m.n_commands == 1 && strcmp(m.commands[0].name, "standup") == 0 && m.commands[0].channel == 1 &&
          strcmp(m.commands[0].usage_hint, "[text]") == 0);
    CHECK(m.n_events == 2 && strcmp(m.events[1], "member_joined_channel") == 0);
    CHECK(strcmp(m.url_commands, "https://tools.example/standup/commands") == 0 && m.n_redirects == 1);
    CHECK(strcmp(m.blocks, "2026-10") == 0 && !m.entry && m.n_hosts == 0);
    ocw_manifest_free(&m);
    CHECK(m.id == NULL);

    CHECK(ocw_manifest_parse(ONCALL, strlen(ONCALL), &m, err, sizeof err) == 0);
    CHECK(m.type == OCW_APP_IN_WORKSPACE && m.delivery == OCW_DELIVERY_NONE && strcmp(m.entry, "main.js") == 0);
    CHECK(strcmp(m.dev_email, "ops@example.org") == 0 && !m.dev_url);
    CHECK(m.n_hosts == 2 && strcmp(m.hosts[1], "*.pager.example") == 0);
    CHECK(m.n_secrets == 1 && strcmp(m.secrets[0].name, "PAGER_KEY") == 0);
    CHECK(m.n_schedules == 2 && strcmp(m.schedules[0].cron, "0 9 * * 1") == 0 && m.schedules[0].every_s == 0 &&
          m.schedules[1].every_s == 300 && !m.schedules[1].cron);
    CHECK(m.inbound_webhook == 1 && m.n_providers == 1 && strcmp(m.providers[0].scopes, "read write") == 0);
    ocw_manifest_free(&m);

    /* Escapes are read as JSON writes them. */
    CHECK(ocw_manifest_parse(ext("\"scopes\":[]"), strlen(ext("\"scopes\":[]")), &m, err, sizeof err) == 0);
    CHECK(m.token_rotation == 0);   /* off unless asked for */
    ocw_manifest_free(&m);
    /* A post under its own name and icon is a scope an app may ask for. */
    const char *face = ext("\"scopes\":[\"chat:write\",\"chat:write.customize\"]");
    CHECK(ocw_manifest_parse(face, strlen(face), &m, err, sizeof err) == 0 && strcmp(m.scopes, "chat:write chat:write.customize") == 0);
    ocw_manifest_free(&m);
    /* What it asks of a person, apart from its bot's (APPS.md §4). */
    const char *us = ext("\"scopes\":[\"chat:write\"],\"oauth_config\":{\"scopes\":{\"user\":[\"todos:write\",\"reminders:read\"]}}");
    CHECK(ocw_manifest_parse(us, strlen(us), &m, err, sizeof err) == 0 && strcmp(m.scopes, "chat:write") == 0 &&
          strcmp(m.user_scopes, "reminders:read todos:write") == 0);
    ocw_manifest_free(&m);
    const char *none = ext("\"scopes\":[\"chat:write\"]");
    CHECK(ocw_manifest_parse(none, strlen(none), &m, err, sizeof err) == 0 && strcmp(m.user_scopes, "") == 0);
    ocw_manifest_free(&m);
    const char *rot = ext("\"scopes\":[],\"token_rotation\":true");
    CHECK(ocw_manifest_parse(rot, strlen(rot), &m, err, sizeof err) == 0 && m.token_rotation == 1);
    ocw_manifest_free(&m);
    const char *esc = "{\"schema\":1,\"id\":\"tiny\",\"name\":\"Caf\\u00e9 \\\"Bot\\\" \\ud83d\\ude00\",\"description\":\"x\","
                      "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Me\",\"email\":\"me@example.org\"},"
                      "\"type\":\"external\",\"delivery\":\"socket\",\"scopes\":[]}";
    CHECK(ocw_manifest_parse(esc, strlen(esc), &m, err, sizeof err) == 0);
    CHECK(m.name && strcmp(m.name, "Caf\xc3\xa9 \"Bot\" \xf0\x9f\x98\x80") == 0);
    ocw_manifest_free(&m);
}

/* A field the schema does not know is refused, never ignored, wherever it is;
 * and every refusal names the field. */
static void test_refuses_unknown_fields(void) {
    CHECK(refused(ext("\"scopes\":[],\"colour\":\"red\""), "the schema does not know the field `colour`"));
    CHECK(refused(ext("\"scopes\":[],\"urls\":{\"redirect\":[],\"home\":\"https://x.example\"}"),
                  "`urls` has a field the schema does not know: `home`"));
    CHECK(refused(ext("\"scopes\":[\"commands\"],\"commands\":[{\"name\":\"go\",\"description\":\"Go\",\"scope\":\"channel\",\"alias\":\"g\"}]"),
                  "`commands[0]` has a field the schema does not know: `alias`"));
    CHECK(refused(ext("\"scopes\":[],\"scopes\":[]"), "`scopes` is given twice"));
    CHECK(refused("[1,2]", "the manifest must be a JSON object"));
    CHECK(refused("{\"schema\":1", "the manifest is not JSON"));
    CHECK(refused("{} x", "the manifest is not JSON"));
    /* Text jsmn tokenizes that is not JSON: never read past what it holds. */
    CHECK(refused("{\"schema\"}", "the manifest is not JSON"));
    CHECK(refused("{\"schema\":1,\"id\"}", "the manifest is not JSON"));
    CHECK(refused("{\"scopes\":[\"a\":1]}", "the manifest is not JSON"));
    CHECK(refused("{schema:1}", "the manifest is not JSON"));
    CHECK(refused("", "the manifest is empty"));
}

/* Each field's own rule, and the message naming it. */
static void test_refuses_bad_values(void) {
    CHECK(refused(ext(""), "`scopes` is required"));
    CHECK(refused("{\"schema\":2}", "`schema` is 2; this daemon reads version 1"));
    CHECK(refused("{\"schema\":\"1\"}", "`schema` must be a whole number"));
    CHECK(refused("{\"schema\":1,\"id\":\"Big\"}", "`id` must be 2 to 32 lowercase letters"));
    CHECK(refused("{\"schema\":1,\"id\":\"a\"}", "`id` must be 2 to 32"));
    CHECK(refused("{\"schema\":1,\"id\":\"ok\",\"name\":\"\"}", "`name` must be 1 to 64 characters"));
    CHECK(refused("{\"schema\":1,\"id\":\"ok\",\"name\":\"a\\nb\"}", "`name` must be text without control characters"));
    CHECK(refused("{\"schema\":1,\"id\":\"ok\",\"name\":\"N\",\"description\":\"d\",\"version\":\"1.0\"}",
                  "`version` must be MAJOR.MINOR.PATCH"));
    CHECK(refused("{\"schema\":1,\"id\":\"ok\",\"name\":\"N\",\"description\":\"d\",\"icon\":\"../x.png\"}",
                  "`icon` must be the path of a .png file inside the package"));
    CHECK(refused("{\"schema\":1,\"id\":\"ok\",\"name\":\"N\",\"description\":\"d\",\"version\":\"1.0.0\","
                  "\"developer\":{\"name\":\"Me\"}}", "`developer` needs a `url` or an `email`"));
    CHECK(refused("{\"schema\":1,\"id\":\"ok\",\"name\":\"N\",\"description\":\"d\",\"version\":\"1.0.0\","
                  "\"developer\":{\"name\":\"Me\",\"url\":\"http://me.example\"}}", "`developer.url` must be an https address"));
    CHECK(refused("{\"schema\":1,\"id\":\"ok\",\"name\":\"N\",\"description\":\"d\",\"version\":\"1.0.0\","
                  "\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"plugin\"}",
                  "`type` must be \"external\" or \"in-workspace\""));
    CHECK(refused(ext("\"scopes\":[\"chat:write\",\"admin\"]"), "`scopes[1]` is not a scope: \"admin\""));
    CHECK(refused(ext("\"scopes\":[\"chat:write\",\"chat:write\"]"), "`scopes[1]` repeats \"chat:write\""));
    /* Commands: the scope they need, their names, their scope. */
    CHECK(refused(ext("\"scopes\":[],\"commands\":[{\"name\":\"go\",\"description\":\"Go\",\"scope\":\"channel\"}]"),
                  "`commands` needs the scope \"commands\""));
    CHECK(refused(ext("\"scopes\":[\"commands\"],\"commands\":[{\"name\":\"Go!\",\"description\":\"Go\",\"scope\":\"channel\"}]"),
                  "`commands[0].name` may hold only lowercase letters"));
    CHECK(refused(ext("\"scopes\":[\"commands\"],\"commands\":[{\"name\":\"go\",\"description\":\"Go\",\"scope\":\"team\"}]"),
                  "`commands[0].scope` must be \"workspace\" or \"channel\""));
    CHECK(refused(ext("\"scopes\":[\"commands\"],\"commands\":[{\"name\":\"go\",\"description\":\"Go\",\"scope\":\"channel\"},"
                      "{\"name\":\"go\",\"description\":\"Again\",\"scope\":\"workspace\"}]"),
                  "`commands[1].name` repeats \"/go\""));
    CHECK(refused(ext("\"scopes\":[\"commands\"],\"commands\":[{\"description\":\"Go\",\"scope\":\"channel\"}]"),
                  "`commands[0].name` is required"));
    CHECK(refused(ext("\"scopes\":[\"commands\"],\"shortcuts\":[{\"callback_id\":\"s\",\"name\":\"S\",\"description\":\"d\",\"type\":\"menu\"}]"),
                  "`shortcuts[0].type` must be \"global\" or \"message\""));
    /* Events: known, and their scope asked for. */
    CHECK(refused(ext("\"scopes\":[],\"events\":[\"presence_change\"]"), "`events[0]` is not an event: \"presence_change\""));
    CHECK(refused(ext("\"scopes\":[],\"events\":[\"app_mention\"]"), "`events[0]` needs the scope \"app_mentions:read\""));
    CHECK(refused(ext("\"scopes\":[\"reactions:read\"],\"events\":[\"reaction_added\",\"reaction_added\"]"),
                  "`events[1]` repeats \"reaction_added\""));
    CHECK(refused(ext("\"scopes\":[],\"events\":[\"message\"]"), "`events[0]` needs the scope \"channels:history\" or another of its kind"));
    CHECK(accepted(ext("\"scopes\":[\"im:history\"],\"events\":[\"message\",\"app_uninstalled\",\"app_home_opened\"]")));
    CHECK(accepted(ext("\"scopes\":[\"channels:read\",\"users:read\",\"pins:read\",\"emoji:read\"],"
                       "\"events\":[\"channel_created\",\"team_join\",\"pin_added\",\"pin_removed\",\"emoji_changed\"]")));
    CHECK(refused(ext("\"scopes\":[],\"events\":[\"pin_added\"]"), "`events[0]` needs the scope \"pins:read\""));
    CHECK(refused(ext("\"scopes\":[],\"events\":[\"emoji_changed\"]"), "`events[0]` needs the scope \"emoji:read\""));
    /* A file shared, and the user groups' events (APPS.md §5.1): each with its scope. */
    CHECK(accepted(ext("\"scopes\":[\"files:read\",\"usergroups:read\"],"
                       "\"events\":[\"file_shared\",\"subteam_created\",\"subteam_updated\",\"subteam_members_changed\","
                       "\"subteam_self_added\",\"subteam_self_removed\"]")));
    CHECK(refused(ext("\"scopes\":[],\"events\":[\"file_shared\"]"), "`events[0]` needs the scope \"files:read\""));
    {
        static const char *const SUBTEAM[] = { "subteam_created", "subteam_updated", "subteam_members_changed",
                                               "subteam_self_added", "subteam_self_removed" };
        for (size_t i = 0; i < sizeof SUBTEAM / sizeof *SUBTEAM; i++) {
            char m[160];
            snprintf(m, sizeof m, "\"scopes\":[\"files:read\"],\"events\":[\"%s\"]", SUBTEAM[i]);
            CHECK(refused(ext(m), "`events[0]` needs the scope \"usergroups:read\""));
        }
    }
    /* Every event at once, under the cap a manifest may ask for. */
    {
        char m[2048];
        size_t n = (size_t)snprintf(m, sizeof m, "\"scopes\":[\"channels:history\",\"app_mentions:read\",\"reactions:read\","
            "\"channels:read\",\"users:read\",\"links:read\",\"pins:read\",\"emoji:read\",\"files:read\",\"usergroups:read\"],"
            "\"events\":[");
        for (size_t i = 0; i < ocw_app_event_count(); i++)
            n += (size_t)snprintf(m + n, sizeof m - n, "%s\"%s\"", i ? "," : "", ocw_app_event_at(i));
        snprintf(m + n, sizeof m - n, "]");
        CHECK(accepted(ext(m)));
    }
    CHECK(refused(ext("\"scopes\":[],\"unfurl_domains\":[\"docs.example\"]"), "`unfurl_domains` needs the scope \"links:read\""));
    CHECK(refused(ext("\"scopes\":[\"links:read\"],\"unfurl_domains\":[\"Docs.Example\"]"), "`unfurl_domains[0]` must be a domain name"));
    CHECK(refused(ext("\"scopes\":[],\"blocks\":\"2026-13\""), "`blocks` must be a spec version, YYYY-MM"));
    CHECK(refused(ext("\"scopes\":[],\"urls\":{\"redirect\":[\"https://x.example/cb?next=1\"]}"),
                  "`urls.redirect[0]` must be an https address without a query"));
}

/* What each type of app may and must say. */
static void test_types(void) {
    /* External: a delivery, and with http the addresses what it declares needs. */
    CHECK(refused("{\"schema\":1,\"id\":\"ok\",\"name\":\"N\",\"description\":\"d\",\"version\":\"1.0.0\","
                  "\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"external\",\"scopes\":[]}",
                  "`delivery` is required"));
    CHECK(refused(ext("\"scopes\":[],\"entry\":\"main.js\""), "`entry` is for an in-workspace app only"));
    CHECK(refused(ext("\"scopes\":[],\"inbound_webhook\":true"), "`inbound_webhook` is for an in-workspace app only"));
    CHECK(refused(inws("\"scopes\":[],\"token_rotation\":true"), "`token_rotation` is for an external app only"));
    /* A person's scope is never a bot's: refused, saying where it goes. */
    CHECK(refused(ext("\"scopes\":[\"reminders:write\"]"),
                  "`scopes[0]` is \"reminders:write\", which only a person grants: ask for it under `oauth_config.scopes.user`"));
    CHECK(refused(ext("\"scopes\":[],\"oauth_config\":{\"scopes\":{\"user\":[\"chat:delete\"]}}"), "chat:delete"));
    CHECK(refused(ext("\"scopes\":[],\"oauth_config\":{\"scopes\":{}}"), "oauth_config.scopes.user"));
    CHECK(refused(ext("\"scopes\":[],\"oauth_config\":{\"scopes\":{\"user\":[]},\"redirect\":1}"),
                  "`oauth_config` has a field the schema does not know: `redirect`"));
    CHECK(refused(inws("\"scopes\":[],\"oauth_config\":{\"scopes\":{\"user\":[\"todos:read\"]}}"),
                  "`oauth_config` is for an external app only"));
    CHECK(refused(ext("\"scopes\":[],\"token_rotation\":1"), "`token_rotation` must be true or false"));
    CHECK(refused(ext("\"scopes\":[],\"urls\":{\"events\":\"https://x.example/e\"}"),
                  "`urls` may hold only `redirect` with socket delivery"));
    const char *http_no_events =
        "{\"schema\":1,\"id\":\"ok\",\"name\":\"N\",\"description\":\"d\",\"version\":\"1.0.0\","
        "\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"external\",\"delivery\":\"http\","
        "\"scopes\":[\"reactions:read\"],\"events\":[\"reaction_added\"]}";
    CHECK(refused(http_no_events, "`urls.events` is required for `events` with http delivery"));
    /* In-workspace: an entry, no delivery or addresses. */
    CHECK(accepted(inws("\"scopes\":[]")));
    CHECK(refused(inws("\"scopes\":[],\"delivery\":\"http\""), "`delivery` is for an external app only"));
    CHECK(refused(inws("\"scopes\":[],\"urls\":{}"), "`urls` is for an external app only"));
    CHECK(refused("{\"schema\":1,\"id\":\"ok\",\"name\":\"N\",\"description\":\"d\",\"version\":\"1.0.0\","
                  "\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"in-workspace\",\"scopes\":[],"
                  "\"entry\":\"main.rb\"}", "`entry` must be the path of a .js, .py or .wasm file inside the package"));
    CHECK(accepted("{\"schema\":1,\"id\":\"ok\",\"name\":\"N\",\"description\":\"d\",\"version\":\"1.0.0\","
                   "\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"in-workspace\",\"scopes\":[],"
                   "\"entry\":\"main.py\"}"));
    CHECK(accepted("{\"schema\":1,\"id\":\"ok\",\"name\":\"N\",\"description\":\"d\",\"version\":\"1.0.0\","
                   "\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"in-workspace\",\"scopes\":[],"
                   "\"entry\":\"app/main.wasm\"}"));
    CHECK(refused(inws("\"scopes\":[],\"outbound_hosts\":[\"10.0.0.1x\",\"*\"]"), "`outbound_hosts[1]` must be a host name"));
    CHECK(refused(inws("\"scopes\":[],\"secrets\":[{\"name\":\"key\",\"description\":\"d\"}]"),
                  "`secrets[0].name` may hold only capital letters"));
    CHECK(refused(inws("\"scopes\":[],\"schedules\":[{\"name\":\"x\",\"every\":30}]"), "`schedules[0].every` must be at least 60 seconds"));
    CHECK(refused(inws("\"scopes\":[],\"schedules\":[{\"name\":\"x\"}]"), "`schedules[0]` needs exactly one of `every` and `cron`"));
    CHECK(refused(inws("\"scopes\":[],\"schedules\":[{\"name\":\"x\",\"cron\":\"61 * * * *\"}]"),
                  "`schedules[0].cron` must be five fields"));
    CHECK(refused(inws("\"scopes\":[],\"auth_providers\":[{\"id\":\"p\",\"name\":\"P\",\"authorize_url\":\"https://p.example/a\","
                       "\"token_url\":\"ftp://p.example/t\"}]"), "`auth_providers[0].token_url` must be an https address"));
}

/* The field a refusal is about: the path it names, an unknown field's after
 * the object holding it; "" for one about the whole text. */
static void field_of(const char *err, char *out, size_t cap) {
    static const char TOP[] = "the schema does not know the field `", IN[] = "` has a field the schema does not know: `";
    out[0] = '\0';
    const char *p = strncmp(err, TOP, sizeof TOP - 1) == 0 ? err + sizeof TOP - 1 : err[0] == '`' ? err + 1 : NULL;
    if (!p) return;
    size_t n = strcspn(p, "`");
    const char *key = strncmp(p + n, IN, sizeof IN - 1) == 0 ? p + n + sizeof IN - 1 : NULL;
    snprintf(out, cap, "%.*s%s%.*s", (int)n, p, key ? "." : "", key ? (int)strcspn(key, "`") : 0, key ? key : "");
}

/* The tree's file `rel` whole, heap, NUL after it; NULL when it is not there. */
static char *slurp(const char *rel) {
    char path[4200];
    FILE *f = fopen(oc_test_tree_path(rel, path, sizeof path), "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char *b = malloc((size_t)n + 1);
    if (b) b[fread(b, 1, (size_t)n, f)] = '\0';
    fclose(f);
    return b;
}

/* The cases every validator of a manifest is held to (APPS.md §3): each
 * accepted or refused as it says, and a refusal about the field it says. */
static void test_shared_cases(void) {
    char *cases = slurp("tests/test/data/app_manifest_cases.json");
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    CHECK(cases != NULL && sqlite3_open(":memory:", &db) == SQLITE_OK);
    CHECK(sqlite3_prepare_v2(db, "SELECT json_extract(value,'$.name'), json_extract(value,'$.accepted'), json_extract(value,'$.field'),"
                                 " COALESCE(json_extract(value,'$.text'), json_extract(value,'$.manifest')),"
                                 " COALESCE(json_extract(value,'$.padTo'), 0) FROM json_each(?1);", -1, &st, NULL) == SQLITE_OK);
    sqlite3_bind_text(st, 1, cases ? cases : "", -1, SQLITE_STATIC);
    int n = 0, rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(st, 0), *want = (const char *)sqlite3_column_text(st, 2);
        const char *text = (const char *)sqlite3_column_text(st, 3);
        size_t len = (size_t)sqlite3_column_bytes(st, 3), pad = (size_t)sqlite3_column_int(st, 4);
        size_t all = pad > len ? pad : len;
        char *js = malloc(all + 1), err[OCW_MANIFEST_ERR_MAX] = "", field[OCW_MANIFEST_ERR_MAX] = "";
        memcpy(js, text, len);
        memset(js + len, ' ', all - len);   /* padded with white space, for a size */
        ocw_manifest m;
        int ok = ocw_manifest_check(js, all, &m, err, sizeof err) == 0;
        if (ok) ocw_manifest_free(&m); else field_of(err, field, sizeof field);
        int as_said = ok == sqlite3_column_int(st, 1) && (ok || (want && strcmp(field, want) == 0));
        if (!as_said) printf("    %s: %s, expected %s%s\n", name, ok ? "accepted" : err, want ? "a refusal of " : "accepted", want ? want : "");
        CHECK(as_said);
        free(js);
        n++;
    }
    CHECK(rc == SQLITE_DONE && n > 0);
    sqlite3_finalize(st);
    sqlite3_close(db);
    free(cases);
}

/* What was taken once and is not brought in now: an email that ends at its
 * dot, an address with no host name, a comma after a list's last entry. */
#define BEFORE(developer, scopes) \
    "{\"schema\":1,\"id\":\"before\",\"name\":\"Before\",\"description\":\"d\",\"version\":\"1.0.0\"," \
    "\"developer\":{\"name\":\"Me\"," developer "},\"type\":\"in-workspace\",\"scopes\":" scopes ",\"entry\":\"main.js\"}"
static const struct { const char *js, *why; } TAKEN_BEFORE[] = {
    { BEFORE("\"email\":\"me@example.\"", "[\"chat:write\"]"), "`developer.email` must be an email address" },
    { BEFORE("\"url\":\"https://:443/\"", "[\"chat:write\"]"), "`developer.url` must be an https address" },
    { BEFORE("\"email\":\"me@example.org\"", "[\"chat:write\",]"), "the manifest is not JSON" },
};

/* A manifest being brought in is refused for each; one already stored is read
 * as it was, so the app it defines goes on working. */
static void test_reads_what_is_stored(void) {
    for (size_t i = 0; i < sizeof TAKEN_BEFORE / sizeof *TAKEN_BEFORE; i++) {
        const char *js = TAKEN_BEFORE[i].js;
        ocw_manifest m;
        char err[OCW_MANIFEST_ERR_MAX];
        CHECK(ocw_manifest_check(js, strlen(js), &m, err, sizeof err) == -1 && strcmp(err, TAKEN_BEFORE[i].why) == 0 && !m.id);
        CHECK(ocw_manifest_parse(js, strlen(js), &m, err, sizeof err) == 0 && strcmp(m.id, "before") == 0 &&
              strcmp(m.scopes, "chat:write") == 0);
        ocw_manifest_free(&m);
    }
}

/* The catalog's scopes, by the kind of conversation an event comes from. */
static void test_event_scopes(void) {
    CHECK(ocw_app_event_count() == 25 && ocw_app_event_known("file_shared") && ocw_app_event_known("subteam_self_removed") && ocw_app_event_known("app_home_opened") && ocw_app_event_known("team_join") &&
          !ocw_app_event_known("presence_change"));
    /* Slack's further events, each with its scope. */
    CHECK(ocw_app_event_allowed("channel_created", 0, "channels:read") && !ocw_app_event_allowed("channel_created", 0, "groups:read"));
    CHECK(ocw_app_event_allowed("team_join", 0, "users:read") && !ocw_app_event_allowed("team_join", 0, "users:read.email"));
    CHECK(ocw_app_event_allowed("pin_added", 'C', "pins:read") && ocw_app_event_allowed("pin_removed", 'D', "pins:read") &&
          !ocw_app_event_allowed("pin_added", 'G', "channels:read"));
    CHECK(ocw_app_event_allowed("emoji_changed", 0, "emoji:read") && !ocw_app_event_allowed("emoji_changed", 0, "reactions:read"));
    CHECK(ocw_app_event_allowed("file_shared", 'G', "files:read") && !ocw_app_event_allowed("file_shared", 'C', "channels:history"));
    CHECK(ocw_app_event_allowed("subteam_members_changed", 0, "usergroups:read") &&
          !ocw_app_event_allowed("subteam_created", 0, "usergroups:write"));
    CHECK(ocw_app_event_allowed("message", 'C', "channels:history"));
    CHECK(!ocw_app_event_allowed("message", 'G', "channels:history"));
    CHECK(ocw_app_event_allowed("message", 'G', "chat:write groups:history"));
    CHECK(ocw_app_event_allowed("message", 'D', "im:history") && !ocw_app_event_allowed("message", 'D', "channels:history"));
    CHECK(ocw_app_event_allowed("message", 0, "im:history"));
    CHECK(!ocw_app_event_allowed("member_joined_channel", 'D', "channels:read groups:read"));
    CHECK(ocw_app_event_allowed("tokens_revoked", 'C', "") && ocw_app_event_allowed("app_uninstalled", 0, NULL));
    CHECK(!ocw_app_event_allowed("nothing", 0, "channels:history"));
}

/* Calendar expressions: five fields, each inside its bounds. */
static void test_cron(void) {
    CHECK(ocw_cron_valid("0 9 * * 1") && ocw_cron_valid("*/15 0-6,22-23 1,15 1-12/3 0-7"));
    CHECK(ocw_cron_valid("59 23 31 12 7"));
    CHECK(!ocw_cron_valid("60 * * * *") && !ocw_cron_valid("* 24 * * *") && !ocw_cron_valid("* * 0 * *"));
    CHECK(!ocw_cron_valid("* * * 13 *") && !ocw_cron_valid("* * * * 8") && !ocw_cron_valid("* * * *"));
    CHECK(!ocw_cron_valid("* * * * * *") && !ocw_cron_valid("*/0 * * * *") && !ocw_cron_valid("5-1 * * * *"));
    CHECK(!ocw_cron_valid("*  * * * *") && !ocw_cron_valid("a * * * *") && !ocw_cron_valid("1, * * * *"));
}

/* `openchimed --check-app`: what an install would say, on a file. */
static void test_check_cli(void) {
    char dir[256], path[300], outp[300], errp[300], got[512];
    CHECK(oc_test_mkdtemp("manifest", dir, sizeof dir) == 0);
    oc_test_path(path, sizeof path, dir, "manifest.json");
    oc_test_path(outp, sizeof outp, dir, "out");
    oc_test_path(errp, sizeof errp, dir, "err");
    for (int k = 0; k < 3; k++) {
        FILE *f = fopen(path, "wb");
        const char *body = k == 0 ? STANDUP : k == 1 ? ext("\"scopes\":[],\"colour\":1") : NULL;
        if (body) fputs(body, f);
        else for (unsigned i = 0; i <= OCW_MANIFEST_MAX_BYTES; i++) fputc(' ', f);
        fclose(f);
        FILE *out = fopen(outp, "w+"), *err = fopen(errp, "w+");
        int rc = ocd_apppkg_check_cli(path, out, err);
        FILE *said = rc == 0 ? out : err;
        rewind(said);
        size_t n = fread(got, 1, sizeof got - 1, said);
        got[n] = '\0';
        fclose(out); fclose(err);
        if (k == 0) CHECK(rc == 0 && strstr(got, "standup 1.4.0 (Standup), an external app, 1 command, 2 events, scopes: chat:write"));
        if (k == 1) CHECK(rc == 1 && strstr(got, "refused: the schema does not know the field `colour`"));
        if (k == 2) CHECK(rc == 1 && strstr(got, "refused: the manifest is larger than 48 KiB"));
    }
    FILE *out = fopen(outp, "w+"), *err = fopen(errp, "w+");
    oc_test_path(path, sizeof path, dir, "absent.json");
    CHECK(ocd_apppkg_check_cli(path, out, err) == 2);
    fclose(out); fclose(err);
    oc_test_rmtree(dir);
}

/* And one that is not brought in, though it was once: refused, saying why. */
static void test_check_cli_taken_before(void) {
    char dir[256], path[300], errp[300], got[512];
    CHECK(oc_test_mkdtemp("manifest", dir, sizeof dir) == 0);
    oc_test_path(path, sizeof path, dir, "manifest.json");
    oc_test_path(errp, sizeof errp, dir, "err");
    for (size_t i = 0; i < sizeof TAKEN_BEFORE / sizeof *TAKEN_BEFORE; i++) {
        FILE *f = fopen(path, "wb");
        fputs(TAKEN_BEFORE[i].js, f);
        fclose(f);
        FILE *err = fopen(errp, "w+");
        CHECK(ocd_apppkg_check_cli(path, err, err) == 1);
        rewind(err);
        got[fread(got, 1, sizeof got - 1, err)] = '\0';
        fclose(err);
        CHECK(strstr(got, "refused: ") && strstr(got, TAKEN_BEFORE[i].why));
    }
    oc_test_rmtree(dir);
}

int run_manifest_tests(void) {
    test_reads_examples();
    test_refuses_unknown_fields();
    test_refuses_bad_values();
    test_types();
    test_shared_cases();
    test_reads_what_is_stored();
    test_event_scopes();
    test_cron();
    test_check_cli();
    test_check_cli_taken_before();
    return failures;
}
