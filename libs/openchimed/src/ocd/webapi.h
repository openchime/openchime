/*
 * The HTTP API's pure parts (docs/details/API.md, ARCH-123): a request's
 * arguments read from its query, a form or a JSON body; the method table; ids
 * and a message's `ts` written and read; cursors; and the answers and errors
 * written. No I/O, no database, no globals: the event loop
 * (netloop.webapi.c) authenticates, limits, audits and runs each method
 * through the writer's jobs and readers, and answers with what is built here.
 *
 * The convention is the common chat platform's method form (ARCH-131,
 * docs/plans/BOLT.md §1.1): `POST /api/<method>`, a form or JSON body, the
 * token as a bearer, and a JSON answer with `ok`.
 */
#ifndef OCD_WEBAPI_H
#define OCD_WEBAPI_H

#include <stddef.h>
#include <stdint.h>

#include "ocd/mcp.h"   /* ocd_mcp_buf: the JSON text an answer is written into */

#define OCD_WEBAPI_PREFIX   "/api/"
#define OCD_WEBAPI_BODY_MAX 131072u
/* Where a file is fetched and sent, with the agent's token: this and `F<id>`. */
#define OCD_WEBAPI_FILE_PATH "/api/file/"
/* Where an upload's bytes are sent: this and the ticket files.getUploadURLExternal
 * gave, 64 hex digits, good once for OCD_WEBAPI_UPLOAD_TTL_MS. */
#define OCD_WEBAPI_UPLOAD_PATH "/api/file/upload/"
#define OCD_WEBAPI_TICKET_LEN  64u
#define OCD_WEBAPI_UPLOAD_TTL_MS (10u * 60u * 1000u)

/* --- a message's ts --------------------------------------------------------- */

/* A message's `ts` (ARCH-131): the Unix second it was posted, a dot, and its
 * id, zero-padded to at least six digits -- "1730295731.090211". An app that
 * reads it as a time gets the right second, and the part after the dot names
 * the message. At most 20 + 1 + 20 characters and the NUL. */
#define OCD_WEBAPI_TS_MAX 48

/* `ts` for message `id` posted at `created_ms`. Returns its length. */
size_t ocd_webapi_ts(char out[OCD_WEBAPI_TS_MAX], uint64_t created_ms, uint64_t id);

/* Read the `len` bytes at `s` as a `ts` or a plain time: digits, then
 * optionally a dot and digits. `*sec` is the whole part; `*frac` the digits
 * after the dot as a number and `*frac_digits` how many there were (0 when
 * there is no dot). Returns 0, or -1 for anything else (empty, a sign, a
 * second dot, no digit on either side of the dot, more than 20 digits in a
 * part). Whether the fraction is a message's id is the caller's to decide,
 * by finding that message posted in that second (ocd_webapi_ts_names). */
int ocd_webapi_ts_parse(const char *s, size_t len, uint64_t *sec, uint64_t *frac, int *frac_digits);

/* Whether a parsed `ts` names message `id` posted at `created_ms`: a fraction
 * of at least six digits equal to the id, and the same second. 1 or 0. */
int ocd_webapi_ts_names(uint64_t sec, uint64_t frac, int frac_digits, uint64_t id, uint64_t created_ms);

/* --- ids -------------------------------------------------------------------- */

/* An id as the convention writes it, a kind letter and the number: `U42` a
 * person, agent or bot; `C7` a channel, public or private; `S3` a user group;
 * `F9` a file; `T…` the workspace. Read: 0 with *id, or -1 when `s` is not
 * `kind` followed by 1 to 20 digits that fit, or names 0, which no row is. */
int ocd_webapi_id(const char *s, size_t len, char kind, uint64_t *id);

/* --- the arguments ---------------------------------------------------------- */

#define OCD_WEBAPI_ARGS_MAX 32

typedef struct {
    char  *name;
    char  *value;        /* NUL-terminated; a JSON object or array as its text */
    size_t value_len;
} ocd_webapi_arg;

typedef struct ocd_webapi_args {
    ocd_webapi_arg a[OCD_WEBAPI_ARGS_MAX];
    size_t         n;
} ocd_webapi_args;

/* A request's arguments: its query's, then its body's -- a form, or a JSON
 * object whose strings are unescaped, whose numbers and literals are their
 * text and whose objects and arrays are their JSON text. An argument named
 * twice keeps its first value. 0, or -1 for a body that is neither (or is
 * malformed), or more than OCD_WEBAPI_ARGS_MAX arguments. `out` is freed with
 * ocd_webapi_args_free either way. */
