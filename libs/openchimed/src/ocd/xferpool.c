/* Attachment transfer worker pool (ARCH-69). See xferpool.h for the design and
 * the one-op-per-transfer ordering invariant the caller maintains. */

#include "ocd/xferpool.h"
#include "ocd/harness.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

struct ocd_xferpool {
    ocd_blobstore   *bs;             /* borrowed */
    pthread_t      *threads;
    int             nthreads;

    pthread_mutex_t mu;
    pthread_cond_t  cv;
    ocd_xfer_job    *in_head, *in_tail;    /* submitted, awaiting a worker */
    ocd_xfer_job    *out_head, *out_tail;  /* completed, awaiting the net thread */
    int             stopping;

    int             evfd;           /* counts pending results; net loop polls it */
};

/* --- jobs ----------------------------------------------------------------- */

ocd_xfer_job *ocd_xfer_job_new(ocd_xfer_op op, uint64_t conn_id) {
    ocd_xfer_job *j = calloc(1, sizeof *j);
    if (!j) return NULL;
    j->op = op;
    j->conn_id = conn_id;
    return j;
}

void ocd_xfer_job_free(ocd_xfer_job *j) {
    if (!j) return;
    free(j->key);
    free(j->data);
    if (j->sha) { mbedtls_sha256_free(j->sha); free(j->sha); }
    if (j->pv) {
        for (int i = 0; i < OCD_PREVIEW_RUNGS; i++) free(j->pv->keys[i]);
        free(j->pv);
    }
    free(j);
}

/* --- queues (both guarded by p->mu) --------------------------------------- */

static void q_push(ocd_xfer_job **head, ocd_xfer_job **tail, ocd_xfer_job *j) {
    j->next = NULL;
    if (*tail) (*tail)->next = j; else *head = j;
    *tail = j;
}

static ocd_xfer_job *q_pop(ocd_xfer_job **head, ocd_xfer_job **tail) {
    ocd_xfer_job *j = *head;
    if (!j) return NULL;
    *head = j->next;
    if (!*head) *tail = NULL;
    j->next = NULL;
    return j;
}

/* --- the work ------------------------------------------------------------- */

/* Store `len` bytes under `key`, whole. */
static int put_all(ocd_blobstore *bs, const char *key, const uint8_t *data, size_t len) {
    ocd_blob_writer *bw = ocd_blob_put_begin(bs, key, len);
    if (!bw) return -1;
    size_t off = 0;
    while (off < len) {
        size_t n = len - off < 1u << 20 ? len - off : 1u << 20;
        if (ocd_blob_put_chunk(bw, data + off, n) != 0) { ocd_blob_put_abort(bw); return -1; }
        off += n;
    }
    return ocd_blob_put_commit(bw);
}

/* The original a preview is made from, whole: malloc'd, or NULL with why in
 * pv->status, or j->rc where the store failed. The byte cap is before any read. */
