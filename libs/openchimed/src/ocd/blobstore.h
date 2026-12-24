#ifndef OCD_BLOBSTORE_H
#define OCD_BLOBSTORE_H

#include <stddef.h>
#include "ocd/config.h"   /* ocd_s3_config */
#include <stdint.h>

/* Attachment blob storage (ARCH-70). Attachment *bytes* live here, never in
 * SQLite — the daemon streams them to/from this store in bounded chunks as it
 * proxies a transfer (ARCH-69). The interface is a narrow streaming seam so the
 * backend is swappable. Without OPENCHIME_S3 the blob directory is the store;
 * with it, the S3 store (SigV4) is, and the blob directory is its disk cache:
 * writes land there and are uploaded in the background, reads are served from
 * it and fetched into it (blobstore.cache.c).
 *
 * `key` is an opaque storage key the daemon assigns (never exposed on the wire).
 * All calls are thread-safe with respect to *distinct* keys (each transfer owns
 * its key); concurrent writers to the same key are not supported (and never
 * happen — a key is minted per upload). */

typedef struct ocd_blobstore ocd_blobstore;
typedef struct ocd_blob_writer ocd_blob_writer;
typedef struct ocd_blob_reader ocd_blob_reader;

/* Open the store: S3 when `s3` names an endpoint (config.h: all four values,
 * which the loader has checked), cached under `base_dir`; local disk under
 * `base_dir` otherwise. */
ocd_blobstore *ocd_blobstore_open(const char *base_dir, const ocd_s3_config *s3);
/* The S3 store alone, uncached: each call a request. For tools and the
 * backend's own tests; the daemon serves through ocd_blobstore_open. */
ocd_blobstore *ocd_blobstore_open_remote(const ocd_s3_config *s3);
/* The cached S3 store with its uploader not started, for a test: nothing is
 * sent to the store, nothing evicted and nothing swept until
 * ocd_blobstore_cache_step runs a pass on the caller's thread. Closed with
 * ocd_blobstore_close. NULL unless `s3` names an endpoint. */
ocd_blobstore *ocd_blobstore_open_stepped(const char *base_dir, const ocd_s3_config *s3);
/* Closing a cached store stops its uploader; what it had not sent stays
 * queued on disk for the next open. */
void ocd_blobstore_close(ocd_blobstore *bs);
/* Whether the store is local disk: what the storage-pressure policy measures
 * (netloop.c). With S3 the attachments are the store's, and the cache looks
 * after its own share of the disk. */
int ocd_blobstore_is_local(const ocd_blobstore *bs);

/* --- the cache in front of S3 (blobstore.cache.c) -------------------------------- */

/* The cache's share of the free space above the floor. */
#define OCD_BLOB_CACHE_SHARE_PCT 50

/* For each of `n` keys, whether a database row still names it: ref[i] 1 or 0.
 * 0, or -1 if it could not tell, and then nothing is deleted. Called on the
 * uploader's thread. */
typedef int (*ocd_blob_ref_fn)(void *ctx, const char *const *keys, size_t n, uint8_t *ref);

typedef struct {
    uint64_t floor_bytes;        /* free space the cache never takes: the pressure point */
    unsigned share_pct;          /* of the free space above it; 0: OCD_BLOB_CACHE_SHARE_PCT */
    /* The sweep: objects older than `sweep_age_ms` that `referenced` says no
     * row names are deleted from the store. Off unless both are set: only a
     * managed box with a store prefix sets them. */
    ocd_blob_ref_fn referenced;
    void          *ref_ctx;
    uint64_t       sweep_age_ms;
    /* Timing; 0 takes the default (2 s, 15 min, 1 min, 1 day). Tests shorten
     * them. */
    uint64_t retry_base_ms, retry_cap_ms, pass_ms, sweep_every_ms;
} ocd_blob_cache_policy;