int ocd_webapi_args_read(const char *query, size_t qlen, const char *body, size_t blen, int is_json, int is_form,
                        ocd_webapi_args *out);
void ocd_webapi_args_free(ocd_webapi_args *a);

/* The value of `name`, or NULL when absent (`*len` its length, if asked). */
const char *ocd_webapi_get(const ocd_webapi_args *a, const char *name, size_t *len);
/* `name` as a number: 0 with *v; 1 when absent (`*v` untouched); -1 when it
 * is not one. */
int ocd_webapi_arg_u64(const ocd_webapi_args *a, const char *name, uint64_t *v);
/* `name` as a flag: "true" or "1" is 1, "false" or "0" is 0, absent is
 * `dflt`; anything else is -1. */
int ocd_webapi_arg_bool(const ocd_webapi_args *a, const char *name, int dflt);
/* `name` as an id of `kind`: 0 with *id; 1 when absent; -1 when malformed. */
int ocd_webapi_arg_id(const ocd_webapi_args *a, const char *name, char kind, uint64_t *id);

/* --- the methods ------------------------------------------------------------ */

/* Which limit a call counts against (REQ-354). */
typedef enum { OCD_WEBAPI_FREE = 0, OCD_WEBAPI_READ, OCD_WEBAPI_SEARCH, OCD_WEBAPI_POST } ocd_webapi_bucket;

typedef enum {
    OCD_WA_AUTH_TEST = 1, OCD_WA_API_TEST,
    OCD_WA_CHAT_POST, OCD_WA_CHAT_UPDATE, OCD_WA_CHAT_DELETE, OCD_WA_CHAT_EPHEMERAL, OCD_WA_CHAT_SCHEDULE,
    OCD_WA_CHAT_UNSCHEDULE, OCD_WA_CHAT_SCHEDULED_LIST, OCD_WA_CHAT_PERMALINK,
    OCD_WA_CONV_LIST, OCD_WA_CONV_INFO, OCD_WA_CONV_MEMBERS, OCD_WA_USERS_CONVERSATIONS,
    OCD_WA_CONV_HISTORY, OCD_WA_CONV_REPLIES, OCD_WA_SEARCH_MESSAGES,
    OCD_WA_CONV_INVITE, OCD_WA_CONV_KICK, OCD_WA_CONV_LEAVE, OCD_WA_CONV_RENAME, OCD_WA_CONV_ARCHIVE,
    OCD_WA_CONV_UNARCHIVE, OCD_WA_CONV_TOPIC, OCD_WA_CONV_PURPOSE, OCD_WA_CONV_MARK,
    OCD_WA_USERS_INFO, OCD_WA_USERS_LIST, OCD_WA_USERS_PRESENCE, OCD_WA_USERS_BY_EMAIL, OCD_WA_USERS_PROFILE,
    OCD_WA_UG_LIST, OCD_WA_UG_USERS_LIST, OCD_WA_UG_CREATE, OCD_WA_UG_UPDATE, OCD_WA_UG_DISABLE, OCD_WA_UG_ENABLE,
    OCD_WA_UG_USERS_UPDATE,
    OCD_WA_DND_INFO, OCD_WA_DND_TEAM,
    OCD_WA_REACT_GET, OCD_WA_REACT_LIST, OCD_WA_REACT_ADD, OCD_WA_REACT_REMOVE,
    OCD_WA_PINS_LIST, OCD_WA_PINS_ADD, OCD_WA_PINS_REMOVE,
    OCD_WA_BM_LIST, OCD_WA_BM_ADD, OCD_WA_BM_EDIT, OCD_WA_BM_REMOVE,
    OCD_WA_FILES_LIST, OCD_WA_FILES_INFO, OCD_WA_FILES_UPLOAD_URL, OCD_WA_FILES_COMPLETE, OCD_WA_FILES_DELETE,
    OCD_WA_TEAM_INFO, OCD_WA_EMOJI_LIST,
    OCD_WA_CONV_OPEN, OCD_WA_CONV_CLOSE, OCD_WA_CONV_JOIN, OCD_WA_CONV_CREATE,
    OCD_WA_APPS_CONN_OPEN,
    OCD_WA_VIEWS_OPEN, OCD_WA_VIEWS_PUSH, OCD_WA_VIEWS_UPDATE, OCD_WA_VIEWS_PUBLISH,
    OCD_WA_BOTS_INFO, OCD_WA_CHAT_ME,
    /* A person's, by an app's user token (APPS.md §4), or an agent's own. */
    OCD_WA_AUTH_REVOKE,
    OCD_WA_REM_ADD, OCD_WA_REM_INFO, OCD_WA_REM_LIST, OCD_WA_REM_COMPLETE, OCD_WA_REM_DELETE,
    OCD_WA_TODO_ADD, OCD_WA_TODO_LIST, OCD_WA_TODO_EDIT, OCD_WA_TODO_COMPLETE, OCD_WA_TODO_DELETE,
    OCD_WA_USERS_SET_PRESENCE, OCD_WA_USERS_PROFILE_SET,
    OCD_WA_N
} ocd_webapi_method_id;

