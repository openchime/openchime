/* The directory's filters and sorts (CLIENT.md, "The directory"): people,
 * channels and user groups, chosen and ordered in the client from what it
 * already holds -- the roster, the channel list and the groups. Each fills
 * `out` with up to `cap` picks and returns how many. */
#ifndef OCA_DIRECTORY_H
#define OCA_DIRECTORY_H

#include <stddef.h>
#include <stdint.h>

#include "oca/model.h"

enum { OCA_DIR_BY_NAME = 0, OCA_DIR_BY_ACTIVE, OCA_DIR_BY_MEMBERS };

/* People: by role (OCW_ROLE_*, or -1 for any), by account state (0 any, 1
 * active, 2 deactivated), whose title contains `title` and whose time zone is
 * `tz` (NULL or "" for any), and whose name, title or status contains `q`, all
 * ignoring case;
 * agents are never listed. Sorted by name, or OCA_DIR_BY_ACTIVE: the most
 * recently seen first, then by name. `out` holds indices into m->users. */
typedef struct {
    int         role;
    int         state;
    const char *title, *tz, *q;
    int         sort;
} oca_dir_people;
enum { OCA_DIR_ANY_STATE = 0, OCA_DIR_ACTIVE = 1, OCA_DIR_DEACTIVATED = 2 };
size_t oca_dir_filter_people(const oca_model *m, const oca_dir_people *f, size_t *out, size_t cap);

/* Channels (never DMs): public, or private ones you are in (`vis` 0 any, 1
 * public, 2 private); member or not (`member` 0 any, 1 member, 2 not);
 * archived or not (`archived` 0 not archived, 1 archived only, 2 either); and
 * whose name contains `q`. Sorted by name, OCA_DIR_BY_MEMBERS (the most
 * first) or OCA_DIR_BY_ACTIVE (the latest message first), then by name.
 * `out` holds channel ids. */
typedef struct {
    int         vis, member, archived;
    const char *q;
    int         sort;
} oca_dir_channels;
enum { OCA_DIR_ANY = 0, OCA_DIR_PUBLIC = 1, OCA_DIR_PRIVATE = 2 };
enum { OCA_DIR_MEMBER = 1, OCA_DIR_NOT_MEMBER = 2 };
enum { OCA_DIR_LIVE = 0, OCA_DIR_ARCHIVED = 1, OCA_DIR_EITHER = 2 };
size_t oca_dir_filter_channels(const oca_model *m, const oca_dir_channels *f, uint64_t *out, size_t cap);

/* User groups whose name or handle contains `q`, by name, or
 * OCA_DIR_BY_MEMBERS (the largest first, then by name). `out` holds indices
 * into m->groups. */
size_t oca_dir_filter_groups(const oca_model *m, const char *q, int sort, size_t *out, size_t cap);

#endif /* OCA_DIRECTORY_H */
