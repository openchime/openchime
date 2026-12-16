#ifndef OCD_WSIMPORT_H
#define OCD_WSIMPORT_H

/* A workspace's history read back in (REQ-360, ARCH-124): an export
 * (wsexport.h, docs/details/EXPORT.md §6) into this daemon's own database, new or in
 * use. Run as `openchimed --import FILE [FINGERPRINT]` with the daemon stopped. All of
 * it goes in, or none. */

#include <stdint.h>
#include <stdio.h>
#include <sqlite3.h>

#include "ocd/blobstore.h"

typedef struct {
    const char *fingerprint;    /* whose export it must be; NULL: whoever's, the caller having asked */
    uint64_t    now_ms;
    FILE       *log;            /* the whole of it, and the report at its end */
    FILE       *screen;         /* how far it has got; NULL: nobody is watching */
} ocd_wsimport_opts;

/* What came of one, as the report says it. */
typedef struct {
    uint64_t matched, made;                               /* people */
    uint64_t channels, renamed, dms;
    uint64_t messages, reactions, pins, polls, files, files_gone;
    uint64_t groups, emoji, bookmarks, fields, calls;
    uint64_t already;                                     /* records an earlier import brought */
    uint64_t attention;                                   /* lines under "Needs attention" */
} ocd_wsimport_counts;

/* The export at `path` into `db` (at this daemon's schema, with the functions of
 * ocd_migrate_functions) and its files into `bs`. 0, or -1 with why in `err` and the
 * database as it was. Either way the log ends with the report. */
int ocd_wsimport_read(sqlite3 *db, ocd_blobstore *bs, const char *path, const ocd_wsimport_opts *o,
                      ocd_wsimport_counts *n, char *err, size_t errcap);

/* `openchimed --import FILE [FINGERPRINT]`. The process's exit status. */
int ocd_wsimport_cli(const char *path, const char *fingerprint);

#endif /* OCD_WSIMPORT_H */