/* What an argument holds (the API's description, API.md §12, writes each as
 * a string of its form). */
typedef enum {
    OCD_WA_ARG_STRING = 0,   /* any text */
    OCD_WA_ARG_ID,           /* one of `kinds`' letters and 1 to 20 digits: C42, U7 */
    OCD_WA_ARG_INT,          /* a whole number, in digits */
    OCD_WA_ARG_BOOL,         /* true, false, 1 or 0 */
    OCD_WA_ARG_TS,           /* a message's ts, or a plain time: digits, a dot, digits */
    OCD_WA_ARG_JSON,         /* a JSON array or object, as its text */
    OCD_WA_ARG_LIST,         /* a comma-separated list */
} ocd_webapi_arg_type;

/* One argument a method reads: its name and form, whether it is required,
 * and the error the method answers when it is required and absent
 * (`missing`) or present and not of its form (`invalid`); NULL where the
 * method's own handler decides (a view, a list whose items it checks). An
 * empty value counts as absent. Before a handler runs, the call is held to
 * these (ocd_webapi_args_check), so what the description says a method
 * takes is what it takes. */
typedef struct {
    const char         *name;
    ocd_webapi_arg_type type;
    const char         *kinds;      /* OCD_WA_ARG_ID: the letters allowed */
    int                 required;
    const char         *missing, *invalid;
    const char         *about;      /* one line */
} ocd_webapi_argdef;

/* One row of the table: a method is its name, the scope it needs (`scope`
 * for a public channel or anything not a channel, `scope_private` for a
 * private channel when that differs; NULL for none), the limit it counts
 * against, and what it is: the arguments it reads (ended by a row with no
 * name), the schema its answer is described by in the description
 * (`components/schemas/<answer>`; NULL for one not yet described in full,
 * which the description says), and a line about it. */
typedef struct {
    const char              *name;
    ocd_webapi_method_id     id;
    const char              *scope;
    const char              *scope_private;
    ocd_webapi_bucket        bucket;
    const ocd_webapi_argdef *args;
    const char              *answer;
    const char              *about;
} ocd_webapi_method;

/* The error a call of `m` with `a` is refused with before its handler runs:
 * a required argument absent, or one present and not of its form; NULL when
 * none. `*which`, if asked, is the argument's name. */
const char *ocd_webapi_args_check(const ocd_webapi_method *m, const ocd_webapi_args *a, const char **which);

#ifdef OC_TEST_SEAMS
/* The test builds only: `fn` is told the name of every argument read, by
 * any thread, until it is set back to NULL (tests/test/apispec.c). */
void ocd_webapi_seam_on_read(void (*fn)(const char *name, void *ctx), void *ctx);
/* `fn` is told every answer the API gives, over HTTP or to an in-workspace
 * app (`method` NULL when the request named none it has), and `sent` every
 * event, command or interaction handed to an in-workspace app, by its kind
 * ("event", "slash_commands", "interactive"), until set back to NULL
 * (tests/test/appflow.c holds them to the description). The loop calls
 * ocd_webapi_seam_answered and ocd_webapi_seam_sent. */
void ocd_webapi_seam_on_traffic(void (*answered)(const char *method, const char *body, size_t len, void *ctx),
                                void (*sent)(const char *kind, const char *body, void *ctx), void *ctx);
void ocd_webapi_seam_answered(const char *method, const char *body, size_t len);
void ocd_webapi_seam_sent(const char *kind, const char *body);
#endif

/* 1 when only an app's bot token may call method `id` (docs/details/APPS.md
 * §4): opening, closing and joining conversations, and making channels. */
int ocd_webapi_bot_only(ocd_webapi_method_id id);
/* 1 when an app's user token may call method `id` (API.md §2): auth.test,
 * auth.revoke, users.profile.get, and what acts for its person -- reminders,
 * to-dos, presence and profile. A user token calls nothing else. */
