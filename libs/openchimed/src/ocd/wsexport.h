#ifndef OCD_WSEXPORT_H
#define OCD_WSEXPORT_H

/* A workspace's history as one signed file (REQ-360, ARCH-124): the .tar.gz
 * docs/details/EXPORT.md defines, version 1, written by the workspace's own
 * daemon from its own database, to a file the operator names. Run as
 * `openchimed --export FILE`, beside a live daemon or with it stopped: it reads
 * one snapshot on a read-only connection and writes nothing but the file. */

#include <stdint.h>
#include <stdio.h>
#include <sqlite3.h>

#include "ocd/blobstore.h"
#include "ocd/exportkey.h"

#define OCD_WSEXPORT_VERSION 1
#define OCD_WSEXPORT_ROOT    "openchime-export/"     /* the folder everything in it is under */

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
    const char *key_pem;        /* what it is signed with (exportkey.h) */
} ocd_wsexport_opts;

/* Write the export of `db` (and the bytes of its files, read from `bs`) to `path`,
 * which must not be there. 0 on success. On a failure, -1 with `err` saying why, and
 * nothing at `path`: it is named so only once it is whole. */
int ocd_wsexport_write(sqlite3 *db, ocd_blobstore *bs, const char *path, const ocd_wsexport_opts *o,
                       char *err, size_t errcap);

/* `openchimed --export FILE`: the configuration loaded as the daemon loads it,
 * its database opened read-only and its blob store (S3 without the cache's
 * uploader), then ocd_wsexport_write. The process's exit status. */
int ocd_wsexport_cli(const char *path);

/* What a sound export says of itself. */
typedef struct {
    char     workspace[256], fingerprint[OCD_EXPORTKEY_FP];
    uint64_t exported_ms, messages, attachments;
} ocd_wsexport_report;

/* Whether the export at `path` is whole and as it was signed, reading all of it and
 * writing nothing: the manifest's signature; each file's digest and count against it;
 * each attachment's against its record; and nothing in it that those do not name.
 * Given a `fingerprint`, that the key is that one: without, whose it is is the
 * caller's to ask (r->fingerprint). 0, or -1 with why in `err`. */
int ocd_wsexport_check(const char *path, const char *fingerprint, ocd_wsexport_report *r, char *err, size_t errcap);

/* `openchimed --check-export FILE [FINGERPRINT]`, and what it finds printed. 0 when it is
 * sound and signed by the key named, or with none named by this server's; 3 when it is
 * sound and signed by another; 1 when it is not. */
int ocd_wsexport_check_cli(const char *path, const char *fingerprint);

#endif /* OCD_WSEXPORT_H */
