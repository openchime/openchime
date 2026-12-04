/* Tests for the attachment transfer worker pool (ARCH-69, libs/openchimed/src/ocd/xferpool.c).
 *
 * Uses the local-filesystem blob backend against a temp directory, so this is
 * hermetic -- the point is the pool's queues, not the storage backend (covered
 * by blob_s3.c). The pool has no workers here: each job runs on this
 * thread when the test steps it, as a worker would run it.
 *
 * The properties that matter:
 *   - a job waits for a worker, and its result comes back with the right handle
 *     and status, counted on the eventfd;
 *   - chunks submitted one-at-a-time per transfer land in order, byte-exact;
 *   - a fire-and-forget job (conn_id 0) is executed and freed, yielding no
 *     result — that is how an abandoned transfer gets cleaned up;
 *   - stopping the pool with jobs still queued releases their blob handles. */

#include "ocd/xferpool.h"
#include "check.h"
#include "testenv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>


/* Run what was submitted on this thread, as the pool's workers would, and
 * collect exactly one result. */
static ocd_xfer_job *await_result(ocd_xferpool *p) {
    ocd_xferpool_step(p);
    return ocd_xferpool_next_result(p);
}

static void fill_pattern(uint8_t *b, size_t n, uint32_t seed) {
    uint32_t x = seed;
    for (size_t i = 0; i < n; i++) { x = x * 1664525u + 1013904223u; b[i] = (uint8_t)(x >> 24); }
}

/* Write `nchunks` chunks through the pool, honoring the one-op-per-transfer
 * rule, then commit. Returns 0 on success. */
static int upload_via_pool(ocd_xferpool *p, const char *key,
                           const uint8_t *src, size_t total, size_t chunk) {
    ocd_xfer_job *j = ocd_xfer_job_new(OCD_XFER_OPEN_W, 1);
    if (!j) return -1;
    j->key = strdup(key);
    j->size_hint = total;
    ocd_xferpool_submit(p, j);
    j = await_result(p);
    if (!j || j->rc != 0 || !j->bw) { ocd_xfer_job_free(j); return -1; }

    ocd_blob_writer *bw = j->bw;
    ocd_xfer_job_free(j);

    for (size_t off = 0; off < total; off += chunk) {
        size_t n = (total - off < chunk) ? total - off : chunk;
        ocd_xfer_job *w = ocd_xfer_job_new(OCD_XFER_WRITE, 1);
        if (!w) return -1;
        w->bw = bw;
        w->data = malloc(n);
        if (!w->data) { ocd_xfer_job_free(w); return -1; }
        memcpy(w->data, src + off, n);
        w->len = n;
        ocd_xferpool_submit(p, w);
        w = await_result(p);                  /* one op in flight at a time */
        if (!w || w->rc != 0) { ocd_xfer_job_free(w); return -1; }
        ocd_xfer_job_free(w);
    }

    ocd_xfer_job *cm = ocd_xfer_job_new(OCD_XFER_COMMIT, 1);
    if (!cm) return -1;
    cm->bw = bw;
    ocd_xferpool_submit(p, cm);
    cm = await_result(p);
    int rc = (cm && cm->rc == 0) ? 0 : -1;
    ocd_xfer_job_free(cm);
    return rc;
}

/* Read a whole blob back through the pool into `out`. Returns bytes read. */
static size_t download_via_pool(ocd_xferpool *p, const char *key,
                                uint8_t *out, size_t cap, uint64_t *size_out) {
    ocd_xfer_job *j = ocd_xfer_job_new(OCD_XFER_OPEN_R, 1);
    if (!j) return 0;
    j->key = strdup(key);
    ocd_xferpool_submit(p, j);
    j = await_result(p);
    if (!j || j->rc != 0 || !j->br) { ocd_xfer_job_free(j); return 0; }
    ocd_blob_reader *br = j->br;
    if (size_out) *size_out = j->blob_size;
    ocd_xfer_job_free(j);

    size_t total = 0;
    for (;;) {
        ocd_xfer_job *rd = ocd_xfer_job_new(OCD_XFER_READ, 1);
        if (!rd) break;
        rd->br = br;
        rd->len = (cap - total) < 8192 ? (cap - total) : 8192;
        if (rd->len == 0) { ocd_xfer_job_free(rd); break; }
        rd->data = malloc(rd->len);
        if (!rd->data) { ocd_xfer_job_free(rd); break; }
        ocd_xferpool_submit(p, rd);
        rd = await_result(p);
        if (!rd || rd->rc != 0 || rd->len == 0) { ocd_xfer_job_free(rd); break; }
        memcpy(out + total, rd->data, rd->len);
        total += rd->len;
        ocd_xfer_job_free(rd);
        if (total >= cap) break;
    }

    ocd_xfer_job *cl = ocd_xfer_job_new(OCD_XFER_CLOSE, 1);
    if (cl) { cl->br = br; ocd_xferpool_submit(p, cl); ocd_xfer_job_free(await_result(p)); }
    return total;
}

