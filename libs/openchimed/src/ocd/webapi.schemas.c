/* The Pulse API's description (docs/details/API.md §12): the schemas of what
 * it answers and what it sends an app, and the two documents written from
 * them and from the method table -- openapi.json (OpenAPI 3.1) and
 * asyncapi.json (AsyncAPI 3.0). build/apispec prints them; `make dist
 * PART=api-spec` ships them; tests/test/apispec.c holds the daemon to them.
 *
 * Each schema is JSON Schema in the subset libs/octext/src/oct/jsonschema.h
 * checks, so nothing here says more than a test can hold the daemon to.
 * Fields that may be absent are described and not required; an object never
 * forbids fields it does not name, as an app reading it must not either. */

#include "ocd/webapi.h"
#include "ocw/manifest.h"
#include "ocw/scopes.h"

#include <stdio.h>
#include <string.h>

#define TS "{\"type\":\"string\",\"description\":\"A message's ts: the second it was posted, a dot, and its id\"}"
#define ID(what) "{\"type\":\"string\",\"description\":\"" what "\"}"
#define STR "{\"type\":\"string\"}"
#define INT "{\"type\":\"integer\"}"
#define BOOL "{\"type\":\"boolean\"}"
#define OBJ "{\"type\":\"object\"}"
#define ARR "{\"type\":\"array\"}"
#define REF(n) "{\"$ref\":\"#/components/schemas/" n "\"}"
#define LIST(n) "{\"type\":\"array\",\"items\":" REF(n) "}"
#define STRS "{\"type\":\"array\",\"items\":" STR "}"
#define OK_TRUE "\"ok\":{\"const\":true}"
#define META "\"response_metadata\":" REF("ResponseMetadata")

/* An answer: `ok` true and its fields. */
#define ANSWER(req, props) "{\"type\":\"object\",\"required\":[\"ok\"" req "],\"properties\":{" OK_TRUE props "}}"
/* An event: its `type`, and its fields. */
#define EVENT(name, req, props) \
    "{\"type\":\"object\",\"required\":[\"type\"" req "],\"properties\":{\"type\":{\"const\":\"" name "\"}" props "}}"

