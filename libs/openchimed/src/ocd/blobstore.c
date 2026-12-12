/* ocd_blobstore seam (ARCH-70): a thin dispatcher over a backend vtable, plus the
 * local-filesystem backend. Each blob is a file `<base>/<key>`; writes stage to
 * `<base>/<key>.tmp` and atomically rename into place on commit, so a reader
 * never sees a partial blob and an aborted upload leaves nothing behind. The
 * S3/MinIO backend (blob_backend.s3.c) implements the same vtable; with OPENCHIME_S3
 * (config.h) the daemon uses it through the cache (blobstore.cache.c), which keeps
 * the local backend's directory in front of it. */

#include "ocd/blobstore.h"
#include "ocd/blob_backend.h"
#include "ocd/blobstore.priv.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* --- Public handles: a backend vtable + its private handle ----------------- */

struct ocd_blobstore   { const ocd_blob_backend *be; void *store; };
struct ocd_blob_writer { const ocd_blob_backend *be; void *w; };
struct ocd_blob_reader { const ocd_blob_backend *be; void *r; uint8_t *mem; size_t len, at; };     /* `mem`: no backend, these bytes */

/* --- Local filesystem backend --------------------------------------------- */

typedef struct { char base[1024]; } fs_store;

typedef struct {
    FILE *fp;
    char tmp_path[1200];
    char final_path[1200];
} fs_writer;

typedef struct { FILE *fp; } fs_reader;

/* Reject a key that could escape the base directory. Keys are daemon-minted
 * (random hex), so this is defense-in-depth, not the primary guard. */
int ocd_blob_key_ok(const char *key) {
    if (!key || !*key) return 0;
    for (const char *p = key; *p; p++) {
        char c = *p;
        int alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                    (c >= 'A' && c <= 'F');
        if (!(alnum || c == '-' || c == '_')) return 0;
    }
    return 1;
}

static void *fs_open(const char *base_dir, const void *unused) {
    (void)unused;
    if (!base_dir || !*base_dir) return NULL;
    if (mkdir(base_dir, 0700) != 0 && errno != EEXIST) return NULL;
    /* Already there: it must be a directory. A file of that name would open
     * and then fail every upload, where the start should have said so. */
    struct stat sb;
    if (stat(base_dir, &sb) != 0 || !S_ISDIR(sb.st_mode)) return NULL;
    fs_store *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    size_t n = strlen(base_dir);
    if (n >= sizeof s->base) { free(s); return NULL; }
    memcpy(s->base, base_dir, n + 1);
    return s;
}

static void fs_close(void *store) { free(store); }

static void *fs_put_begin(void *store, const char *key, uint64_t size_hint) {
    (void)size_hint;
    fs_store *s = store;
    if (!s || !ocd_blob_key_ok(key)) return NULL;
    fs_writer *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    if (snprintf(w->final_path, sizeof w->final_path, "%s/%s", s->base, key)
            >= (int)sizeof w->final_path ||
        snprintf(w->tmp_path, sizeof w->tmp_path, "%s/%s.tmp", s->base, key)
            >= (int)sizeof w->tmp_path) {
        free(w);
        return NULL;
    }
    w->fp = fopen(w->tmp_path, "wb");
    if (!w->fp) { free(w); return NULL; }
    return w;
}

static int fs_put_chunk(void *wv, const void *data, size_t len) {
    fs_writer *w = wv;
    if (!w || !w->fp) return -1;
    if (len == 0) return 0;
    if (fwrite(data, 1, len, w->fp) != len) return -1;
    return 0;
}

static int fs_put_commit(void *wv) {
    fs_writer *w = wv;
    int rc = -1;
    if (!w || !w->fp) goto done;
    if (fflush(w->fp) != 0) goto done;
    if (fsync(fileno(w->fp)) != 0) goto done;
    if (fclose(w->fp) != 0) { w->fp = NULL; goto done; }
    w->fp = NULL;
    if (rename(w->tmp_path, w->final_path) != 0) goto done;
    rc = 0;
done:
    if (w) {
        if (w->fp) fclose(w->fp);
        if (rc != 0) unlink(w->tmp_path);
        free(w);
    }
    return rc;
}