static void test_xferpool_all(void) {

    char dir[512];   /* the store, in a directory of its own under $TMPDIR */
    CHECK(oc_test_mkdtemp("xferpool", dir, sizeof dir) == 0);
    ocd_blobstore *bs = ocd_blobstore_open(dir, NULL);
    CHECK(bs != NULL);
    if (!bs) { oc_test_rmtree(dir); return; }

    /* No workers: every job runs on this thread when the pool is stepped. */
    ocd_xferpool *p = ocd_xferpool_start(bs, 0);
    CHECK(p != NULL);
    if (!p) { ocd_blobstore_close(bs); oc_test_rmtree(dir); return; }
    CHECK(ocd_xferpool_eventfd(p) >= 0);

    /* --- a job waits for the step, and its result wakes the net loop -------- */
    {
        ocd_xfer_job *j = ocd_xfer_job_new(OCD_XFER_OPEN_R, 5);
        CHECK(j != NULL);
        if (j) {
            j->key = strdup("abc00000");
            ocd_xferpool_submit(p, j);
            CHECK(ocd_xferpool_next_result(p) == NULL);     /* not run yet */
            CHECK(ocd_xferpool_step(p) == 1);
            uint64_t woken = 0;
            CHECK(read(ocd_xferpool_eventfd(p), &woken, sizeof woken) == (ssize_t)sizeof woken && woken == 1);
            j = ocd_xferpool_next_result(p);
            /* The handle and status come back with the job: no such blob. */
            CHECK(j != NULL && j->conn_id == 5 && j->rc == OCD_XFER_GONE && j->br == NULL);
            ocd_xfer_job_free(j);
        }
    }

    /* --- ordering: many small chunks must land in submission order --------- */
    enum { N = 64 * 1024 };
    uint8_t *src = malloc(N), *got = malloc(N);
    CHECK(src && got);
    if (src && got) {
        fill_pattern(src, N, 7);
        CHECK(upload_via_pool(p, "abc00001", src, N, 1000) == 0);
        uint64_t size = 0;
        size_t n = download_via_pool(p, "abc00001", got, N, &size);
        CHECK(size == (uint64_t)N);
        CHECK(n == (size_t)N);
        CHECK(n == (size_t)N && memcmp(src, got, N) == 0);
    }
    free(src);
    free(got);

    /* --- fire-and-forget: conn_id 0 runs but yields no result -------------- */
    /* Jobs run in the order submitted: a job submitted after the abort is a
     * fence, and the abort has run before it, so a result it wrongly pushed
     * would be ahead of the fence's. */
    {
        ocd_xfer_job *j = ocd_xfer_job_new(OCD_XFER_OPEN_W, 1);
        CHECK(j != NULL);
        if (j) {
            j->key = strdup("ccc00001");
            j->size_hint = 4;
            ocd_xferpool_submit(p, j);
            j = await_result(p);
            CHECK(j != NULL && j->bw != NULL);
            if (j && j->bw) {
                /* Abandon it the way a closing connection would: hand the
                 * handle to a conn_id-0 abort and expect no completion back. */
                ocd_xfer_job *ab = ocd_xfer_job_new(OCD_XFER_ABORT, 0);
                CHECK(ab != NULL);
                if (ab) { ab->bw = j->bw; ocd_xferpool_submit(p, ab); }
            }
            ocd_xfer_job_free(j);
            ocd_xfer_job *fence = ocd_xfer_job_new(OCD_XFER_OPEN_R, 7);
            CHECK(fence != NULL);
            if (fence) {
                fence->key = strdup("ccc00001");
                ocd_xferpool_submit(p, fence);
                CHECK(ocd_xferpool_step(p) == 2);           /* the abort and the fence ran */
                ocd_xfer_job *first = ocd_xferpool_next_result(p);
                /* The positive: the fence came back. The negative: it came first. */
                CHECK(first != NULL && first->conn_id == 7);
                /* And, uncommitted then aborted, there was nothing to open. */
                CHECK(first != NULL && first->rc != 0 && first->br == NULL);
                ocd_xfer_job_free(first);
            }
            CHECK(ocd_xferpool_next_result(p) == NULL);
            /* The aborted upload left no object behind. */
            ocd_blob_reader *r = ocd_blob_get_begin(bs, "ccc00001", NULL);
            CHECK(r == NULL);
            if (r) ocd_blob_get_close(r);
        }
    }

    ocd_xferpool_stop(p);

    /* --- stopping with work still queued must not leak the handles --------- */
    {
        ocd_xferpool *p2 = ocd_xferpool_start(bs, 0);
        CHECK(p2 != NULL);
        if (p2) {
            /* Four run and are left uncollected, four are still queued at the
             * stop. Either way their writers must be released (ASan's leak
             * check is what enforces this). */
            for (int i = 0; i < 8; i++) {
                ocd_xfer_job *j = ocd_xfer_job_new(OCD_XFER_OPEN_W, 1);
                if (!j) continue;
                char k[32]; snprintf(k, sizeof k, "ddd0000%d", i);
                j->key = strdup(k);
                j->size_hint = 4;
                ocd_xferpool_submit(p2, j);
                if (i == 3) CHECK(ocd_xferpool_step(p2) == 4);
            }
            ocd_xferpool_stop(p2);
        }
    }

    ocd_blobstore_close(bs);
    oc_test_rmtree(dir);
}

int run_xferpool_tests(void) {
    printf("test_xferpool: a job run by the step, its result and wakeup, chunk ordering, "
           "fire-and-forget cleanup, stop-with-queued-jobs\n");
    test_xferpool_all();
    return failures;
}