int ocd_webapi_user_token_ok(ocd_webapi_method_id id);
/* 1 when method `id` acts for a person, so a bot's token may not call it, as
 * the convention has it: auth.revoke and the user token's own methods but
 * auth.test and users.profile.get. An agent's token calls them as itself. */
int ocd_webapi_person_only(ocd_webapi_method_id id);
/* 1 when only a user token may call method `id`: auth.revoke. */
int ocd_webapi_user_token_only(ocd_webapi_method_id id);

/* 1 when only an app-level token may call method `id`, and it nothing else:
 * apps.connections.open (Socket Mode, APPS.md §5.3). */
int ocd_webapi_app_level_only(ocd_webapi_method_id id);
/* The scopes by which an app's bot reads its DMs with method `id`, beside
 * the table's channel scopes: of two (`*im`) and of more (`*mpim`); 0 when
 * the method reads none. Which one a DM asks for is the job's to check. */
int ocd_webapi_dm_scopes(ocd_webapi_method_id id, const char **im, const char **mpim);

/* The method `len` bytes at `name` names, or NULL. */
const ocd_webapi_method *ocd_webapi_method_find(const char *name, size_t len);
/* The table, in the reference's order: row `i`, or NULL past the end. */
const ocd_webapi_method *ocd_webapi_method_at(size_t i);

/* The API's description (API.md §12, webapi.schemas.c). Its named schemas:
 * the name of schema `i` and, in `*json`, the schema; NULL past the end. A
 * schema by name, or NULL; an answer's is the name a method's `answer` gives. */
size_t      ocd_webapi_schema_count(void);
const char *ocd_webapi_schema_at(size_t i, const char **json);
const char *ocd_webapi_schema(const char *name);
/* The documents: openapi.json (OpenAPI 3.1, the methods) and asyncapi.json
 * (AsyncAPI 3.0, what an app is sent), as release `version`. -1 when the
 * buffer failed. */
int ocd_webapi_openapi(ocd_mcp_buf *b, const char *version);
int ocd_webapi_asyncapi(ocd_mcp_buf *b, const char *version);

/* --- cursors ---------------------------------------------------------------- */

/* A cursor is opaque to the caller: a page's position (`kind`, a letter, and
 * two numbers, the second 0 where unused) in base64url, so a caller passes it
 * back rather than building one. */
#define OCD_WEBAPI_CURSOR_MAX 96
size_t ocd_webapi_cursor(char out[OCD_WEBAPI_CURSOR_MAX], char kind, uint64_t a, uint64_t b);
/* 0 with *a and *b, or -1 when `s` is not a cursor of `kind`. */
int ocd_webapi_cursor_read(const char *s, size_t len, char kind, uint64_t *a, uint64_t *b);
/* A search's cursor: its rank and the last message's id. */
size_t ocd_webapi_cursor_rank(char out[OCD_WEBAPI_CURSOR_MAX], double rank, uint64_t id);
int ocd_webapi_cursor_rank_read(const char *s, size_t len, double *rank, uint64_t *id);

/* --- answers ---------------------------------------------------------------- */

/* `{"ok":true` -- the caller writes its fields (each led by a comma), then
 * ocd_webapi_close. */
void ocd_webapi_open(ocd_mcp_buf *b);
/* `,"response_metadata":{"next_cursor":"…"}` (empty at the end), then `}`. */
void ocd_webapi_close_cursor(ocd_mcp_buf *b, const char *next);
void ocd_webapi_close(ocd_mcp_buf *b);
/* `{"ok":false,"error":"<code>"}`. */
void ocd_webapi_error(ocd_mcp_buf *b, const char *code);
/* A scope missing: `missing_scope`, with the scope `needed` and the token's
 * `provided`, comma-separated as the convention writes them. */
void ocd_webapi_missing_scope(ocd_mcp_buf *b, const char *needed, const char *provided);

/* The headers every answer carries for its limit (REQ-354), each ending
 * "\r\n": the limit, what is left of it, and the seconds until it resets. */
size_t ocd_webapi_limit_headers(char *out, size_t cap, unsigned limit, unsigned remaining, unsigned reset_s);

/* A file's type from its name's extension, as a client declares one
 * (application/octet-stream when it says nothing known): an upload through the
 * API names no type, and the previews and the clients go by it. */
const char *ocd_webapi_mime_for(const char *name, size_t len);

#endif /* OCD_WEBAPI_H */
