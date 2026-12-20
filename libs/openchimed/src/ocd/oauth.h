/*
 * The daemon as the MCP endpoint's OAuth authorization server, its pure parts
 * (docs/details/AUTH.md §8.13): the two metadata documents, a client's
 * registration and its metadata document checked, the authorize and token
 * requests read, PKCE, the tokens and the eight-letter approval code, the
 * authorize page and the redirect back. No I/O, no database, no globals: the
 * event loop (libs/openchimed/src/ocd/netloop.c) serves, the writer (libs/openchimed/src/ocd/dbwriter.c) keeps
 * the state, and both build with what is here.
 *
 * A person's client is approved in their signed-in OpenChime app with the code
 * the page shows; the page signs nobody in and runs no script.
 */
#ifndef OCD_OAUTH_H
#define OCD_OAUTH_H

#include <stddef.h>
#include <stdint.h>

#include "ocd/mcp.h"   /* ocd_mcp_buf */

/* Every secret is a prefix and 32 random bytes in base64url; the prefixes
 * tell them apart from each other and from an agent's token ("ocpt_"). */
#define OCD_OAUTH_ACCESS_PREFIX   "ocpa_"   /* an access token: an hour */
#define OCD_OAUTH_REFRESH_PREFIX  "ocpr_"   /* a refresh token: the connection's lifetime */
#define OCD_OAUTH_CODE_PREFIX     "ocac_"   /* an authorization code: once, within a minute */
#define OCD_OAUTH_REQUEST_PREFIX  "ocrq_"   /* the authorize page's own handle */
#define OCD_OAUTH_CLIENT_PREFIX   "occl_"   /* a registered client's id: not a secret */
#define OCD_OAUTH_TOKEN_MAX       64        /* the longest: a prefix, 43 characters, room */

#define OCD_OAUTH_ACCESS_TTL_MS   3600000u        /* one hour */
#define OCD_OAUTH_PENDING_TTL_MS  600000u         /* an approval waits ten minutes */
#define OCD_OAUTH_CODE_TTL_MS     60000u          /* an authorization code, one minute */
#define OCD_OAUTH_PAGE_REFRESH_S  3u              /* the authorize page reloads itself */
#define OCD_OAUTH_DOC_MAX         65536u          /* a client metadata document's bytes */
#define OCD_OAUTH_DOC_TIMEOUT_MS  5000            /* ...and how long its fetch may take */
#define OCD_OAUTH_DOC_TTL_MS      86400000u       /* ...and how long it is kept */
#define OCD_OAUTH_CODE_LEN        8               /* the approval code's letters */
#define OCD_OAUTH_NAME_MAX        100             /* a client's name, bytes */
#define OCD_OAUTH_URI_MAX         512             /* a redirect URI or client id, bytes */
#define OCD_OAUTH_URIS_MAX        8               /* redirect URIs one client may declare */
#define OCD_OAUTH_STATE_MAX       512             /* the client's state, bytes */

#define OCD_OAUTH_RESOURCE_PATH   "/.well-known/oauth-protected-resource"
#define OCD_OAUTH_SERVER_PATH     "/.well-known/oauth-authorization-server"
#define OCD_OAUTH_AUTHORIZE_PATH  "/oauth/authorize"
#define OCD_OAUTH_TOKEN_PATH      "/oauth/token"
#define OCD_OAUTH_REGISTER_PATH   "/oauth/register"

/* An app installed by OAuth (docs/details/APPS.md §9.2): the authorize page an
 * owner or admin is sent to, the method a service exchanges the code at, and
 * a rotating bot token's life and the refresh token that renews it. */
#define OCD_APP_AUTHORIZE_PATH    "/oauth/v2/authorize"
#define OCD_APP_ACCESS_METHOD     "oauth.v2.access"
#define OCD_APP_REFRESH_PREFIX    "ocar_"
#define OCD_APP_TOKEN_TTL_S       43200u          /* twelve hours */
/* A user token: an app acting as the person who approved it (APPS.md §4,
 * API.md §2), one per person per install, kept as its SHA-256; with
 * `token_rotation`, it lives as a bot token does and is renewed the same way. */
#define OCD_APP_USER_PREFIX       "ocpu_"

/* The workspace's origin from a request's Host: "https://<host>". 0, or -1
 * when the host holds anything a host name or an address with a port cannot. */
int ocd_oauth_base(const char *host, size_t len, char *out, size_t cap);

/* The documents, for the origin `base`. */
void ocd_oauth_resource_metadata(ocd_mcp_buf *b, const char *base);
void ocd_oauth_server_metadata(ocd_mcp_buf *b, const char *base);