static const struct { const char *name, *json; } SCHEMAS[] = {
    /* ---- every answer ---------------------------------------------------- */
    { "Ok", "{\"type\":\"object\",\"description\":\"A call that worked\",\"required\":[\"ok\"],\"properties\":{" OK_TRUE "}}" },
    { "Error",
      "{\"type\":\"object\",\"description\":\"A call refused: why, as a code\",\"required\":[\"ok\",\"error\"],\"properties\":{"
      "\"ok\":{\"const\":false},\"error\":" STR ","
      "\"needed\":{\"type\":\"string\",\"description\":\"missing_scope: the scope the method needs\"},"
      "\"provided\":{\"type\":\"string\",\"description\":\"missing_scope: the scopes the token holds\"},"
      "\"errors\":{\"type\":\"array\",\"description\":\"invalid_blocks: what was wrong\"},"
      "\"reason\":{\"type\":\"string\",\"description\":\"content_blocked: what the content check said\"}}}" },
    { "ResponseMetadata",
      "{\"type\":\"object\",\"required\":[\"next_cursor\"],\"properties\":{\"next_cursor\":"
      "{\"type\":\"string\",\"description\":\"The cursor of the next page; empty at the end\"}}}" },
    /* ---- what answers are made of ---------------------------------------- */
    { "Reaction", "{\"type\":\"object\",\"required\":[\"name\",\"users\",\"count\"],\"properties\":{"
                  "\"name\":" STR ",\"users\":" STRS ",\"count\":" INT "}}" },
    { "File",
      "{\"type\":\"object\",\"required\":[\"id\",\"name\",\"mimetype\",\"size\",\"created\",\"user\",\"url_private\"],"
      "\"properties\":{\"id\":" ID("F and its number") ",\"name\":" STR ",\"title\":" STR ",\"mimetype\":" STR ","
      "\"size\":" INT ",\"created\":" INT ",\"user\":" ID("U and its number") ",\"url_private\":" STR ","
      "\"url_private_download\":" STR "}}" },
    { "Icons", "{\"type\":\"object\",\"description\":\"An emoji's :name:, or an address as each size\",\"properties\":{"
               "\"emoji\":" STR ",\"image_36\":" STR ",\"image_48\":" STR ",\"image_72\":" STR "}}" },
    { "BotProfile",
      "{\"type\":\"object\",\"required\":[\"id\",\"app_id\",\"name\",\"deleted\",\"updated\",\"team_id\",\"icons\"],"
      "\"properties\":{\"id\":" ID("B and its number") ",\"app_id\":" ID("A and its number") ",\"name\":" STR ","
      "\"deleted\":" BOOL ",\"updated\":" INT ",\"team_id\":" STR ",\"icons\":" REF("Icons") "}}" },
    { "Message",
      "{\"type\":\"object\",\"required\":[\"type\",\"user\",\"text\",\"ts\",\"team\"],\"properties\":{"
      "\"type\":{\"const\":\"message\"},"
      "\"subtype\":{\"enum\":[\"bot_message\",\"me_message\"]},"
      "\"user\":" ID("U and its number") ",\"text\":" STR ",\"ts\":" TS ","
      "\"thread_ts\":" TS ",\"reply_count\":" INT ",\"reply_users_count\":" INT ",\"latest_reply\":" TS ","
      "\"edited\":{\"type\":\"object\",\"required\":[\"user\",\"ts\"],\"properties\":{\"user\":" STR ",\"ts\":" TS "}},"
      "\"files\":" LIST("File") ",\"reactions\":" LIST("Reaction") ","
      "\"blocks\":{\"type\":\"array\",\"description\":\"Its Block Kit blocks, as posted\"},"
      "\"username\":" STR ",\"bot_id\":" STR ",\"app_id\":" STR ",\"bot_profile\":" REF("BotProfile") ","
      "\"icons\":" REF("Icons") ",\"team\":" STR "}}" },
    { "Topic", "{\"type\":\"object\",\"required\":[\"value\",\"creator\",\"last_set\"],\"properties\":{"
               "\"value\":" STR ",\"creator\":" STR ",\"last_set\":" INT "}}" },
    { "Channel",
      "{\"type\":\"object\",\"description\":\"A channel, public or private\","
      "\"required\":[\"id\",\"name\",\"is_channel\",\"is_group\",\"is_im\",\"is_mpim\",\"is_private\",\"created\","
      "\"is_archived\",\"is_general\",\"is_member\",\"name_normalized\",\"creator\",\"topic\",\"purpose\",\"num_members\"],"
      "\"properties\":{\"id\":" ID("C and its number") ",\"name\":" STR ",\"is_channel\":" BOOL ",\"is_group\":" BOOL ","
      "\"is_im\":{\"const\":false},\"is_mpim\":{\"const\":false},\"is_private\":" BOOL ",\"created\":" INT ","
      "\"is_archived\":" BOOL ",\"is_general\":" BOOL ",\"is_member\":" BOOL ",\"name_normalized\":" STR ","
      "\"creator\":" STR ",\"topic\":" REF("Topic") ",\"purpose\":" REF("Topic") ",\"num_members\":" INT "}}" },
    { "Dm",
      "{\"type\":\"object\",\"description\":\"A bot's DM: of two (is_im), with `user`; of more (is_mpim), with num_members\","
      "\"required\":[\"id\",\"created\",\"is_channel\",\"is_group\",\"is_im\",\"is_mpim\",\"is_private\",\"is_open\",\"is_member\"],"
      "\"properties\":{\"id\":" ID("D and its number") ",\"created\":" INT ",\"is_channel\":{\"const\":false},"
      "\"is_group\":{\"const\":false},\"is_im\":" BOOL ",\"is_mpim\":" BOOL ",\"is_private\":{\"const\":true},"
      "\"is_open\":" BOOL ",\"is_member\":" BOOL ",\"user\":" STR ",\"num_members\":" INT "}}" },
    { "Conversation", "{\"oneOf\":[" REF("Channel") "," REF("Dm") "]}" },
    { "Profile",
      "{\"type\":\"object\",\"required\":[\"real_name\",\"display_name\"],\"properties\":{"
      "\"title\":" STR ",\"phone\":" STR ",\"pronouns\":" STR ",\"real_name\":" STR ",\"real_name_normalized\":" STR ","
      "\"display_name\":" STR ",\"display_name_normalized\":" STR ",\"status_text\":" STR ",\"status_emoji\":" STR ","
      "\"status_expiration\":" INT ","
      "\"email\":{\"type\":\"string\",\"description\":\"Only to a token holding users:read.email\"}}}" },
    { "User",
      "{\"type\":\"object\",\"required\":[\"id\",\"team_id\",\"name\",\"deleted\",\"real_name\",\"tz\",\"tz_offset\","
      "\"is_admin\",\"is_owner\",\"is_bot\",\"is_app_user\",\"updated\",\"profile\"],"
      "\"properties\":{\"id\":" ID("U and its number") ",\"team_id\":" STR ",\"name\":" STR ",\"deleted\":" BOOL ","
      "\"real_name\":" STR ",\"tz\":" STR ",\"tz_offset\":" INT ",\"is_admin\":" BOOL ",\"is_owner\":" BOOL ","
      "\"is_bot\":" BOOL ",\"is_app_user\":" BOOL ",\"updated\":" INT ",\"profile\":" REF("Profile") "}}" },
    /* ---- the core methods' answers --------------------------------------- */
    { "AuthTest", ANSWER(",\"url\",\"team\",\"user\",\"team_id\",\"user_id\"",
                         ",\"url\":" STR ",\"team\":" STR ",\"user\":" STR ",\"team_id\":" STR ",\"user_id\":" STR ","
                         "\"bot_id\":{\"type\":\"string\",\"description\":\"A bot's token: the bot\"},"
                         "\"is_enterprise_install\":" BOOL) },
    { "ApiTest", ANSWER(",\"args\"", ",\"args\":{\"type\":\"object\",\"additionalProperties\":" STR "}") },
    { "ChatPostMessage", ANSWER(",\"channel\",\"ts\",\"message\"",
                                ",\"channel\":" STR ",\"ts\":" TS ",\"message\":" REF("Message")) },
    { "ChatUpdate", ANSWER(",\"channel\",\"ts\"", ",\"channel\":" STR ",\"ts\":" TS ",\"text\":" STR) },
    { "ChatDelete", ANSWER(",\"channel\",\"ts\"", ",\"channel\":" STR ",\"ts\":" TS) },
    { "ChatPostEphemeral", ANSWER(",\"message_ts\"", ",\"message_ts\":" TS) },
    { "ChatScheduleMessage", ANSWER(",\"channel\",\"scheduled_message_id\",\"post_at\"",
                                    ",\"channel\":" STR ",\"scheduled_message_id\":" ID("Q and its number")
                                    ",\"post_at\":" INT) },
    { "ScheduledMessage", "{\"type\":\"object\",\"required\":[\"id\",\"channel_id\",\"post_at\",\"date_created\",\"text\"],"
                          "\"properties\":{\"id\":" STR ",\"channel_id\":" STR ",\"post_at\":" INT ","
                          "\"date_created\":" INT ",\"text\":" STR "}}" },
    { "ChatScheduledMessagesList", ANSWER(",\"scheduled_messages\",\"response_metadata\"",
                                          ",\"scheduled_messages\":" LIST("ScheduledMessage") "," META) },
    { "ChatGetPermalink", ANSWER(",\"channel\",\"permalink\"", ",\"channel\":" STR ",\"permalink\":" STR) },
    { "ChatMeMessage", ANSWER(",\"channel\",\"ts\"", ",\"channel\":" STR ",\"ts\":" TS) },
    { "ConversationsList", ANSWER(",\"channels\",\"response_metadata\"", ",\"channels\":" LIST("Conversation") "," META) },
    { "ConversationsInfo", ANSWER(",\"channel\"", ",\"channel\":" REF("Conversation")) },
    { "ConversationsMembers", ANSWER(",\"members\",\"response_metadata\"", ",\"members\":" STRS "," META) },
    { "ConversationsHistory", ANSWER(",\"messages\",\"has_more\"",
                                     ",\"messages\":" LIST("Message") ",\"has_more\":" BOOL ",\"pin_count\":" INT "," META) },
    { "ConversationsReplies", ANSWER(",\"messages\",\"has_more\"",
                                     ",\"messages\":" LIST("Message") ",\"has_more\":" BOOL "," META) },
    { "ConversationsChannel", ANSWER("", ",\"channel\":" REF("Channel")) },
    { "ConversationsOpen", ANSWER(",\"channel\"",
                                  ",\"channel\":{\"type\":\"object\",\"required\":[\"id\"],\"properties\":{\"id\":"
                                  ID("D and its number") "}},\"no_op\":" BOOL ",\"already_open\":" BOOL) },
    { "ConversationsJoin", ANSWER(",\"channel\"", ",\"channel\":" REF("Channel") ",\"warning\":" STR) },
    { "UsersInfo", ANSWER(",\"user\"", ",\"user\":" REF("User")) },
    { "UsersList", ANSWER(",\"members\",\"response_metadata\"", ",\"members\":" LIST("User") ",\"cache_ts\":" INT "," META) },
    { "UsersGetPresence", ANSWER(",\"presence\"", ",\"presence\":{\"enum\":[\"active\",\"away\"]},\"online\":" BOOL) },
    { "UsersProfile", ANSWER(",\"profile\"", ",\"profile\":" REF("Profile")) },
    /* ---- a person's own, by a user token (API.md §8.8) ------------------- */
    { "AuthRevoke", ANSWER(",\"revoked\"", ",\"revoked\":" BOOL) },
    { "ReminderItem",
      "{\"type\":\"object\",\"required\":[\"id\",\"creator\",\"text\",\"recurring\",\"time\"],\"properties\":{"
      "\"id\":" ID("Rm and its number") ",\"creator\":" ID("U and its number") ",\"user\":" ID("Whom it reminds: U and its number")
      ",\"channel\":" ID("Where it is posted: C and its number") ",\"text\":" STR ",\"recurring\":" BOOL
      ",\"recurrence\":{\"enum\":[\"daily\",\"weekdays\",\"weekly\",\"monthly\"]},\"time\":" INT ",\"complete_ts\":" INT "}}" },
    { "Reminder", ANSWER(",\"reminder\"", ",\"reminder\":" REF("ReminderItem")) },
    { "RemindersList", ANSWER(",\"reminders\"", ",\"reminders\":" LIST("ReminderItem")) },
    { "TodoItem",
      "{\"type\":\"object\",\"description\":\"A to-do: OpenChime's own\",\"required\":[\"id\",\"text\",\"due\",\"done\",\"created\"],"
      "\"properties\":{\"id\":" ID("Td and its number") ",\"text\":" STR ",\"due\":" INT ",\"done\":" BOOL
      ",\"date_done\":" INT ",\"created\":" INT "}}" },
    { "Todo", ANSWER(",\"todo\"", ",\"todo\":" REF("TodoItem")) },
    { "TodosList", ANSWER(",\"todos\"", ",\"todos\":" LIST("TodoItem")) },
    /* ---- what an app is sent: the envelope, the events -------------------- */
    { "Authorization", "{\"type\":\"object\",\"required\":[\"team_id\",\"user_id\",\"is_bot\"],\"properties\":{"
                       "\"enterprise_id\":{\"type\":\"null\"},\"team_id\":" STR ",\"user_id\":" STR ","
                       "\"is_bot\":" BOOL ",\"is_enterprise_install\":" BOOL "}}" },
    { "EventCallback",
      "{\"type\":\"object\",\"description\":\"An event, as delivered\","
      "\"required\":[\"type\",\"team_id\",\"api_app_id\",\"event_id\",\"event_time\",\"authorizations\",\"event\"],"
      "\"properties\":{\"type\":{\"const\":\"event_callback\"},\"team_id\":" STR ",\"api_app_id\":" STR ","
      "\"event_id\":" STR ",\"event_time\":" INT ",\"authorizations\":" LIST("Authorization") ","
      "\"event\":" REF("Event") "}}" },
    { "UrlVerification", "{\"type\":\"object\",\"description\":\"The request URL checked: answer with its challenge\","
                         "\"required\":[\"type\",\"challenge\"],\"properties\":{\"type\":{\"const\":\"url_verification\"},"
                         "\"challenge\":" STR "}}" },
    { "Event.message",
      EVENT("message", "", ",\"subtype\":" STR ",\"channel\":" STR ",\"channel_type\":" STR ",\"user\":" STR ","
            "\"text\":" STR ",\"ts\":" TS ",\"thread_ts\":" TS ",\"event_ts\":" TS ",\"hidden\":" BOOL ","
            "\"message\":" OBJ ",\"previous_message\":" OBJ ",\"deleted_ts\":" TS ",\"files\":" ARR ","
            "\"bot_id\":" STR ",\"blocks\":" ARR) },
    { "Event.app_mention", EVENT("app_mention", ",\"user\",\"text\",\"ts\",\"channel\"",
                                 ",\"user\":" STR ",\"text\":" STR ",\"ts\":" TS ",\"channel\":" STR ",\"thread_ts\":" TS
                                 ",\"event_ts\":" TS) },
    { "Event.reaction_added", EVENT("reaction_added", ",\"user\",\"reaction\",\"item\"",
                                    ",\"user\":" STR ",\"reaction\":" STR ",\"item\":" OBJ ",\"item_user\":" STR
                                    ",\"event_ts\":" TS) },
    { "Event.reaction_removed", EVENT("reaction_removed", ",\"user\",\"reaction\",\"item\"",
                                      ",\"user\":" STR ",\"reaction\":" STR ",\"item\":" OBJ ",\"item_user\":" STR
                                      ",\"event_ts\":" TS) },
    { "Event.member_joined_channel", EVENT("member_joined_channel", ",\"user\",\"channel\"",
                                           ",\"user\":" STR ",\"channel\":" STR ",\"channel_type\":" STR) },
    { "Event.member_left_channel", EVENT("member_left_channel", ",\"user\",\"channel\"",
                                         ",\"user\":" STR ",\"channel\":" STR ",\"channel_type\":" STR) },
    { "Event.channel_rename", EVENT("channel_rename", ",\"channel\"", ",\"channel\":" OBJ) },
    { "Event.channel_archive", EVENT("channel_archive", ",\"channel\"", ",\"channel\":" STR ",\"user\":" STR) },
    { "Event.channel_unarchive", EVENT("channel_unarchive", ",\"channel\"", ",\"channel\":" STR ",\"user\":" STR) },
    { "Event.user_change", EVENT("user_change", ",\"user\"", ",\"user\":" OBJ) },
    { "Event.link_shared", EVENT("link_shared", ",\"channel\",\"links\"",
                                 ",\"channel\":" STR ",\"user\":" STR ",\"message_ts\":" TS ",\"links\":" ARR) },
    { "Event.channel_created", EVENT("channel_created", ",\"channel\"", ",\"channel\":" OBJ) },
    { "Event.team_join", EVENT("team_join", ",\"user\"", ",\"user\":" OBJ) },
    { "Event.pin_added", EVENT("pin_added", ",\"channel_id\"", ",\"user\":" STR ",\"channel_id\":" STR ",\"item\":" OBJ) },
    { "Event.pin_removed", EVENT("pin_removed", ",\"channel_id\"", ",\"user\":" STR ",\"channel_id\":" STR ",\"item\":" OBJ) },
    { "Event.emoji_changed", EVENT("emoji_changed", ",\"subtype\"",
                                   ",\"subtype\":{\"enum\":[\"add\",\"rename\",\"remove\"]},\"name\":" STR ",\"names\":" STRS
                                   ",\"old_name\":" STR ",\"new_name\":" STR ",\"value\":" STR) },
    { "Event.file_shared", EVENT("file_shared", ",\"file_id\",\"channel_id\"",
                                 ",\"file_id\":" STR ",\"user_id\":" STR ",\"channel_id\":" STR ",\"file\":" OBJ) },
    { "Event.subteam_created", EVENT("subteam_created", ",\"subteam\"", ",\"subteam\":" OBJ) },
    { "Event.subteam_updated", EVENT("subteam_updated", ",\"subteam\"", ",\"subteam\":" OBJ) },
    { "Event.subteam_members_changed", EVENT("subteam_members_changed", ",\"subteam_id\"",
                                             ",\"subteam_id\":" STR ",\"team_id\":" STR ",\"added_users\":" STRS
                                             ",\"added_users_count\":" INT ",\"removed_users\":" STRS
                                             ",\"removed_users_count\":" INT) },
    { "Event.subteam_self_added", EVENT("subteam_self_added", "", ",\"subteam_id\":" STR) },
    { "Event.subteam_self_removed", EVENT("subteam_self_removed", "", ",\"subteam_id\":" STR) },
    { "Event.app_home_opened", EVENT("app_home_opened", ",\"user\"",
                                     ",\"user\":" STR ",\"channel\":" STR ",\"tab\":" STR ",\"view\":" OBJ) },
    { "Event.app_uninstalled", EVENT("app_uninstalled", "", "") },
    { "Event.tokens_revoked", EVENT("tokens_revoked", "", ",\"tokens\":" OBJ) },
    /* ---- interactions ------------------------------------------------------ */
    { "InteractionUser", "{\"type\":\"object\",\"required\":[\"id\"],\"properties\":{\"id\":" STR ",\"username\":" STR
                         ",\"name\":" STR ",\"team_id\":" STR "}}" },
    { "SlashCommand",
      "{\"type\":\"object\",\"description\":\"A slash command run: a form over HTTP, a JSON object over Socket Mode\","
      "\"required\":[\"command\",\"text\",\"user_id\",\"channel_id\",\"team_id\",\"response_url\",\"trigger_id\"],"
      "\"properties\":{\"token\":" STR ",\"team_id\":" STR ",\"team_domain\":" STR ",\"channel_id\":" STR ","
      "\"channel_name\":" STR ",\"user_id\":" STR ",\"user_name\":" STR ",\"command\":" STR ",\"text\":" STR ","
      "\"api_app_id\":" STR ",\"is_enterprise_install\":" STR ",\"response_url\":" STR ",\"trigger_id\":" STR "}}" },
    { "BlockActions",
      "{\"type\":\"object\",\"description\":\"A button pressed or a menu chosen; sent as the form field `payload` over HTTP\","
      "\"required\":[\"type\",\"user\",\"actions\"],\"properties\":{\"type\":{\"const\":\"block_actions\"},"
      "\"user\":" REF("InteractionUser") ",\"team\":" OBJ ",\"api_app_id\":" STR ",\"trigger_id\":" STR ","
      "\"response_url\":" STR ",\"container\":" OBJ ",\"channel\":" OBJ ",\"message\":" OBJ ",\"view\":" OBJ ","
      "\"state\":" OBJ ",\"actions\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"required\":[\"action_id\"],"
      "\"properties\":{\"action_id\":" STR ",\"block_id\":" STR ",\"type\":" STR ",\"value\":" STR ",\"action_ts\":" STR "}}}}}" },
    { "BlockSuggestion",
      "{\"type\":\"object\",\"description\":\"An external select's options asked for; answered with them\","
      "\"required\":[\"type\",\"action_id\",\"value\",\"user\"],\"properties\":{\"type\":{\"const\":\"block_suggestion\"},"
      "\"action_id\":" STR ",\"block_id\":" STR ",\"value\":" STR ",\"user\":" REF("InteractionUser") ","
      "\"team\":" OBJ ",\"container\":" OBJ ",\"view\":" OBJ "}}" },
    { "ViewSubmission",
      "{\"type\":\"object\",\"description\":\"A modal submitted; answered with nothing, errors, or a view\","
      "\"required\":[\"type\",\"user\",\"view\"],\"properties\":{\"type\":{\"const\":\"view_submission\"},"
      "\"user\":" REF("InteractionUser") ",\"team\":" OBJ ",\"api_app_id\":" STR ",\"trigger_id\":" STR ","
      "\"view\":" OBJ ",\"response_urls\":" ARR "}}" },
    { "ViewClosed",
      "{\"type\":\"object\",\"description\":\"A modal closed, for an app that asked to be told\","
      "\"required\":[\"type\",\"user\",\"view\"],\"properties\":{\"type\":{\"const\":\"view_closed\"},"
      "\"user\":" REF("InteractionUser") ",\"team\":" OBJ ",\"view\":" OBJ ",\"is_cleared\":" BOOL "}}" },
    /* ---- Socket Mode --------------------------------------------------------- */
    { "SocketEnvelope",
      "{\"type\":\"object\",\"description\":\"What Socket Mode sends: acknowledge its envelope_id\","
      "\"required\":[\"envelope_id\",\"type\",\"payload\",\"accepts_response_payload\"],\"properties\":{"
      "\"envelope_id\":" STR ",\"type\":{\"enum\":[\"events_api\",\"slash_commands\",\"interactive\"]},"
      "\"payload\":{\"oneOf\":[" REF("EventCallback") "," REF("SlashCommand") "," REF("Interaction") "]},"
      "\"accepts_response_payload\":" BOOL ",\"retry_attempt\":" INT ",\"retry_reason\":" STR "}}" },
    { "Interaction", "{\"oneOf\":[" REF("BlockActions") "," REF("BlockSuggestion") "," REF("ViewSubmission") ","
                     REF("ViewClosed") "]}" },
    { "SocketHello", "{\"type\":\"object\",\"required\":[\"type\"],\"properties\":{\"type\":{\"const\":\"hello\"},"
                     "\"num_connections\":" INT ",\"debug_info\":" OBJ ",\"connection_info\":" OBJ "}}" },
    { "SocketDisconnect", "{\"type\":\"object\",\"required\":[\"type\",\"reason\"],\"properties\":{"
                          "\"type\":{\"const\":\"disconnect\"},\"reason\":" STR ",\"debug_info\":" OBJ "}}" },
};
enum { N_SCHEMAS = sizeof SCHEMAS / sizeof SCHEMAS[0] };