typedef struct {
    uint64_t pending_count, pending_bytes;  /* in the directory, not yet in the store */
    uint64_t queued;                        /* queue entries, deletes included */
    uint64_t oldest_queued_ms;              /* when the oldest was queued; 0 none */
    uint64_t cached_bytes, budget_bytes;    /* the directory, and what it may hold */
    uint64_t hits, misses, evictions, uploaded, swept;
    uint32_t failures;                      /* in a row; 0 when the store answers */
    uint64_t next_try_ms;                   /* backing off until; 0 when not */
    uint64_t last_error_ms;
    char     last_error[160];
} ocd_blob_cache_stats;

/* Both no-ops on a store that is not cached. */
void ocd_blobstore_cache_policy(ocd_blobstore *bs, const ocd_blob_cache_policy *p);
/* For a store opened with ocd_blobstore_open_stepped: one pass of the uploader,
 * on the caller's thread, at `now` (wall ms, ocs_clock_wall_ms's reading):
 * what is queued is sent unless a failure before `now` says to wait, the
 * directory is brought within its budget and counted, and the store is swept
 * if it has not been swept within `sweep_every_ms` of `now`. A no-op on any
 * other store. */
void ocd_blobstore_cache_step(ocd_blobstore *bs, uint64_t now);
/* 0 with `out` filled for a cached store, -1 otherwise. */
int  ocd_blobstore_cache_stats(ocd_blobstore *bs, ocd_blob_cache_stats *out);

/* Streaming write: begin -> chunk* -> commit | abort. The bytes are staged and
 * only become visible under `key` on commit, so an aborted or crashed upload
 * leaves no half-written blob. `size_hint` is the expected total (0 if unknown);
 * the S3 backend needs it for the object Content-Length. */
ocd_blob_writer *ocd_blob_put_begin(ocd_blobstore *bs, const char *key, uint64_t size_hint);
int  ocd_blob_put_chunk(ocd_blob_writer *w, const void *data, size_t len); /* 0 ok, <0 err */
int  ocd_blob_put_commit(ocd_blob_writer *w);   /* fsync + publish; 0 ok, <0 err. Frees w. */
void ocd_blob_put_abort(ocd_blob_writer *w);    /* discard staged bytes. Frees w. */

/* A write held back from the store behind a cache (S3): staged and published
 * on disk as any, but not queued for the store until ocd_blob_release -- for
 * an upload whose content check has not answered (DLP.md), which must never
 * reach the store before it is allowed. With no room on disk to stage it, NULL
 * (it is never streamed straight to the store). On a store with no cache, the
 * same as ocd_blob_put_begin, and releasing does nothing. */
ocd_blob_writer *ocd_blob_put_begin_held(ocd_blobstore *bs, const char *key, uint64_t size_hint);
/* A held blob, committed, now queued for the store. 0, or -1. */
int ocd_blob_release(ocd_blobstore *bs, const char *key);

/* Streaming read. `*size_out` (if non-NULL) receives the total blob size.
 * NULL with errno ENOENT when there is no such blob; another errno when the
 * store could not be read. */
ocd_blob_reader *ocd_blob_get_begin(ocd_blobstore *bs, const char *key, uint64_t *size_out);
/* Fill up to `cap` bytes; returns bytes read (>0), 0 at EOF, <0 on error. */
/* A reader over `len` bytes already in memory (malloc'd, taken even when it fails):
 * what was made for one reader and is stored nowhere is sent as a blob is. */
ocd_blob_reader *ocd_blob_get_memory(uint8_t *data, size_t len);
long ocd_blob_get_chunk(ocd_blob_reader *r, void *buf, size_t cap);
void ocd_blob_get_close(ocd_blob_reader *r);

/* Remove a blob. Returns 0 on success or if it was already absent, <0 on error. */
int ocd_blob_delete(ocd_blobstore *bs, const char *key);


#endif /* OCD_BLOBSTORE_H */
