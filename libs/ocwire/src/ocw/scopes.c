/* The scope catalog: see scopes.h. The names and descriptions are
 * docs/details/API.md §2's, word for word. */

#include "ocw/scopes.h"

#include <string.h>

static const ocw_scope CATALOG[] = {
    { "chat:write",        "Post and edit its own messages in channels it is in" },
    { "channels:read",     "See the names and members of public channels it is in" },
    { "channels:history",  "Read messages in public channels it is in" },
    { "groups:read",       "See the names and members of private channels it is in" },
    { "groups:history",    "Read messages in private channels it is in" },
    { "im:history",        "Read direct messages it is part of" },
    { "users:read",        "See people's names, titles and time zones" },
    { "users:read.email",  "See people's email addresses" },
    { "reactions:read",    "See reactions in channels it is in" },
    { "reactions:write",   "Add and remove its own reactions" },
    { "app_mentions:read", "See messages that mention it" },
    { "commands",          "Add slash commands and shortcuts" },
    { "links:read",        "See links to its own domains" },
    { "links:write",       "Show previews of links to its own domains" },
    /* The HTTP API's (docs/details/API.md §2): what an agent's token may do
     * beyond reading and posting, each in the channels it is in. */
    { "channels:manage",    "Manage public channels it is in: invite, remove, rename, archive, set the topic" },
    { "groups:write",       "Manage private channels it is in: invite, remove, rename, archive, set the topic" },
    { "users.profile:read", "See people's profiles: their fields, pronouns and status" },
    { "usergroups:read",    "See the workspace's user groups and who is in them" },
    { "usergroups:write",   "Create, change and turn off user groups, and set who is in them" },
    { "dnd:read",           "See whether people have notifications paused" },
    { "pins:read",          "See pinned messages in channels it is in" },
    { "pins:write",         "Pin and unpin messages in channels it is in" },
    { "bookmarks:read",     "See the bookmarks of channels it is in" },
    { "bookmarks:write",    "Add, change and remove bookmarks in channels it is in" },
    { "files:read",         "See and download files shared in channels it is in" },
    { "files:write",        "Upload, share and delete its own files" },
    { "team:read",          "See the workspace's name, address and icon" },
    { "emoji:read",         "See the workspace's custom emoji" },
    /* An app's bot's alone (docs/details/APPS.md §4): an agent's token is
     * refused the methods that use them. */
    { "im:write",           "Open and close direct messages with people" },
    { "mpim:write",         "Open and close group direct messages with people" },
    { "channels:join",      "Join public channels" },
    { "chat:write.public",  "Post in public channels it is not in" },
    /* A bot's own DMs and group DMs, listed and read (the catalog's order
     * is its numbering, so these come last). */
    { "im:read",            "See the direct messages it is part of" },
    { "mpim:read",          "See the group direct messages it is part of" },
    { "mpim:history",       "Read group direct messages it is part of" },
    /* An app's bot's alone: a post under another name and icon. */
    { "chat:write.customize", "Post with a custom name and icon" },
    /* A user token's alone (docs/details/APPS.md §4): what an app does as the
     * person who approved it, never as its bot or an agent. */
    { "reminders:read",      "See the reminders you set" },
    { "reminders:write",     "Set, complete and delete reminders as you" },
    { "todos:read",          "See your to-do list" },
    { "todos:write",         "Add, change, complete and delete your to-dos" },
    { "users:write",         "Set your presence" },
    { "users.profile:write", "Change your profile and status" },
};
/* Where the user tokens' scopes begin: they come last. */
#define FIRST_USER_ONLY 36
#define N_SCOPES (sizeof CATALOG / sizeof CATALOG[0])
_Static_assert(N_SCOPES <= OCW_SCOPES_MAX, "the catalog outgrew what the clients list");

_Static_assert(FIRST_USER_ONLY < N_SCOPES, "the user tokens' scopes are the catalog's last");

size_t ocw_scope_count(void) { return N_SCOPES; }

int ocw_scope_user_only(const char *name, size_t len) {
    for (size_t i = FIRST_USER_ONLY; name && i < N_SCOPES; i++)
        if (strlen(CATALOG[i].name) == len && memcmp(CATALOG[i].name, name, len) == 0) return 1;
    return 0;
}

const ocw_scope *ocw_scope_at(size_t i) { return i < N_SCOPES ? &CATALOG[i] : NULL; }

static long scope_index(const char *name, size_t len) {
    for (size_t i = 0; i < N_SCOPES; i++)
        if (strlen(CATALOG[i].name) == len && memcmp(CATALOG[i].name, name, len) == 0) return (long)i;
    return -1;
}

const ocw_scope *ocw_scope_find(const char *name, size_t len) {
    long i = name ? scope_index(name, len) : -1;
    return i < 0 ? NULL : &CATALOG[i];
}

int ocw_scopes_normalize(const char *list, size_t len, char *out, size_t cap) {
    if (!out || cap == 0) return -1;
    unsigned char seen[N_SCOPES] = { 0 };
    size_t i = 0;
    while (i < len) {
        size_t j = i;
        while (j < len && list[j] != ' ') j++;
        if (j == i) return -1;                           /* empty name: two spaces, or one at an end */
        long k = scope_index(list + i, j - i);
        if (k < 0) return -1;
        seen[k] = 1;
        if (j == len) break;
        i = j + 1;
        if (i == len) return -1;                         /* a trailing space */
    }
    size_t at = 0;
    for (size_t k = 0; k < N_SCOPES; k++) {
        if (!seen[k]) continue;
        size_t n = strlen(CATALOG[k].name);
        if (at + (at ? 1 : 0) + n + 1 > cap) return -1;
        if (at) out[at++] = ' ';
        memcpy(out + at, CATALOG[k].name, n);
        at += n;
    }
    out[at] = '\0';
    return 0;
}

int ocw_scopes_has(const char *list, const char *want) {
    size_t n = want ? strlen(want) : 0;
    if (!n) return 0;
    for (const char *q = list; q && *q;) {
        const char *e = strchr(q, ' ');
        size_t l = e ? (size_t)(e - q) : strlen(q);
        if (l == n && memcmp(q, want, n) == 0) return 1;
        q = e ? e + 1 : q + l;
    }
    return 0;
}