size_t ocd_webapi_schema_count(void) { return N_SCHEMAS; }

const char *ocd_webapi_schema_at(size_t i, const char **json) {
    if (i >= N_SCHEMAS) return NULL;
    if (json) *json = SCHEMAS[i].json;
    return SCHEMAS[i].name;
}

const char *ocd_webapi_schema(const char *name) {
    for (size_t i = 0; name && i < N_SCHEMAS; i++)
        if (!strcmp(SCHEMAS[i].name, name)) return SCHEMAS[i].json;
    return NULL;
}

/* ---- the documents ----------------------------------------------------------- */

static void put_str(ocd_mcp_buf *b, const char *s) { ocd_mcp_put_str(b, s, strlen(s)); }

/* "components":{"schemas":{...}}, and the Event union of every event in the
 * catalog -- each schema's name and JSON, as written above. */
static void put_schemas(ocd_mcp_buf *b) {
    ocd_mcp_put(b, "\"schemas\":{");
    for (size_t i = 0; i < N_SCHEMAS; i++) {
        if (i) ocd_mcp_put(b, ",");
        put_str(b, SCHEMAS[i].name);
        ocd_mcp_put(b, ":");
        ocd_mcp_put(b, SCHEMAS[i].json);
    }
    ocd_mcp_put(b, ",\"Event\":{\"description\":\"One event of the catalog, by its type\",\"oneOf\":[");
    for (size_t i = 0; i < ocw_app_event_count(); i++)
        ocd_mcp_putf(b, "%s{\"$ref\":\"#/components/schemas/Event.%s\"}", i ? "," : "", ocw_app_event_at(i));
    ocd_mcp_put(b, "]}}");
}

