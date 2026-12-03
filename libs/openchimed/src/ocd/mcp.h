/*
 * The MCP surface's pure parts (docs/details/MCP.md, ARCH-120): a request read
 * and checked, the tools described, results written as JSON, a page of
 * messages bounded and cut, a search excerpt, and the per-token budget. No
 * I/O, no database, no globals: the event loop (libs/openchimed/src/ocd/netloop.c) authenticates,
 * reads through the writer's readers and answers with what is built here.
 *
 * One revision, 2026-07-28: stateless, one JSON-RPC request per POST and one
 * JSON object back, tools only.
 */
#ifndef OCD_MCP_H
#define OCD_MCP_H

#include <stddef.h>
#include <stdint.h>

#define OCD_MCP_REVISION        "2026-07-28"
#define OCD_MCP_TTL_MS          60000u        /* tools/list may be cached this long */
#define OCD_MCP_HISTORY_DEFAULT 50
#define OCD_MCP_HISTORY_MAX     200
#define OCD_MCP_SEARCH_DEFAULT  20
#define OCD_MCP_SEARCH_MAX      50
#define OCD_MCP_EXCERPT_MAX     300u          /* characters */
#define OCD_MCP_PAGE_MAX        65536u        /* bytes of text in one page */
#define OCD_MCP_CUT_AT          8000u         /* characters of one message's text */
#define OCD_MCP_SEARCH_COST     3u            /* a search costs three reads */
#define OCD_MCP_HEADER_MISMATCH (-32020)

typedef enum { OCD_MCP_DISCOVER = 1, OCD_MCP_TOOLS_LIST, OCD_MCP_TOOLS_CALL } ocd_mcp_method;
typedef enum { OCD_MCP_TOOL_NONE = 0, OCD_MCP_READ_HISTORY, OCD_MCP_SEARCH, OCD_MCP_POST } ocd_mcp_tool;

/* What the request's headers said, as the I/O thread passed them. */
typedef struct {
    const char *version; size_t version_len;   /* MCP-Protocol-Version */
    const char *method;  size_t method_len;    /* Mcp-Method */
    const char *name;    size_t name_len;      /* Mcp-Name */
    const char *origin;  size_t origin_len;
    const char *host;    size_t host_len;
} ocd_mcp_headers;

/* One request, read. Strings are NUL-terminated copies; `text` is heap (free
 * with ocd_mcp_call_free). An argument absent is 0 / "" with its has_ flag 0. */
typedef struct {
    ocd_mcp_method method;
    ocd_mcp_tool   tool;
    char          id[80];        /* the JSON-RPC id, as JSON text ("1", "\"a\"") */
    char          channel[160];
    uint64_t      thread, before, after;
    int           has_before, has_after;
    uint64_t      since_ms, until_ms;
    int           has_since, has_until;
    int           limit;         /* 0: the tool's default */
    char          query[512];
    char          from[160];
    char          cursor[64];
    char         *text;
    size_t        text_len;
    char          key[72];
    /* A tools/call whose arguments are wrong: answered as a tool error with
     * this sentence, "" when they are right. */
    char          arg_error[160];
} ocd_mcp_call;

void ocd_mcp_call_free(ocd_mcp_call *c);

/* A growing JSON text. */
typedef struct { char *p; size_t len, cap; int failed; } ocd_mcp_buf;
void ocd_mcp_buf_free(ocd_mcp_buf *b);
void ocd_mcp_put(ocd_mcp_buf *b, const char *s);
void ocd_mcp_putn(ocd_mcp_buf *b, const char *s, size_t n);
void ocd_mcp_putf(ocd_mcp_buf *b, const char *fmt, ...);
/* `n` bytes of UTF-8 as a JSON string, quotes included. */
void ocd_mcp_put_str(ocd_mcp_buf *b, const char *s, size_t n);
/* A time in ms since the epoch as RFC 3339 in UTC, quoted. */
void ocd_mcp_put_time(ocd_mcp_buf *b, uint64_t ms);

