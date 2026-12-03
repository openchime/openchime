#ifndef OCD_BLOB_BACKEND_H
#define OCD_BLOB_BACKEND_H

#include <stddef.h>
#include <stdint.h>

/* Private backend interface behind the ocd_blobstore seam (ARCH-70). Each backend
 * (local filesystem, S3/MinIO) provides these; ocd_blobstore_open picks one by configuration
 * and every public ocd_blob_* call delegates through the selected vtable. `store`,
 * `w`, `r` are backend-private handles. */
typedef struct {
    void *(*open)(const char *base_dir, const void *backend_cfg);   /* fs: base_dir; s3: the ocd_s3_config. NULL on fail */
    void  (*close)(void *store);
    void *(*put_begin)(void *store, const char *key, uint64_t size_hint);
    int   (*put_chunk)(void *w, const void *data, size_t len);
    int   (*put_commit)(void *w);          /* publishes; frees w. 0 ok, <0 err */
    void  (*put_abort)(void *w);           /* discards; frees w */
    void *(*get_begin)(void *store, const char *key, uint64_t *size_out);
    long  (*get_chunk)(void *r, void *buf, size_t cap);
    void  (*get_close)(void *r);
    int   (*del)(void *store, const char *key);
} ocd_blob_backend;

/* The S3 backend (blob_backend.s3.c). The local filesystem's and the cache in
 * front of S3 are the blob store's own (blobstore.priv.h). */
extern const ocd_blob_backend ocd_blob_backend_s3;

/* One page of an S3 store's keys, each named without the store's prefix, with
 * its size and when it was last written; `fn` returns non-zero to stop early.
 * `token` continues a listing ("" or NULL: from the start), and `next` gets the
 * token for the page after this one, "" after the last. A store with no prefix
 * is never listed. 0, or -1 if the store could not be asked. Blocking. */
typedef int (*ocd_blob_list_fn)(void *ctx, const char *key, uint64_t size, uint64_t modified_ms);
int ocd_blob_s3_list(void *store, const char *token, ocd_blob_list_fn fn, void *ctx,
                    char *next, size_t next_cap);

/* An upload on a new connection, never a kept one: put_begin otherwise, for a
 * caller that cannot send the body twice (the cache, short of disk, streams a
 * client's upload straight through). A kept connection gone stale under the
 * body fails the upload with nothing to send again; a new one is not stale,
 * and what fails on it is reported as it is. */
void *ocd_blob_s3_put_begin_fresh(void *store, const char *key, uint64_t size_hint);

/* The S3 store's connections made in process instead of over the network,
 * for a test, in the test builds only: a peer that takes what the backend writes and answers it, on the
 * caller's thread. Once set, every S3 store opened after carries the requests
 * to a plaintext (http://) endpoint over connections `dial` makes; NULL puts
 * the network back. */
typedef struct {
    void *(*dial)(void *ctx);                                /* a new connection, or NULL */
    long  (*send)(void *conn, const void *buf, size_t len);  /* bytes taken (>0), or -1 */
    long  (*recv)(void *conn, void *buf, size_t cap);        /* bytes (>0), 0 closed, -1 error */
    int   (*readable)(void *conn);    /* 1: something waits to be read, or it is closed */
    void  (*close)(void *conn);
    void  *ctx;
} ocd_s3_dialer;
#ifdef OC_TEST_SEAMS
void ocd_blob_s3_seam_set_dialer(const ocd_s3_dialer *d);   /* the test builds only (OC_TEST_SEAMS) */
#endif

#endif /* OCD_BLOB_BACKEND_H */
