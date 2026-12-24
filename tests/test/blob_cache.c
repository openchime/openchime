/* The blob directory as a disk cache in front of S3 (libs/openchimed/src/ocd/blobstore.cache.c).
 *
 * A fake S3 store in memory, behind the S3 backend's dialer (s3peer.h), holds
 * any number of objects, lists them a page at a time, and fails every request
 * on command; the cache's uploader makes its passes on this thread when the
 * test steps it, on a held clock. So the whole life of a cached store runs
 * here with no network, no credentials, no thread and no wait: a write
 * accepted while the store is down and sent once it is back, retries that wait
 * longer each time, reads served from disk or fetched into it, a delete that
 * reaches the store late, eviction that never takes the only copy, the blobs
 * already on disk when a store is first given, writes that go straight to the
 * store when the disk is short, and the sweep of objects no row names. */

#include "ocs/clock.h"
#include "ocs/random.h"
#include "ocd/blobstore.h"
#include "check.h"
#include "s3peer.h"
#include "testenv.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* --- the fake S3 store ----------------------------------------------------- */

#define FK_MAX 64

typedef struct {
    char    key[300];          /* the full object name, prefix included */
    uint8_t *body;
    size_t  len;
    char    modified[40];      /* as a listing gives it */
    int     used;
} fk_obj;

typedef struct {
    s3peer peer;
    int fail;                  /* every request answers 503 */
    int page;                  /* keys per listing page */
    fk_obj obj[FK_MAX];
    unsigned puts, gets, dels, lists;
} fake;

static fake g_fk;

static fk_obj *fk_find(fake *f, const char *key) {
    for (int i = 0; i < FK_MAX; i++)
        if (f->obj[i].used && strcmp(f->obj[i].key, key) == 0) return &f->obj[i];
    return NULL;
}

/* Store `len` bytes under `key`, as a PUT or another writer would. */
static void fk_put(fake *f, const char *key, const void *body, size_t len, const char *modified) {
    fk_obj *o = fk_find(f, key);
    for (int i = 0; !o && i < FK_MAX; i++) if (!f->obj[i].used) o = &f->obj[i];
    if (!o) return;
    free(o->body);
    o->used = 1;
    snprintf(o->key, sizeof o->key, "%s", key);
    o->len = len;
    o->body = malloc(len ? len : 1);
    if (o->body && len) memcpy(o->body, body, len);
    snprintf(o->modified, sizeof o->modified, "%s", modified);
}

/* Put an object straight into the fake, as if another writer had. */
static void fk_seed(fake *f, const char *key, const char *body, const char *modified) {
    fk_put(f, key, body, strlen(body), modified);
}

static int fk_has(fake *f, const char *key) { return fk_find(f, key) != NULL; }

static int fk_body_is(fake *f, const char *key, const char *want) {
    fk_obj *o = fk_find(f, key);
    return o && o->len == strlen(want) && memcmp(o->body, want, o->len) == 0;
}

static void fk_set_fail(fake *f, int on) { f->fail = on; }

static unsigned fk_puts(fake *f) { return f->puts; }

/* %XX back to bytes, in place. */
static void url_decode(char *s) {
    char *o = s;
    for (char *p = s; *p; p++) {
        if (*p == '%' && p[1] && p[2]) {
            char h[3] = { p[1], p[2], 0 };
            *o++ = (char)strtol(h, NULL, 16);
            p += 2;
        } else *o++ = *p;
    }
    *o = '\0';
}