static uint8_t *read_original(ocd_blobstore *bs, ocd_xfer_job *j, size_t *len) {
    ocd_xfer_preview *pv = j->pv;
    uint64_t size = 0;
    ocd_blob_reader *br = ocd_blob_get_begin(bs, j->key, &size);
    if (!br) { j->rc = -1; return NULL; }
    if (size > pv->lim.max_bytes) {
        ocd_blob_get_close(br);
        pv->status = OCD_PREVIEW_TOO_BIG;
        return NULL;
    }
    uint8_t *buf = malloc(size ? (size_t)size : 1);
    if (!buf) { ocd_blob_get_close(br); pv->status = OCD_PREVIEW_NO_MEMORY; return NULL; }
    size_t got = 0;
    while (got < size) {
        long n = ocd_blob_get_chunk(br, buf + got, (size_t)size - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    ocd_blob_get_close(br);
    if (got != size) { free(buf); j->rc = -1; return NULL; }
    *len = got;
    return buf;
}

/* An attachment's previews (ARCH-137): decode, resize and encode are CPU work
 * of the same kind as the blob I/O around them, which is why they run here and
 * never on the network loop. Whatever goes wrong, the outcome is only "no
 * preview": nothing half-stored is left behind. */
static void run_preview(ocd_blobstore *bs, ocd_xfer_job *j) {
    ocd_xfer_preview *pv = j->pv;
    j->rc = 0;
    if (!pv) { j->rc = -1; return; }
    pv->status = OCD_PREVIEW_MALFORMED;
    size_t got = 0;
    uint8_t *buf = read_original(bs, j, &got);
    if (!buf) return;

    ocd_preview_set set;
    pv->status = ocd_preview_make(buf, got, &pv->lim, &set);
    free(buf);
    pv->width = set.width;
    pv->height = set.height;
    if (pv->status != OCD_PREVIEW_MADE) return;
    int ok = 1;
    for (int i = 0; i < OCD_PREVIEW_RUNGS && ok; i++) {
        ok = pv->keys[i] && put_all(bs, pv->keys[i], set.rung[i].data, set.rung[i].len) == 0;
        pv->rung_w[i] = set.rung[i].width;
        pv->rung_h[i] = set.rung[i].height;
        pv->rung_size[i] = set.rung[i].len;
        pv->rung_mime[i] = set.rung[i].mime;
    }
    ocd_preview_set_free(&set);
    if (!ok) {
        for (int i = 0; i < OCD_PREVIEW_RUNGS; i++) if (pv->keys[i]) ocd_blob_delete(bs, pv->keys[i]);
        j->rc = -1;
        return;
    }
    pv->stored = 1;
}

static int page_unwanted(void *pv) { return ((ocd_xfer_preview *)pv)->stop; }

/* One page of a PDF, drawn for whoever asked and stored nowhere. */
static void run_page(ocd_blobstore *bs, ocd_xfer_job *j) {
    ocd_xfer_preview *pv = j->pv;
    size_t got = 0;
    j->rc = 0;
    if (!pv) { j->rc = -1; return; }
    if (pv->stop) { j->rc = OCD_XFER_GONE; return; }
    pv->lim.stop = page_unwanted;
    pv->lim.stop_ctx = pv;
    uint8_t *buf = read_original(bs, j, &got);
    if (!buf) { if (!j->rc) j->rc = OCD_XFER_GONE; return; }
    ocd_preview_rung r;
    pv->status = ocd_preview_page(buf, got, &pv->lim, pv->page, &r, &pv->pages);
    free(buf);
    if (pv->status != OCD_PREVIEW_MADE) { j->rc = OCD_XFER_GONE; return; }
    pv->rung_w[0] = r.width;
    pv->rung_h[0] = r.height;
    pv->rung_mime[0] = r.mime;
    j->blob_size = r.len;
    j->br = ocd_blob_get_memory(r.data, r.len);
    if (!j->br) j->rc = -1;
}

/* Run one job against the blob store. Called on a worker thread with no lock
 * held: the handle is reachable only through this job, and the caller's
 * one-op-per-transfer rule guarantees no other worker holds the same one. */
static void run_job(ocd_blobstore *bs, ocd_xfer_job *j) {
    switch (j->op) {
    case OCD_XFER_OPEN_W:
        j->bw = j->held ? ocd_blob_put_begin_held(bs, j->key, j->size_hint)
                        : ocd_blob_put_begin(bs, j->key, j->size_hint);
        j->rc = j->bw ? 0 : -1;
        break;
    case OCD_XFER_WRITE:
        j->rc = ocd_blob_put_chunk(j->bw, j->data, j->len);
        /* The digest covers exactly what was stored, in order: one write per
         * transfer is out at a time, and the context travels with it. */
        if (j->rc == 0 && j->sha && j->len) mbedtls_sha256_update(j->sha, j->data, j->len);
        break;
    case OCD_XFER_COMMIT:
        j->rc = ocd_blob_put_commit(j->bw);
        j->bw = NULL;                    /* commit frees the writer either way */
        break;
    case OCD_XFER_ABORT:
        ocd_blob_put_abort(j->bw);
        j->bw = NULL;
        j->rc = 0;
        break;
    case OCD_XFER_OPEN_R: {
        uint64_t size = 0;
        j->br = ocd_blob_get_begin(bs, j->key, &size);
        j->blob_size = size;
        j->rc = j->br ? 0 : errno == ENOENT ? OCD_XFER_GONE : -1;
        break;
    }
    case OCD_XFER_READ: {
        long n = ocd_blob_get_chunk(j->br, j->data, j->len);
        if (n < 0) { j->rc = -1; j->len = 0; }
        else       { j->rc = 0;  j->len = (size_t)n; }
        break;
    }
    case OCD_XFER_CLOSE:
        ocd_blob_get_close(j->br);
        j->br = NULL;
        j->rc = 0;
        break;
    case OCD_XFER_DELETE:
        /* Reclaiming bytes can be a network round trip against S3, which is why
         * it runs here rather than on the writer that decided to reclaim. */
        j->rc = ocd_blob_delete(bs, j->key);
        break;
    case OCD_XFER_PREVIEW:
        run_preview(bs, j);
        break;
    case OCD_XFER_PAGE:
        run_page(bs, j);
        break;
    case OCD_XFER_RELEASE:
        j->rc = ocd_blob_release(bs, j->key);
        break;
    case OCD_XFER_PUT:
        j->rc = put_all(bs, j->key, j->data, j->len);
        break;
    }
}

/* Run one job taken off the queue and hand its result back -- or, for a
 * fire-and-forget cleanup (abort/close for a connection that already went
 * away), which has nobody to hand it to, free it. */
static void do_job(ocd_xferpool *p, ocd_xfer_job *j) {
    run_job(p->bs, j);
    if (j->conn_id == 0 && j->op != OCD_XFER_PREVIEW && j->op != OCD_XFER_PUT) { ocd_xfer_job_free(j); OCD_HARNESS_WORK_END(); return; }
    pthread_mutex_lock(&p->mu);
    q_push(&p->out_head, &p->out_tail, j);
    pthread_mutex_unlock(&p->mu);
    uint64_t one = 1;
    ssize_t w = write(p->evfd, &one, sizeof one);   /* wake the net loop */
    (void)w;
}

static void *worker(void *arg) {
    ocd_xferpool *p = arg;
    for (;;) {
        pthread_mutex_lock(&p->mu);
        while (!p->in_head && !p->stopping)
            pthread_cond_wait(&p->cv, &p->mu);
        if (p->stopping && !p->in_head) { pthread_mutex_unlock(&p->mu); break; }
        ocd_xfer_job *j = q_pop(&p->in_head, &p->in_tail);
        pthread_mutex_unlock(&p->mu);
        if (!j) continue;
        do_job(p, j);
    }
    return NULL;
}

size_t ocd_xferpool_step(ocd_xferpool *p) {
    if (!p || p->nthreads) return 0;
    size_t done = 0;
    for (;;) {
        pthread_mutex_lock(&p->mu);
        ocd_xfer_job *j = q_pop(&p->in_head, &p->in_tail);
        pthread_mutex_unlock(&p->mu);
        if (!j) break;
        do_job(p, j);
        done++;
    }
    return done;
}

/* --- lifecycle ------------------------------------------------------------ */

ocd_xferpool *ocd_xferpool_start(ocd_blobstore *bs, int nthreads) {
    if (!bs || nthreads < 0) return NULL;
    ocd_xferpool *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->bs = bs;
    p->evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (p->evfd < 0) { free(p); return NULL; }
    if (pthread_mutex_init(&p->mu, NULL) != 0) { close(p->evfd); free(p); return NULL; }
    if (pthread_cond_init(&p->cv, NULL) != 0) {
        pthread_mutex_destroy(&p->mu); close(p->evfd); free(p); return NULL;
    }
    p->threads = calloc(nthreads ? (size_t)nthreads : 1, sizeof *p->threads);
    if (!p->threads) {
        pthread_cond_destroy(&p->cv); pthread_mutex_destroy(&p->mu);
        close(p->evfd); free(p); return NULL;
    }
    for (int i = 0; i < nthreads; i++) {
        if (pthread_create(&p->threads[i], NULL, worker, p) != 0) break;
        p->nthreads++;
    }
    if (nthreads > 0 && p->nthreads == 0) { ocd_xferpool_stop(p); return NULL; }
    return p;
}

/* Free a drained job, releasing its handle only if this op OWNS one. */
static void release_owned(ocd_xfer_job *j) {
    switch (j->op) {
    case OCD_XFER_OPEN_W: case OCD_XFER_OPEN_R:
    case OCD_XFER_COMMIT: case OCD_XFER_ABORT: case OCD_XFER_CLOSE: case OCD_XFER_PAGE:
        if (j->bw) ocd_blob_put_abort(j->bw);
        if (j->br) ocd_blob_get_close(j->br);
        break;
    case OCD_XFER_WRITE: case OCD_XFER_READ:
    case OCD_XFER_DELETE: case OCD_XFER_PREVIEW: case OCD_XFER_RELEASE: case OCD_XFER_PUT:
        break;                      /* holds no handle to release */
    }
    ocd_xfer_job_free(j);
}

void ocd_xferpool_stop(ocd_xferpool *p) {
    if (!p) return;
    pthread_mutex_lock(&p->mu);
    p->stopping = 1;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mu);
    for (int i = 0; i < p->nthreads; i++) pthread_join(p->threads[i], NULL);

    /* Drain whatever never ran or was never collected, releasing only the
     * handles these jobs actually OWN.
     *
     * WRITE and READ merely *borrow* the handle — the transfer still owns it and
     * may already have committed or closed it. Releasing those here is a double
     * free: a completed-but-uncollected WRITE whose transfer later committed
     * would abort a freed writer, and a WRITE queued alongside a real ABORT
     * would abort the same handle twice. Only the ops that take ownership
     * (an OPEN whose result was never collected, or a pending COMMIT / ABORT /
     * CLOSE) release anything. */
    ocd_xfer_job *j;
    while ((j = q_pop(&p->in_head, &p->in_tail)))  { release_owned(j); OCD_HARNESS_WORK_END(); }
    while ((j = q_pop(&p->out_head, &p->out_tail))) { release_owned(j); OCD_HARNESS_WORK_END(); }
    free(p->threads);
    pthread_cond_destroy(&p->cv);
    pthread_mutex_destroy(&p->mu);
    close(p->evfd);
    free(p);
}

int ocd_xferpool_eventfd(ocd_xferpool *p) { return p ? p->evfd : -1; }

void ocd_xferpool_submit(ocd_xferpool *p, ocd_xfer_job *j) {
    if (!p || !j) return;
    OCD_HARNESS_WORK_BEGIN();                /* until its result is taken (harness.h) */
    pthread_mutex_lock(&p->mu);
    q_push(&p->in_head, &p->in_tail, j);
    pthread_cond_signal(&p->cv);
    pthread_mutex_unlock(&p->mu);
}

/* Does not touch the eventfd. The net loop drains that counter once per wakeup
 * and then calls this until it returns NULL — the same pattern it already uses
 * for DB results. Reading the eventfd here would be wrong: a non-semaphore
 * eventfd returns the whole accumulated count and resets it, so consuming it on
 * the first result would silently swallow the wakeup for the rest. */
ocd_xfer_job *ocd_xferpool_next_result(ocd_xferpool *p) {
    if (!p) return NULL;
    pthread_mutex_lock(&p->mu);
    ocd_xfer_job *j = q_pop(&p->out_head, &p->out_tail);
    pthread_mutex_unlock(&p->mu);
    if (j) OCD_HARNESS_WORK_END();
    return j;
}