static void fs_put_abort(void *wv) {
    fs_writer *w = wv;
    if (!w) return;
    if (w->fp) fclose(w->fp);
    unlink(w->tmp_path);
    free(w);
}

static void *fs_get_begin(void *store, const char *key, uint64_t *size_out) {
    fs_store *s = store;
    if (!s || !ocd_blob_key_ok(key)) return NULL;
    char path[1200];
    if (snprintf(path, sizeof path, "%s/%s", s->base, key) >= (int)sizeof path)
        return NULL;
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (size_out) {
        struct stat st;
        if (fstat(fileno(fp), &st) != 0) { fclose(fp); return NULL; }
        *size_out = (uint64_t)st.st_size;
    }
    fs_reader *r = calloc(1, sizeof *r);
    if (!r) { fclose(fp); return NULL; }
    r->fp = fp;
    return r;
}

static long fs_get_chunk(void *rv, void *buf, size_t cap) {
    fs_reader *r = rv;
    if (!r || !r->fp) return -1;
    size_t n = fread(buf, 1, cap, r->fp);
    if (n == 0 && ferror(r->fp)) return -1;
    return (long)n;
}

static void fs_get_close(void *rv) {
    fs_reader *r = rv;
    if (!r) return;
    if (r->fp) fclose(r->fp);
    free(r);
}

static int fs_del(void *store, const char *key) {
    fs_store *s = store;
    if (!s || !ocd_blob_key_ok(key)) return -1;
    char path[1200];
    if (snprintf(path, sizeof path, "%s/%s", s->base, key) >= (int)sizeof path)
        return -1;
    if (unlink(path) != 0 && errno != ENOENT) return -1;
    return 0;
}

const ocd_blob_backend ocd_blob_backend_fs = {
    fs_open, fs_close, fs_put_begin, fs_put_chunk, fs_put_commit, fs_put_abort,
    fs_get_begin, fs_get_chunk, fs_get_close, fs_del,
};

/* --- Public dispatch ------------------------------------------------------- */

static ocd_blobstore *open_with(const ocd_blob_backend *be, const char *base_dir,
                               const ocd_s3_config *s3) {
    void *store = be->open(base_dir, s3);
    if (!store) return NULL;
    ocd_blobstore *bs = calloc(1, sizeof *bs);
    if (!bs) { be->close(store); return NULL; }
    bs->be = be;
    bs->store = store;
    return bs;
}

/* Selection is by configuration, not a mode flag (ARCH-70): an operator who
 * supplies the four S3 values gets the S3 store with the blob directory as its
 * cache, one who supplies none gets local disk; a partial set never reaches
 * here (config.c refuses it). */
ocd_blobstore *ocd_blobstore_open(const char *base_dir, const ocd_s3_config *s3) {
    int use_s3 = s3 && s3->endpoint && *s3->endpoint;
    fprintf(stderr, "openchimed: blob storage = %s\n",
            use_s3 ? "s3 (operator-supplied endpoint), cached on local disk" : "local disk");
    return open_with(use_s3 ? &ocd_blob_backend_cache : &ocd_blob_backend_fs, base_dir, s3);
}

ocd_blobstore *ocd_blobstore_open_stepped(const char *base_dir, const ocd_s3_config *s3) {
    if (!s3 || !s3->endpoint || !*s3->endpoint) return NULL;
    void *store = ocd_blob_cache_open(base_dir, s3, 0);
    if (!store) return NULL;
    ocd_blobstore *bs = calloc(1, sizeof *bs);
    if (!bs) { ocd_blob_backend_cache.close(store); return NULL; }
    bs->be = &ocd_blob_backend_cache;
    bs->store = store;
    return bs;
}

ocd_blobstore *ocd_blobstore_open_remote(const ocd_s3_config *s3) {
    if (!s3 || !s3->endpoint || !*s3->endpoint) return NULL;
    return open_with(&ocd_blob_backend_s3, NULL, s3);
}

void ocd_blobstore_cache_policy(ocd_blobstore *bs, const ocd_blob_cache_policy *p) {
    if (bs && bs->be == &ocd_blob_backend_cache) ocd_blob_cache_set_policy(bs->store, p);
}

