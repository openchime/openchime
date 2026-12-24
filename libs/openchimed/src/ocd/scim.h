#ifndef OCD_SCIM_H
#define OCD_SCIM_H

/* SCIM 2.0 provisioning (AUTH.md §8.14; RFC 7643, RFC 7644): the subset of the
 * Users resource that identity providers use, served by the daemon under
 * /scim/v2/ when OPENCHIME_SCIM_TOKEN is set. Users only, no Groups.
 *
 * This file is the protocol, with no database: which request a method and path
 * are, what a body asks for, and the JSON each answer is. The net loop checks
 * the token and hands the request to the writer (dbwriter.scim.c), which reads
 * and changes accounts and answers through the functions here. */

#include <stddef.h>
#include <stdint.h>

#define OCD_SCIM_PREFIX   "/scim/v2/"
#define OCD_SCIM_MAX_BODY 16384u

enum {
    OCD_SCIM_NOT_FOUND = 0,       /* not a SCIM path: 404 */
    OCD_SCIM_UNSUPPORTED,         /* a SCIM path or method this does not serve: 501 */
    OCD_SCIM_CONFIG,              /* GET ServiceProviderConfig */
    OCD_SCIM_SCHEMAS,             /* GET Schemas */
    OCD_SCIM_RESOURCE_TYPES,      /* GET ResourceTypes */
    OCD_SCIM_LIST,                /* GET Users[?filter=…&startIndex=…&count=…] */
    OCD_SCIM_GET,                 /* GET Users/<id> */
    OCD_SCIM_CREATE,              /* POST Users */
    OCD_SCIM_REPLACE,             /* PUT Users/<id> */
    OCD_SCIM_PATCH,               /* PATCH Users/<id> */
    OCD_SCIM_DELETE               /* DELETE Users/<id> */
};

enum { OCD_SCIM_FIELD = 256, OCD_SCIM_PAGE_MAX = 100 };

/* A list's filter: by userName or externalId, equal to `value`. */
enum { OCD_SCIM_FILTER_NONE = 0, OCD_SCIM_FILTER_USERNAME, OCD_SCIM_FILTER_EXTERNAL_ID };

typedef struct {
    int      kind;                     /* OCD_SCIM_* */
    uint64_t id;                       /* GET, PUT, PATCH, DELETE: the user */
    int      filter;                   /* LIST: OCD_SCIM_FILTER_* */
    char     filter_value[OCD_SCIM_FIELD];
    uint32_t start_index;              /* LIST: 1-based */
    uint32_t count;                    /* LIST: at most OCD_SCIM_PAGE_MAX */
} ocd_scim_route;

/* What a POST, PUT or PATCH says about a user. Each has_* says the request set
 * that attribute; a PUT sets what it carries. */
typedef struct {
    int  has_user_name, has_display_name, has_external_id, has_active;
    char user_name[OCD_SCIM_FIELD];    /* the address the account is bound to, lower case */
    char display_name[OCD_SCIM_FIELD];
    char external_id[OCD_SCIM_FIELD];
    int  active;
} ocd_scim_user;

/* A user as the writer read it, for an answer. */
typedef struct {
    uint64_t id;
    const char *user_name, *display_name, *email, *external_id;
    int active;
    uint64_t created_ms;
} ocd_scim_row;

/* An answer being written: heap, grown as needed; `failed` once memory ran out. */
typedef struct { char *p; size_t len, cap; int failed; } ocd_scim_buf;
void ocd_scim_buf_free(ocd_scim_buf *b);

/* Which request `method` and `path` (its query string included) are. */
void ocd_scim_route_of(const char *method, size_t mlen, const char *path, size_t plen, ocd_scim_route *out);

/* A POST or PUT body (`patch` 0), or a PATCH body (`patch` 1), into *out. 0, or
 * -1 with a reason in why (a SCIM "invalidValue" or "invalidSyntax"). */
int ocd_scim_parse_user(const char *body, size_t len, int patch, ocd_scim_user *out, char *why, size_t cap);

/* Whether `addr` is an address a user can be bound to: one @, something on each side. */
int ocd_scim_address_ok(const char *addr);

/* The answers. A user; a list of `n` of `total` from `start` (1-based); an
 * error with its HTTP status, scimType (or NULL) and detail; the three
 * static documents. */
void ocd_scim_user_json(ocd_scim_buf *b, const ocd_scim_row *u);
void ocd_scim_list_begin(ocd_scim_buf *b, uint64_t total, uint32_t start, uint32_t n);
void ocd_scim_list_item(ocd_scim_buf *b, const ocd_scim_row *u, int first);
void ocd_scim_list_end(ocd_scim_buf *b);
void ocd_scim_error_json(ocd_scim_buf *b, int status, const char *scim_type, const char *detail);
void ocd_scim_static_json(ocd_scim_buf *b, int kind);

#endif