/* A redirect URI a client may declare: https with a host, or http to a
 * loopback address (127.0.0.1, [::1], localhost); never a fragment, a space
 * or a control character. 1 or 0. */
int ocd_oauth_redirect_ok(const char *uri);
/* Whether `uri` is among `lines` (the declared URIs, one to a line): the same
 * string, or for a loopback http URI the same but for its port (RFC 8252
 * §7.3, a native client's port is its own to pick). 1 or 0. */
int ocd_oauth_uris_has(const char *lines, const char *uri);
/* A client id that is a Client ID Metadata Document's URL: https, a host and
 * a path, no fragment; with `allow_http_loopback`, a test's http://127.0.0.1
 * too. 1 or 0. */
int ocd_oauth_client_id_is_url(const char *id, int allow_http_loopback);

/* A client as it identified itself. */
typedef struct {
    char   name[OCD_OAUTH_NAME_MAX + 1];
    char   uris[OCD_OAUTH_URIS_MAX][OCD_OAUTH_URI_MAX + 1];
    size_t n_uris;
} ocd_oauth_client_meta;

/* The declared URIs as one string, a line each. */
void ocd_oauth_uris_join(const ocd_oauth_client_meta *m, char *out, size_t cap);

/* A registration request's body (RFC 7591), or a metadata document fetched
 * from `url` (its `client_id` must be `url`). 0 with `out` filled, or -1 with
 * `err` naming what is wrong, in words for the client. */
int ocd_oauth_parse_registration(const char *body, size_t len, ocd_oauth_client_meta *out, char *err, size_t errcap);
int ocd_oauth_parse_document(const char *body, size_t len, const char *url, int allow_http_loopback,
                            ocd_oauth_client_meta *out, char *err, size_t errcap);
/* The log line for a metadata document from `url` that was not fetched, into
 * `out`: "oauth: client metadata document <url> not fetched: <reason>". The
 * reason is `herr` when the request failed, "HTTP <status>" when the reply was
 * not 200, `parse_err` when the parser refused the document, and, with none of
 * those, "not on a public address": the address check is the only other way a
 * fetch fails. The URL is cut to OCD_OAUTH_URI_MAX bytes, and a control
 * character anywhere is written as '?', so a URL or a reply cannot write lines
 * of its own into the log. */
void ocd_oauth_fetch_failure(const char *url, const char *herr, int status, const char *parse_err, char *out, size_t cap);
/* A registration's answer. */
void ocd_oauth_registered(ocd_mcp_buf *b, const char *client_id, const ocd_oauth_client_meta *m, uint64_t issued_s);

/* A form-encoded (application/x-www-form-urlencoded, or a query) field,
 * percent-decoded into `out`: 0; -1 absent; -2 repeated, too long or not
 * decodable. */
int ocd_oauth_form_get(const char *form, size_t len, const char *key, char *out, size_t cap);

/* An authorize request (GET /oauth/authorize's query). A request carrying
 * `request` (and `code`, the code it shows) is the page reloading itself: the
 * daemon keeps the code hashed only, so the page carries it. */
typedef struct {
    char client_id[OCD_OAUTH_URI_MAX + 1];
    char redirect_uri[OCD_OAUTH_URI_MAX + 1];
    char challenge[48];
    char state[OCD_OAUTH_STATE_MAX + 1];
    char resource[OCD_OAUTH_URI_MAX + 1];
    char request[OCD_OAUTH_TOKEN_MAX];
    char code[OCD_OAUTH_CODE_LEN + 1];   /* the reload's: the code the page shows */
    char user_scope[OCD_OAUTH_URI_MAX + 1];   /* an app's: what it asks of the person approving, space-separated */
} ocd_oauth_authorize;

/* Read and check an authorize request against this workspace's resource
 * (`<base>/mcp`). 0, or -1 with `err` the sentence the page shows. */
int ocd_oauth_parse_authorize(const char *query, size_t len, const char *resource, ocd_oauth_authorize *out,
                             char *err, size_t errcap);

typedef enum { OCD_OAUTH_GRANT_CODE = 1, OCD_OAUTH_GRANT_REFRESH } ocd_oauth_grant;
typedef struct {
    ocd_oauth_grant grant;
    char code[OCD_OAUTH_TOKEN_MAX];
    char verifier[132];
    char redirect_uri[OCD_OAUTH_URI_MAX + 1];
    char client_id[OCD_OAUTH_URI_MAX + 1];
    char resource[OCD_OAUTH_URI_MAX + 1];
    char refresh[OCD_OAUTH_TOKEN_MAX];
} ocd_oauth_token_req;