void ocd_blobstore_cache_step(ocd_blobstore *bs, uint64_t now) {
    if (bs && bs->be == &ocd_blob_backend_cache) ocd_blob_cache_step(bs->store, now);
}

int ocd_blobstore_cache_stats(ocd_blobstore *bs, ocd_blob_cache_stats *out) {
    if (!bs || bs->be != &ocd_blob_backend_cache || !out) return -1;
    ocd_blob_cache_get_stats(bs->store, out);
    return 0;
}

int ocd_blobstore_is_local(const ocd_blobstore *bs) { return bs && bs->be == &ocd_blob_backend_fs; }

void ocd_blobstore_close(ocd_blobstore *bs) {
    if (!bs) return;
    bs->be->close(bs->store);
    free(bs);
}

ocd_blob_writer *ocd_blob_put_begin(ocd_blobstore *bs, const char *key, uint64_t size_hint) {
    if (!bs) return NULL;
    void *w = bs->be->put_begin(bs->store, key, size_hint);
    if (!w) return NULL;
    ocd_blob_writer *pw = calloc(1, sizeof *pw);
    if (!pw) { bs->be->put_abort(w); return NULL; }
    pw->be = bs->be;
    pw->w = w;
    return pw;
}

ocd_blob_writer *ocd_blob_put_begin_held(ocd_blobstore *bs, const char *key, uint64_t size_hint) {
    if (!bs) return NULL;
    if (bs->be != &ocd_blob_backend_cache) return ocd_blob_put_begin(bs, key, size_hint);
    void *w = ocd_blob_cache_put_begin_held(bs->store, key, size_hint);
    if (!w) return NULL;
    ocd_blob_writer *pw = calloc(1, sizeof *pw);
    if (!pw) { bs->be->put_abort(w); return NULL; }
    pw->be = bs->be;
    pw->w = w;
    return pw;
}

int ocd_blob_release(ocd_blobstore *bs, const char *key) {
    if (!bs) return -1;
    if (bs->be != &ocd_blob_backend_cache) return 0;
    return ocd_blob_cache_release(bs->store, key);
}

int ocd_blob_put_chunk(ocd_blob_writer *w, const void *data, size_t len) {
    return (w && w->be) ? w->be->put_chunk(w->w, data, len) : -1;
}

int ocd_blob_put_commit(ocd_blob_writer *w) {
    if (!w) return -1;
    int rc = w->be->put_commit(w->w);
    free(w);
    return rc;
}

void ocd_blob_put_abort(ocd_blob_writer *w) {
    if (!w) return;
    w->be->put_abort(w->w);
    free(w);
}

ocd_blob_reader *ocd_blob_get_begin(ocd_blobstore *bs, const char *key, uint64_t *size_out) {
    if (!bs) return NULL;
    void *r = bs->be->get_begin(bs->store, key, size_out);
    if (!r) return NULL;
    ocd_blob_reader *pr = calloc(1, sizeof *pr);
    if (!pr) { bs->be->get_close(r); return NULL; }
    pr->be = bs->be;
    pr->r = r;
    return pr;
}

ocd_blob_reader *ocd_blob_get_memory(uint8_t *data, size_t len) {
    ocd_blob_reader *r = data ? calloc(1, sizeof *r) : NULL;
    if (!r) { free(data); return NULL; }
    r->mem = data;
    r->len = len;
    return r;
}

long ocd_blob_get_chunk(ocd_blob_reader *r, void *buf, size_t cap) {
    if (r && r->mem) {
        size_t n = r->len - r->at < cap ? r->len - r->at : cap;
        memcpy(buf, r->mem + r->at, n);
        r->at += n;
        return (long)n;
    }
    return (r && r->be) ? r->be->get_chunk(r->r, buf, cap) : -1;
}

void ocd_blob_get_close(ocd_blob_reader *r) {
    if (!r) return;
    if (r->mem) free(r->mem); else r->be->get_close(r->r);
    free(r);
}

int ocd_blob_delete(ocd_blobstore *bs, const char *key) {
    return (bs && bs->be) ? bs->be->del(bs->store, key) : -1;
}