/* What an argument is, as a schema: its form's JSON types, a form sending
 * every one as a string. */
static void put_arg(ocd_mcp_buf *b, const ocd_webapi_argdef *d) {
    static const char *const TYPE[] = {
        [OCD_WA_ARG_STRING] = "\"string\"", [OCD_WA_ARG_ID] = "\"string\"", [OCD_WA_ARG_INT] = "[\"string\",\"integer\"]",
        [OCD_WA_ARG_BOOL] = "[\"string\",\"boolean\"]", [OCD_WA_ARG_TS] = "\"string\"",
        [OCD_WA_ARG_JSON] = "[\"string\",\"array\",\"object\"]", [OCD_WA_ARG_LIST] = "\"string\"",
    };
    static const char *const FORM[] = {
        [OCD_WA_ARG_STRING] = "text", [OCD_WA_ARG_ID] = "id", [OCD_WA_ARG_INT] = "integer", [OCD_WA_ARG_BOOL] = "boolean",
        [OCD_WA_ARG_TS] = "ts", [OCD_WA_ARG_JSON] = "json", [OCD_WA_ARG_LIST] = "list",
    };
    ocd_mcp_putf(b, "{\"type\":%s,\"description\":", TYPE[d->type]);
    put_str(b, d->about);
    ocd_mcp_putf(b, ",\"x-openchime-form\":\"%s\"", FORM[d->type]);
    if (d->type == OCD_WA_ARG_ID) { ocd_mcp_put(b, ",\"x-openchime-id-kinds\":"); put_str(b, d->kinds); }
    if (d->missing) { ocd_mcp_put(b, ",\"x-openchime-error-missing\":"); put_str(b, d->missing); }
    if (d->invalid) { ocd_mcp_put(b, ",\"x-openchime-error-invalid\":"); put_str(b, d->invalid); }
    ocd_mcp_put(b, "}");
}

