#ifndef OCD_WSEXPORT_H
#define OCD_WSEXPORT_H

/* A workspace's history as files (REQ-360, ARCH-124): the folder
 * docs/details/EXPORT.md defines, version 1, written by the workspace's own
 * daemon from its own database, to a folder the operator names. Run as
 * `openchimed --export DIR`, beside a live daemon or with it stopped: it reads
 * one snapshot on a read-only connection and writes nothing but the folder. */

#include <stdint.h>
#include <stdio.h>
#include <sqlite3.h>

#include "ocd/blobstore.h"

#define OCD_WSEXPORT_VERSION 1

typedef struct {
    const char *workspace;      /* the manifest's `workspace`; NULL or "" is null */
    const char *daemon;         /* the manifest's `daemon`: the build id */
    uint64_t    now_ms;         /* the manifest's `exported_ms` */
    FILE       *progress;       /* a line per file written; NULL: none */
    /* A test's seam: called once, after the first file is written and while
     * the snapshot is held, so a write committed then can be shown not to be
     * in the export. NULL in the daemon. */
    void      (*between)(void *ctx);
    void       *between_ctx;
} ocd_wsexport_opts;

/* Write the export of `db` (and the bytes of its files, read from `bs`) into
 * `dir`, which must be absent or empty. 0 on success. On a failure, -1 with
 * `err` saying why; a folder that was begun is left with a manifest marked
 * `"incomplete": true`, and a folder that was not empty is not touched. */
int ocd_wsexport_write(sqlite3 *db, ocd_blobstore *bs, const char *dir, const ocd_wsexport_opts *o,
                       char *err, size_t errcap);

/* `openchimed --export DIR`: the configuration loaded as the daemon loads it,
 * its database opened read-only and its blob store (S3 without the cache's
 * uploader), then ocd_wsexport_write. The process's exit status. */
int ocd_wsexport_cli(const char *dir);

#endif /* OCD_WSEXPORT_H */
