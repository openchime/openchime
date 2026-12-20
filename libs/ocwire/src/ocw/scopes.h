/*
 * The scope catalog (docs/details/API.md §2): the kinds of access a token for an
 * agent, a bot or a person (a user token, whose own scopes come last) may be
 * given, each with what an owner, an admin or the person is told when
 * choosing it. One table, in libs/ocwire/ because both ends read it: the daemon
 * refuses a mint naming anything outside it (docs/details/MCP.md §3.1), and the
 * clients show each scope's description when a token is minted.
 *
 * A token's scopes travel and are stored as names separated by single spaces.
 * No allocation.
 */
#ifndef OCW_SCOPES_H
#define OCW_SCOPES_H

#include <stddef.h>

/* The most scopes the catalog holds, so a client's list of them is sized once. */
#define OCW_SCOPES_MAX 48

typedef struct {
    const char *name;   /* "chat:write" */
    const char *desc;   /* "Post and edit its own messages in channels it is in" */
} ocw_scope;

/* The catalog, in the document's order. */
size_t          ocw_scope_count(void);
const ocw_scope *ocw_scope_at(size_t i);

/* Whether the scope named by the `len` bytes at `name` is a user token's
 * alone (an app acting as the person who approved it, APPS.md §4): never an
 * agent's token's or a bot's. 1 or 0; 0 for a name not in the catalog. */
int ocw_scope_user_only(const char *name, size_t len);

/* The scope named by the `len` bytes at `name`, or NULL. */
const ocw_scope *ocw_scope_find(const char *name, size_t len);

/* Whether `list` (names separated by single spaces, NUL-terminated) holds
 * the scope `want`. 1 or 0. The one check every surface makes of a token. */
int ocw_scopes_has(const char *list, const char *want);

/* `list` (`len` bytes, names separated by single spaces; empty is no scopes)
 * written to `out` in the catalog's order, each once, NUL-terminated. Returns
 * 0, or -1 when a name is not in the catalog, a separator is not one space, or
 * `out` is too small. */
int ocw_scopes_normalize(const char *list, size_t len, char *out, size_t cap);

#endif