static void put_args_schema(ocd_mcp_buf *b, const ocd_webapi_method *m) {
    ocd_mcp_put(b, "{\"type\":\"object\",\"required\":[");
    int n = 0;
    for (const ocd_webapi_argdef *d = m->args; d && d->name; d++)
        if (d->required) { if (n++) ocd_mcp_put(b, ","); put_str(b, d->name); }
    ocd_mcp_put(b, "],\"properties\":{");
    n = 0;
    for (const ocd_webapi_argdef *d = m->args; d && d->name; d++) {
        if (n++) ocd_mcp_put(b, ",");
        put_str(b, d->name);
        ocd_mcp_put(b, ":");
        put_arg(b, d);
    }
    ocd_mcp_put(b, "}}");
}

static const char *bucket_name(ocd_webapi_bucket k) {
    switch (k) {
    case OCD_WEBAPI_READ:   return "reads";
    case OCD_WEBAPI_SEARCH: return "searches";
    case OCD_WEBAPI_POST:   return "posts";
    default:                return "free";
    }
}

int ocd_webapi_openapi(ocd_mcp_buf *b, const char *version) {
    ocd_mcp_put(b, "{\"openapi\":\"3.1.0\",\"info\":{\"title\":\"OpenChime Pulse API\",\"version\":");
    put_str(b, version && version[0] ? version : "dev");
    ocd_mcp_put(b, ",\"summary\":\"Read, search and post in an OpenChime workspace\","
                   "\"description\":\"The Pulse API is served in the method form of the common chat-platform convention: "
                   "POST /api/<method> with a form or JSON body (or GET with a query), the token as a bearer, and a JSON "
                   "answer whose `ok` says whether it worked. A refused call is answered 200 with `ok` false and an `error` "
                   "code, as the convention does; 429 is a rate limit, with Retry-After. Ids are a letter and a number "
                   "(U42 a person, C7 a channel); a message's `ts` is its second, a dot and its id.\","
                   "\"license\":{\"name\":\"AGPL-3.0-or-later\",\"identifier\":\"AGPL-3.0-or-later\"}},"
                   "\"servers\":[{\"url\":\"https://{workspace}/api\",\"variables\":{\"workspace\":"
                   "{\"default\":\"chat.example.com\",\"description\":\"The workspace's address\"}}}],"
                   "\"security\":[{\"token\":[]}],\"paths\":{");
    for (size_t i = 0; ocd_webapi_method_at(i); i++) {
        const ocd_webapi_method *m = ocd_webapi_method_at(i);
        char family[32];
        snprintf(family, sizeof family, "%.*s", (int)strcspn(m->name, "."), m->name);
        ocd_mcp_putf(b, "%s\"/%s\":{\"post\":{\"operationId\":", i ? "," : "", m->name);
        put_str(b, m->name);
        ocd_mcp_put(b, ",\"summary\":");
        put_str(b, m->about);
        ocd_mcp_put(b, ",\"tags\":[");
        put_str(b, family);
        ocd_mcp_put(b, "],\"x-openchime-scopes\":[");
        if (m->scope) put_str(b, m->scope);
        if (m->scope_private) { ocd_mcp_put(b, ","); put_str(b, m->scope_private); }
        ocd_mcp_putf(b, "],\"x-openchime-rate-limit\":\"%s\",\"requestBody\":{\"content\":{", bucket_name(m->bucket));
        ocd_mcp_put(b, "\"application/x-www-form-urlencoded\":{\"schema\":");
        put_args_schema(b, m);
        ocd_mcp_put(b, "},\"application/json\":{\"schema\":");
        put_args_schema(b, m);
        ocd_mcp_put(b, "}}},\"responses\":{\"200\":{\"description\":");
        put_str(b, m->answer ? "The answer, or the error the call was refused with"
                             : "The answer, not yet described in full beyond `ok`, or the error");
        ocd_mcp_put(b, ",\"content\":{\"application/json\":{\"schema\":{\"oneOf\":[");
        ocd_mcp_putf(b, "{\"$ref\":\"#/components/schemas/%s\"},{\"$ref\":\"#/components/schemas/Error\"}]}}}",
                     m->answer ? m->answer : "Ok");
        if (!m->answer) ocd_mcp_put(b, ",\"x-openchime-undescribed\":true");
        ocd_mcp_put(b, "},\"429\":{\"description\":\"Over the token's limit: Retry-After says when to try again\","
                       "\"content\":{\"application/json\":{\"schema\":{\"$ref\":\"#/components/schemas/Error\"}}}}}}}");
    }
    ocd_mcp_put(b, "},\"components\":{\"securitySchemes\":{\"token\":{\"type\":\"http\",\"scheme\":\"bearer\","
                   "\"description\":\"An agent's token, an app's bot token, or an app-level token for "
                   "apps.connections.open\"}},");
    put_schemas(b);
    ocd_mcp_put(b, "}}");
    return b->failed ? -1 : 0;
}

