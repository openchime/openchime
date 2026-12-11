/* What the blob store's two sources share: the local filesystem backend and
 * the key check (blobstore.c), and the cache in front of an S3 backend
 * (blobstore.cache.c), as blobstore.c dispatches to it. blobstore.h is the
 * store's API. */
#ifndef OCD_BLOBSTORE_PRIV_H
#define OCD_BLOBSTORE_PRIV_H

#include <stdint.h>

#include "ocd/blobstore.h"
#include "ocd/blob_backend.h"

/* A key a backend accepts: letters and digits of hex, '-' and '_'. Anything
 * with a '.' is the backends' own staging and never a blob. */
int ocd_blob_key_ok(const char *key);

extern const ocd_blob_backend ocd_blob_backend_fs;
extern const ocd_blob_backend ocd_blob_backend_cache;

void *ocd_blob_cache_open(const char *base_dir, const ocd_s3_config *s3, int threaded);
void  ocd_blob_cache_step(void *store, uint64_t now);
void  ocd_blob_cache_set_policy(void *store, const ocd_blob_cache_policy *p);
void  ocd_blob_cache_get_stats(void *store, ocd_blob_cache_stats *out);
/* The cache's held writes (ocd_blob_put_begin_held): staged on disk or refused,
 * never streamed straight through; published unqueued until released. */
void *ocd_blob_cache_put_begin_held(void *store, const char *key, uint64_t size_hint);
int   ocd_blob_cache_release(void *store, const char *key);


#endif /* OCD_BLOBSTORE_PRIV_H */