/* An app's authorize request (GET /oauth/v2/authorize's query): `client_id`
 * the app's id, a `redirect_uri`, an S256 `code_challenge`, a `state`, and
 * optionally `scope`, the scopes asked for, comma- or space-separated, into
 * `resource` (the app's manifest decides which it gets; asking for another is
 * refused when the request begins), and `user_scope`, the scopes asked of the
 * person who approves it, into `user_scope` the same way. A reload carries `request` and `code` as
 * ocd_oauth_parse_authorize's does. 0, or -1 with the page's sentence. */
int ocd_oauth_parse_app_authorize(const char *query, size_t len, ocd_oauth_authorize *out, char *err, size_t errcap);

/* Read a token request's form body. NULL, or the OAuth error code to answer
 * ("invalid_request", "unsupported_grant_type"). */
const char *ocd_oauth_parse_token(const char *form, size_t len, ocd_oauth_token_req *out);

/* PKCE S256 (RFC 7636): `verifier` 43 to 128 unreserved characters whose
 * SHA-256, in base64url, is `challenge`. 1 or 0. */
int ocd_oauth_pkce_ok(const char *verifier, const char *challenge);

/* A new secret: `prefix` and 32 random bytes in base64url. 0, or -1. */
int ocd_oauth_mint(const char *prefix, char *out, size_t cap);
/* The SHA-256 a secret is stored as: of the whole string, prefix and all. */
int ocd_oauth_hash(const char *secret, size_t len, uint8_t out[32]);

/* AGENT an agent's or an app's bot token; PERSON a person's AI client's
 * access token; USER an app's user token. */
typedef enum { OCD_OAUTH_TOKEN_OTHER = 0, OCD_OAUTH_TOKEN_AGENT, OCD_OAUTH_TOKEN_PERSON, OCD_OAUTH_TOKEN_USER } ocd_oauth_token_kind;
/* Which a bearer token is, by its prefix. */
ocd_oauth_token_kind ocd_oauth_token_of(const char *tok, size_t len);

/* The approval code: eight letters from the device codes' alphabet. */
int ocd_oauth_approval_code(char out[OCD_OAUTH_CODE_LEN + 1]);
/* The code eight random bytes make, one letter each: what
 * ocd_oauth_approval_code makes of the bytes it draws. */
void ocd_oauth_code_from(const uint8_t r[OCD_OAUTH_CODE_LEN], char out[OCD_OAUTH_CODE_LEN + 1]);
/* A code as a person typed it -- either case, a dash or spaces anywhere -- as
 * its eight letters. 0, or -1 when it is not one. */
int ocd_oauth_code_normalize(const char *in, char out[OCD_OAUTH_CODE_LEN + 1]);

/* A connection's lifetime in days: never (0), 30, 90 or 365. 1 or 0. */
int ocd_oauth_lifetime_ok(uint32_t days);

/* The authorize page. */
typedef enum {
    OCD_OAUTH_PAGE_PENDING = 1,   /* name the client, show the code, reload itself */
    OCD_OAUTH_PAGE_EXPIRED,       /* the request waited too long */
    OCD_OAUTH_PAGE_REFUSED,       /* `message` says why */
    OCD_OAUTH_PAGE_OFF,           /* connections are off on this workspace */
    OCD_OAUTH_PAGE_APP_PENDING,   /* an app's install: name it, show the code, reload itself */
    OCD_OAUTH_PAGE_APP_EXPIRED,   /* ...and waited too long */
    OCD_OAUTH_PAGE_APP_AS_YOU     /* an installed app asking to act as the person: theirs to approve */
} ocd_oauth_page_kind;
/* `reload` is the path and query the pending page reloads to. */
void ocd_oauth_page(ocd_mcp_buf *b, ocd_oauth_page_kind kind, const char *client_name, const char *code,
                   const char *reload, const char *message);

/* The redirect back to the client: `redirect_uri` with `code` (or `error`),
 * `state` and `iss` (RFC 9207) added to its query. */
void ocd_oauth_redirect(ocd_mcp_buf *b, const char *redirect_uri, const char *code, const char *error,
                       const char *state, const char *iss);

/* The token endpoint's answers. */
void ocd_oauth_token_json(ocd_mcp_buf *b, const char *access, const char *refresh, unsigned expires_in);
void ocd_oauth_error_json(ocd_mcp_buf *b, const char *error, const char *description);

#endif /* OCD_OAUTH_H */