/* AsyncAPI's messages: each a name, what it is, and its payload's schema. */
static const struct { const char *name, *title, *schema, *ctype; } MESSAGES[] = {
    { "EventCallback", "An event", "EventCallback", "application/json" },
    { "UrlVerification", "The request URL checked", "UrlVerification", "application/json" },
    { "SlashCommand", "A slash command run", "SlashCommand", "application/x-www-form-urlencoded" },
    { "BlockActions", "A button pressed or a menu chosen", "BlockActions", "application/x-www-form-urlencoded" },
    { "BlockSuggestion", "An external select's options asked for", "BlockSuggestion", "application/x-www-form-urlencoded" },
    { "ViewSubmission", "A modal submitted", "ViewSubmission", "application/x-www-form-urlencoded" },
    { "ViewClosed", "A modal closed", "ViewClosed", "application/x-www-form-urlencoded" },
    { "SocketEnvelope", "An event, command or interaction over Socket Mode", "SocketEnvelope", "application/json" },
    { "SocketHello", "A Socket Mode connection opened", "SocketHello", "application/json" },
    { "SocketDisconnect", "A Socket Mode connection about to close", "SocketDisconnect", "application/json" },
};

int ocd_webapi_asyncapi(ocd_mcp_buf *b, const char *version) {
    ocd_mcp_put(b, "{\"asyncapi\":\"3.0.0\",\"info\":{\"title\":\"OpenChime Pulse API: what an app is sent\",\"version\":");
    put_str(b, version && version[0] ? version : "dev");
    ocd_mcp_put(b, ",\"description\":\"The events, slash commands and interactions an OpenChime workspace sends an app: "
                   "signed HTTPS POSTs to the request URL the app's manifest declares (X-Slack-Signature, v0, an HMAC-SHA256 "
                   "of v0:<timestamp>:<body> under the app's signing secret), or over a Socket Mode connection the app "
                   "opens with apps.connections.open. A form-encoded interaction carries its JSON in the field `payload`.\","
                   "\"license\":{\"name\":\"AGPL-3.0-or-later\",\"identifier\":\"AGPL-3.0-or-later\"}},"
                   "\"servers\":{\"app\":{\"host\":\"app.example.com\",\"protocol\":\"https\","
                   "\"description\":\"The app's own request URL\"},"
                   "\"socket\":{\"host\":\"chat.example.com\",\"protocol\":\"wss\","
                   "\"description\":\"The workspace, at the address apps.connections.open gives\"}},"
                   "\"channels\":{\"requests\":{\"address\":\"/slack/events\",\"servers\":[{\"$ref\":\"#/servers/app\"}],"
                   "\"messages\":{");
    for (size_t i = 0; i < 7; i++)
        ocd_mcp_putf(b, "%s\"%s\":{\"$ref\":\"#/components/messages/%s\"}", i ? "," : "", MESSAGES[i].name, MESSAGES[i].name);
    ocd_mcp_put(b, "}},\"socket\":{\"address\":\"/api/socket\",\"servers\":[{\"$ref\":\"#/servers/socket\"}],\"messages\":{");
    for (size_t i = 7; i < sizeof MESSAGES / sizeof *MESSAGES; i++)
        ocd_mcp_putf(b, "%s\"%s\":{\"$ref\":\"#/components/messages/%s\"}", i > 7 ? "," : "", MESSAGES[i].name, MESSAGES[i].name);
    ocd_mcp_put(b, "}}},\"operations\":{\"receiveRequests\":{\"action\":\"receive\",\"channel\":{\"$ref\":\"#/channels/requests\"},"
                   "\"summary\":\"What the app's request URL is sent\"},"
                   "\"receiveSocket\":{\"action\":\"receive\",\"channel\":{\"$ref\":\"#/channels/socket\"},"
                   "\"summary\":\"What a Socket Mode connection is sent\"}},\"components\":{\"messages\":{");
    for (size_t i = 0; i < sizeof MESSAGES / sizeof *MESSAGES; i++) {
        ocd_mcp_putf(b, "%s\"%s\":{\"name\":\"%s\",\"title\":", i ? "," : "", MESSAGES[i].name, MESSAGES[i].name);
        put_str(b, MESSAGES[i].title);
        ocd_mcp_putf(b, ",\"contentType\":\"%s\",\"payload\":{\"$ref\":\"#/components/schemas/%s\"}}", MESSAGES[i].ctype,
                     MESSAGES[i].schema);
    }
    ocd_mcp_put(b, "},");
    put_schemas(b);
    ocd_mcp_put(b, "}}");
    return b->failed ? -1 : 0;
}