/* Read and check a request: the revision in the header and in `_meta`, the
 * headers against the body, the Origin, and the method and its arguments.
 * Returns 0 with `out` filled, or the HTTP status to answer with `err` (a
 * whole JSON body) filled. `out` must be freed either way. */
int ocd_mcp_parse(const char *body, size_t len, const ocd_mcp_headers *h, ocd_mcp_call *out, ocd_mcp_buf *err);

/* RFC 3339 to ms since the epoch: 0, or -1. */
int ocd_mcp_parse_time(const char *s, uint64_t *ms);

/* A JSON-RPC error body for `id` (JSON text, or NULL for null). */
void ocd_mcp_error(ocd_mcp_buf *b, const char *id, int code, const char *message, const char *data_json);

/* The result envelopes. Each writes a whole JSON-RPC response. */
void ocd_mcp_discover(ocd_mcp_buf *b, const char *id, const char *server_version);
/* `names`: the conversations the caller can read, by name ("#general"). */
void ocd_mcp_tools_list(ocd_mcp_buf *b, const char *id, const char *server_version,
                       const char *const *names, size_t n_names);
/* A tool's result: `structured` is a JSON object's text; `is_error` makes it
 * a tool error with `structured` as {"error": ...}. */
void ocd_mcp_tool_result(ocd_mcp_buf *b, const char *id, const char *server_version, const char *structured,
                        int is_error);
/* A tool error with a plain message. */
void ocd_mcp_tool_error(ocd_mcp_buf *b, const char *id, const char *server_version, const char *message);

/* One message as a tool returns it. */
typedef struct {
    uint64_t    id;
    const char *author;        /* display name */
    const char *handle;        /* "" when it has none */
    const char *author_kind;   /* "person", "agent" or "webhook" */
    uint64_t    at_ms;
    const char *text;
    size_t      text_len;
    int         edited;
    uint32_t    replies;
    const char *channel;       /* search only: the conversation's name, else NULL */
    uint64_t    channel_id;
    /* Files: names, types and sizes, not content. */
    size_t      n_files;
    const char *const *file_names;
    const char *const *file_types;
    const uint64_t    *file_sizes;
} ocd_mcp_msg;

/* Cut `text` to at most OCD_MCP_CUT_AT characters at the last whole line
 * before the limit (or at the limit when it holds no line break). The kept
 * length in bytes, with `*chars` the full length in characters. */
size_t ocd_mcp_cut(const char *text, size_t len, size_t limit_chars, size_t *chars);

/* An excerpt of at most OCD_MCP_EXCERPT_MAX characters around the first word
 * of `query` found in `text`, ignoring ASCII case; the start when none is. */
size_t ocd_mcp_excerpt(const char *text, size_t len, const char *query, char *out, size_t cap);

/* A page of `n` messages, in id order. `newest_first_kept`: when the page
 * must end short of the text budget, keep the newest (a page read backwards)
 * rather than the oldest. Writes `"messages":[...]` and the cursors, and
 * returns how many were kept (at least one when n > 0). `more_older` /
 * `more_newer` say whether the reader holds more beyond the page's ends. A
 * message is cut (`truncated`) unless it is the page's only one. */
size_t ocd_mcp_page(ocd_mcp_buf *b, const ocd_mcp_msg *msgs, size_t n, int newest_first_kept,
                   int more_older, int more_newer, int as_search, const char *query);

/* The per-token budget: a bucket of `burst`, refilled at `per_minute` a
 * minute. Takes `cost` at `now_ms`: 0, or the whole seconds to wait. */
typedef struct { double level; uint64_t at_ms; int primed; } ocd_mcp_bucket;
unsigned ocd_mcp_bucket_take(ocd_mcp_bucket *b, uint64_t now_ms, unsigned cost, unsigned per_minute, unsigned burst);

#endif /* OCD_MCP_H */