static void query_param(const char *q, const char *name, char *out, size_t cap) {
    out[0] = '\0';
    size_t nl = strlen(name);
    for (const char *p = q; p && *p; ) {
        if (strncmp(p, name, nl) == 0 && p[nl] == '=') {
            const char *v = p + nl + 1, *e = strchr(v, '&');
            size_t l = e ? (size_t)(e - v) : strlen(v);
            if (l >= cap) l = cap - 1;
            memcpy(out, v, l); out[l] = '\0';
            url_decode(out);
            return;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
}

static int by_key(const void *a, const void *b) {
    return strcmp((*(const fk_obj *const *)a)->key, (*(const fk_obj *const *)b)->key);
}

/* A page of the keys under `prefix`, in key order, continuing after the key a
 * token names -- as S3 does, so deleting what one page listed does not shift
 * the next. */
static void fk_list(fake *f, s3peer_conn *c, const char *query) {
    char prefix[300], token[300];
    query_param(query, "prefix", prefix, sizeof prefix);
    query_param(query, "continuation-token", token, sizeof token);
    fk_obj *sorted[FK_MAX];
    int n = 0;
    for (int i = 0; i < FK_MAX; i++)
        if (f->obj[i].used && strncmp(f->obj[i].key, prefix, strlen(prefix)) == 0) sorted[n++] = &f->obj[i];
    qsort(sorted, (size_t)n, sizeof sorted[0], by_key);
    size_t cap = 64 * 1024, len = 0;
    char *x = malloc(cap);
    if (!x) { s3peer_respond(c, "500 Internal Server Error", "Connection: close\r\n", NULL, 0); return; }
    len += (size_t)snprintf(x + len, cap - len, "<?xml version=\"1.0\"?><ListBucketResult>");
    int shown = 0, more = 0;
    const char *last = NULL;
    for (int i = 0; i < n; i++) {
        fk_obj *o = sorted[i];
        if (token[0] && strcmp(o->key, token) <= 0) continue;
        if (shown == f->page) { more = 1; break; }
        shown++;
        last = o->key;
        len += (size_t)snprintf(x + len, cap - len,
                                "<Contents><Key>%s</Key><LastModified>%s</LastModified><Size>%zu</Size></Contents>",
                                o->key, o->modified, o->len);
    }
    if (more && last) len += (size_t)snprintf(x + len, cap - len,
                                              "<IsTruncated>true</IsTruncated><NextContinuationToken>%s</NextContinuationToken>",
                                              last);
    else len += (size_t)snprintf(x + len, cap - len, "<IsTruncated>false</IsTruncated>");
    len += (size_t)snprintf(x + len, cap - len, "</ListBucketResult>");
    s3peer_respond(c, "200 OK", "Connection: close\r\n", x, len);
    free(x);
}

/* One request, answered, and the connection closed after it (s3peer.h). */
static int fk_serve(void *ctx, s3peer_conn *c, const char *method, const char *target,
                    const char *head, const uint8_t *body, size_t blen) {
    (void)head;
    fake *f = ctx;
    char path[2048];
    snprintf(path, sizeof path, "%s", target);
    char *q = strchr(path, '?');
    if (q) *q++ = '\0';
    /* /<bucket>/<key>: the key is everything after the bucket. */
    const char *slash = strchr(path + 1, '/');
    const char *key = slash ? slash + 1 : "";
    const char *close_hdr = "Connection: close\r\n";

    if (f->fail) {
        s3peer_respond(c, "503 Service Unavailable", close_hdr, NULL, 0);
    } else if (strcmp(method, "PUT") == 0) {
        fk_put(f, key, body, blen, "2099-01-01T00:00:00.000Z");
        f->puts++;
        s3peer_respond(c, "200 OK", close_hdr, NULL, 0);
    } else if (strcmp(method, "GET") == 0 && q && strstr(q, "list-type=2")) {
        f->lists++;
        fk_list(f, c, q);
    } else if (strcmp(method, "GET") == 0) {
        f->gets++;
        fk_obj *o = fk_find(f, key);
        if (!o) s3peer_respond(c, "404 Not Found", close_hdr, NULL, 0);
        else s3peer_respond(c, "200 OK", close_hdr, o->body, o->len);
    } else if (strcmp(method, "DELETE") == 0) {
        f->dels++;
        fk_obj *o = fk_find(f, key);
        if (o) { free(o->body); o->body = NULL; o->used = 0; }
        s3peer_respond(c, "204 No Content", close_hdr, NULL, 0);
    } else {
        s3peer_respond(c, "405 Method Not Allowed", close_hdr, NULL, 0);
    }
    return S3PEER_CLOSE;
}

static void fk_start(fake *f) {
    memset(f, 0, sizeof *f);
    f->page = 1000;
    s3peer_install(&f->peer, fk_serve, f);
}

static void fk_stop(fake *f) {
    s3peer_remove();
    for (int i = 0; i < FK_MAX; i++) free(f->obj[i].body);
    memset(f->obj, 0, sizeof f->obj);
}

/* --- helpers --------------------------------------------------------------- */

static ocd_s3_config g_cfg;

static void cfg_for(const fake *f, const char *prefix) {
    (void)f;
    memset(&g_cfg, 0, sizeof g_cfg);
    g_cfg.endpoint = "http://127.0.0.1:9000"; g_cfg.bucket = "bkt";
    g_cfg.access_key = "AKIDEXAMPLE"; g_cfg.secret_key = "SECRETEXAMPLEKEY"; g_cfg.region = "us-east-1";
    g_cfg.prefix = prefix;
}

/* The held clock: the cache's passes are made at it, and it moves only when a
 * test moves it. */
#define T0_WALL 1767225600000ull   /* 2026-01-01 */

static uint64_t now(void) { return ocs_clock_wall_ms(); }

/* One pass of the uploader, at the held clock's reading. */
static void step(ocd_blobstore *bs) { ocd_blobstore_cache_step(bs, now()); }

/* Short timing, so a retry is due within a small move of the clock. */
static ocd_blob_cache_policy quick(void) {
    ocd_blob_cache_policy p;
    memset(&p, 0, sizeof p);
    p.retry_base_ms = 10; p.retry_cap_ms = 80;
    return p;
}

static int put(ocd_blobstore *bs, const char *key, const char *body) {
    size_t n = strlen(body);
    ocd_blob_writer *w = ocd_blob_put_begin(bs, key, n);
    if (!w) return -1;
    if (ocd_blob_put_chunk(w, body, n) != 0) { ocd_blob_put_abort(w); return -1; }
    return ocd_blob_put_commit(w);
}

/* The blob's bytes as the store serves them; 1 when they are `want`. */
static int reads_as(ocd_blobstore *bs, const char *key, const char *want) {
    uint64_t size = 0;
    ocd_blob_reader *r = ocd_blob_get_begin(bs, key, &size);
    if (!r) return 0;
    char buf[1024];
    size_t got = 0;
    long n;
    while ((n = ocd_blob_get_chunk(r, buf + got, sizeof buf - got)) > 0) got += (size_t)n;
    ocd_blob_get_close(r);
    return size == strlen(want) && got == size && memcmp(buf, want, got) == 0;
}

static ocd_blob_cache_stats stats(ocd_blobstore *bs) {
    ocd_blob_cache_stats s;
    memset(&s, 0, sizeof s);
    ocd_blobstore_cache_stats(bs, &s);
    return s;
}

static int on_disk(const char *dir, const char *key) {
    char p[800];
    snprintf(p, sizeof p, "%s/%s", dir, key);
    return access(p, F_OK) == 0;
}

/* Nothing waiting for the store, by the figures the last pass counted. */
static int settled(ocd_blobstore *bs) {
    ocd_blob_cache_stats s = stats(bs);
    return s.queued == 0 && s.pending_count == 0;
}

/* The sweep's question, answered from a fixed list. */
static int refs_fixed(void *ctx, const char *const *keys, size_t n, uint8_t *ref) {
    const char *const *keep = ctx;
    for (size_t i = 0; i < n; i++) {
        ref[i] = 0;
        for (const char *const *k = keep; *k; k++) if (strcmp(*k, keys[i]) == 0) ref[i] = 1;
    }
    return 0;
}

/* --- the tests ------------------------------------------------------------- */

static void writes_survive_a_store_that_is_down(fake *f, const char *dir) {
    cfg_for(f, "ws");
    ocd_blobstore *bs = ocd_blobstore_open_stepped(dir, &g_cfg);
    CHECK(bs != NULL);
    if (!bs) return;
    CHECK(!ocd_blobstore_is_local(bs));
    ocd_blob_cache_policy p = quick();
    ocd_blobstore_cache_policy(bs, &p);

    ocs_random_seed_harness("blob cache");         /* what each wait is lengthened or shortened by, the same on every run */
    fk_set_fail(f, 1);
    /* Accepted at once, though the store is down, and readable from disk. */
    CHECK(put(bs, "a1", "first attachment") == 0);
    CHECK(on_disk(dir, "a1"));
    CHECK(reads_as(bs, "a1", "first attachment"));
    CHECK(!fk_has(f, "ws/a1"));
    /* The first try fails, and the next is not due at once. */
    step(bs);
    ocd_blob_cache_stats s = stats(bs);
    CHECK(s.pending_count == 1 && s.failures == 1);
    uint64_t wait1 = s.next_try_ms - now();
    CHECK_IS(wait1, 10);                            /* base x 1, a fifth either way: 8 to 12 */
    unsigned puts = fk_puts(f);
    step(bs);                                       /* backing off: the store is not asked */
    CHECK(stats(bs).failures == 1 && fk_puts(f) == puts);
    /* Due: tried again, failed again, and the wait is longer. */
    ocs_clock_advance(wait1);
    step(bs);
    s = stats(bs);
    CHECK(s.pending_count == 1 && s.failures == 2);
    uint64_t wait2 = s.next_try_ms - now();
    CHECK_IS(wait2, 45);                            /* base x 4, a fifth either way: 32 to 48 */
    CHECK(s.pending_bytes == strlen("first attachment"));
    CHECK(s.oldest_queued_ms > 0);
    CHECK(s.next_try_ms > 0);
    CHECK(s.last_error[0] != '\0');

    /* The store comes back: the queue drains on the next try. */
    fk_set_fail(f, 0);
    ocs_clock_advance(wait2);
    step(bs);
    ocs_random_seed_harness(NULL);
    CHECK(fk_has(f, "ws/a1") && settled(bs));
    CHECK(fk_body_is(f, "ws/a1", "first attachment"));
    s = stats(bs);
    CHECK(s.failures == 0 && s.next_try_ms == 0);
    CHECK(s.uploaded == 1);
    /* Still on disk: it is the cache now. */
    CHECK(on_disk(dir, "a1"));
    CHECK(reads_as(bs, "a1", "first attachment"));
    CHECK(stats(bs).hits == 2);

    /* A delete while the store is down reaches it once it is back. */
    fk_set_fail(f, 1);
    CHECK(ocd_blob_delete(bs, "a1") == 0);
    CHECK(!on_disk(dir, "a1"));
    CHECK(fk_has(f, "ws/a1"));
    step(bs);
    CHECK(fk_has(f, "ws/a1") && stats(bs).failures == 1 && stats(bs).queued == 1);
    fk_set_fail(f, 0);
    ocs_clock_advance(stats(bs).next_try_ms - now());
    step(bs);
    CHECK(!fk_has(f, "ws/a1") && settled(bs));
    ocd_blobstore_close(bs);
}

static void reads_fetch_into_the_directory(fake *f, const char *dir) {
    cfg_for(f, "ws");
    fk_seed(f, "ws/b1", "only in the store", "2026-01-01T00:00:00.000Z");
    ocd_blobstore *bs = ocd_blobstore_open_stepped(dir, &g_cfg);
    CHECK(bs != NULL);
    if (!bs) return;
    ocd_blob_cache_policy p = quick();
    ocd_blobstore_cache_policy(bs, &p);

    CHECK(!on_disk(dir, "b1"));
    CHECK(reads_as(bs, "b1", "only in the store"));
    CHECK(on_disk(dir, "b1"));
    CHECK(stats(bs).misses == 1);
    CHECK(reads_as(bs, "b1", "only in the store"));
    CHECK(stats(bs).hits == 1 && stats(bs).misses == 1);

    /* Gone from both: the caller is told it is gone, not that it failed. */
    errno = 0;
    CHECK(ocd_blob_get_begin(bs, "b404", NULL) == NULL);
    CHECK(errno == ENOENT);
    /* Unreachable is something else. */
    fk_set_fail(f, 1);
    errno = 0;
    CHECK(ocd_blob_get_begin(bs, "b405", NULL) == NULL);
    CHECK(errno != ENOENT && errno != 0);
    fk_set_fail(f, 0);
    ocd_blobstore_close(bs);
}

static void eviction_keeps_the_only_copy(fake *f, const char *dir) {
    cfg_for(f, "ws");
    ocd_blobstore *bs = ocd_blobstore_open_stepped(dir, &g_cfg);
    CHECK(bs != NULL);
    if (!bs) return;
    ocd_blob_cache_policy p = quick();
    ocd_blobstore_cache_policy(bs, &p);
    CHECK(put(bs, "c1", "sent one") == 0);
    CHECK(put(bs, "c2", "sent two") == 0);
    step(bs);
    CHECK(fk_has(f, "ws/c1") && fk_has(f, "ws/c2") && settled(bs));
    fk_set_fail(f, 1);
    CHECK(put(bs, "c3", "not sent yet") == 0);

    /* No room at all: the budget is nothing, and what the store has goes. */
    p.floor_bytes = UINT64_MAX / 4;
    ocd_blobstore_cache_policy(bs, &p);
    step(bs);
    CHECK(!on_disk(dir, "c1") && !on_disk(dir, "c2"));
    CHECK(stats(bs).evictions == 2);
    CHECK(stats(bs).budget_bytes == 0);
    /* What it does not have stays: it is the only copy. */
    CHECK(on_disk(dir, "c3"));
    CHECK(reads_as(bs, "c3", "not sent yet"));

    /* A read with no room to keep it streams from the store, uncached. */
    fk_set_fail(f, 0);
    CHECK(reads_as(bs, "c1", "sent one"));
    CHECK(!on_disk(dir, "c1"));
    ocs_clock_advance(stats(bs).next_try_ms - now());
    step(bs);
    CHECK(fk_has(f, "ws/c3") && settled(bs));

    /* A write with no room to stage it goes straight to the store. */
    unsigned before = fk_puts(f);
    CHECK(put(bs, "c4", "straight through") == 0);
    CHECK(fk_puts(f) == before + 1);
    CHECK(fk_body_is(f, "ws/c4", "straight through"));
    CHECK(!on_disk(dir, "c4"));
    ocd_blobstore_close(bs);
}

static void blobs_on_disk_are_adopted(fake *f, const char *dir) {
    /* A daemon that kept its attachments on disk... */
    ocd_blobstore *local = ocd_blobstore_open(dir, NULL);
    CHECK(local != NULL);
    if (!local) return;
    CHECK(put(local, "d1", "kept on disk before") == 0);
    CHECK(put(local, "d2", "and another") == 0);
    ocd_blobstore_close(local);

    /* ...is given a store: both go to it, on the uploader's pass, and stay. A
     * blob written the moment the store opens goes too, once, like the others. */
    cfg_for(f, "other");
    unsigned puts_before = fk_puts(f);
    ocd_blobstore *bs = ocd_blobstore_open_stepped(dir, &g_cfg);
    CHECK(bs != NULL);
    if (!bs) return;
    CHECK(put(bs, "d3", "written as it opened") == 0);
    ocd_blob_cache_policy p = quick();
    ocd_blobstore_cache_policy(bs, &p);
    step(bs);
    CHECK(fk_has(f, "other/d1") && fk_has(f, "other/d2") && fk_has(f, "other/d3") && settled(bs));
    CHECK(fk_body_is(f, "other/d1", "kept on disk before"));
    CHECK(on_disk(dir, "d1") && on_disk(dir, "d2"));
    CHECK(fk_puts(f) - puts_before == 3);
    ocd_blobstore_close(bs);

    /* The same store again: nothing is sent twice. */
    unsigned before = fk_puts(f);
    bs = ocd_blobstore_open_stepped(dir, &g_cfg);
    CHECK(bs != NULL);
    if (!bs) return;
    ocd_blobstore_cache_policy(bs, &p);
    step(bs);
    CHECK(settled(bs));
    CHECK(fk_puts(f) == before);
    ocd_blobstore_close(bs);
}

static void queue_outlives_a_restart(fake *f, const char *dir) {
    cfg_for(f, "ws");
    fk_set_fail(f, 1);
    ocd_blobstore *bs = ocd_blobstore_open_stepped(dir, &g_cfg);
    CHECK(bs != NULL);
    if (!bs) return;
    ocd_blob_cache_policy p = quick();
    ocd_blobstore_cache_policy(bs, &p);
    CHECK(put(bs, "e1", "written before the restart") == 0);
    step(bs);                                       /* the store is down: still queued */
    CHECK(stats(bs).pending_count == 1);
    ocd_blobstore_close(bs);

    fk_set_fail(f, 0);
    bs = ocd_blobstore_open_stepped(dir, &g_cfg);
    CHECK(bs != NULL);
    if (!bs) return;
    CHECK(stats(bs).pending_count == 1);            /* counted at open, before any pass */
    ocd_blobstore_cache_policy(bs, &p);
    step(bs);
    CHECK(fk_has(f, "ws/e1") && settled(bs));
    CHECK(fk_body_is(f, "ws/e1", "written before the restart"));
    ocd_blobstore_close(bs);
}

static void sweep_takes_what_no_row_names(fake *f, const char *dir) {
    cfg_for(f, "sw");
    f->page = 2;                                    /* several pages */
    fk_seed(f, "sw/aa01", "nobody names this", "2020-01-01T00:00:00.000Z");
    fk_seed(f, "sw/aa02", "a row names this", "2020-01-01T00:00:00.000Z");
    fk_seed(f, "sw/aa03", "nobody names this either", "2020-01-02T00:00:00.000Z");
    fk_seed(f, "sw/bb01", "too young to judge", "2099-01-01T00:00:00.000Z");
    fk_seed(f, "elsewhere/aa09", "not this store's", "2020-01-01T00:00:00.000Z");
    static const char *const keep[] = { "aa02", NULL };
    ocd_blobstore *bs = ocd_blobstore_open_stepped(dir, &g_cfg);
    CHECK(bs != NULL);
    if (!bs) return;
    ocd_blob_cache_policy p = quick();
    p.referenced = refs_fixed;
    p.ref_ctx = (void *)keep;
    p.sweep_age_ms = 24ull * 3600 * 1000;
    ocd_blobstore_cache_policy(bs, &p);
    step(bs);
    CHECK(!fk_has(f, "sw/aa01") && !fk_has(f, "sw/aa03"));
    CHECK(stats(bs).swept == 2);
    CHECK(fk_has(f, "sw/aa02"));
    CHECK(fk_has(f, "sw/bb01"));
    CHECK(fk_has(f, "elsewhere/aa09"));
    /* Once a day: a pass within the day lists nothing. */
    unsigned lists = f->lists;
    fk_seed(f, "sw/aa04", "nobody names this, written since", "2020-01-01T00:00:00.000Z");
    ocs_clock_advance(60ull * 1000);
    step(bs);
    CHECK(f->lists == lists && fk_has(f, "sw/aa04"));
    ocd_blobstore_close(bs);
    f->page = 1000;

    /* With no prefix there is no sweep: the bucket's root is not ours. */
    cfg_for(f, NULL);
    fk_seed(f, "cc01", "at the root", "2020-01-01T00:00:00.000Z");
    bs = ocd_blobstore_open_stepped(dir, &g_cfg);
    CHECK(bs != NULL);
    if (!bs) return;
    ocd_blobstore_cache_policy(bs, &p);
    step(bs);
    CHECK(settled(bs));
    step(bs);
    CHECK(settled(bs));
    CHECK(fk_has(f, "cc01"));
    CHECK(stats(bs).swept == 0);
    ocd_blobstore_close(bs);
}

static void test_blob_cache_all(void) {
    fake *f = &g_fk;
    fk_start(f);
    ocs_clock_hold(1000000, T0_WALL);
    const char *names[] = { "down", "reads", "evict", "adopt", "restart", "sweep" };
    void (*tests[])(fake *, const char *) = {
        writes_survive_a_store_that_is_down, reads_fetch_into_the_directory,
        eviction_keeps_the_only_copy, blobs_on_disk_are_adopted,
        queue_outlives_a_restart, sweep_takes_what_no_row_names,
    };
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        char dir[512];
        CHECK(oc_test_mkdtemp(names[i], dir, sizeof dir) == 0);
        tests[i](f, dir);
        oc_test_rmtree(dir);
    }
    ocs_clock_release();
    fk_stop(f);
}

int run_blob_cache_tests(void) {
    printf("test_blob_cache: the blob directory cached in front of a fake S3 store, its passes stepped: "
           "writes while it is down, retries, reads, deletes, eviction, adoption, the sweep\n");
    test_blob_cache_all();
    return failures;
}
