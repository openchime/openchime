/* The export worker (export_worker.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ocs/clock.h"
#include "ocd/activity.h"
#include "ocd/export_worker.h"
#include "ocd/harness.h"
#include "ocd/heavy_budget.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define TMP_PREFIX "export-"
#define TMP_SUFFIX ".part"
/* How often a waiting worker looks at the gate again. */
#define GATE_POLL_MS 50
/* The worker thread's niceness: below the net loop, which serves people. */
#define WORKER_NICE 10

typedef struct req { uint64_t req_id, user_id; struct req *next; } req;

typedef struct job {
    uint64_t    attachment_id;
    char       *src_key;
    uint64_t    src_size;
    req        *reqs;           /* every request waiting on this export */
    size_t      n_reqs;
    struct job *next;
    uint32_t    width, height;
    ocd_heavy_ask ask;          /* its memory (heavy_budget.h) */
    int         told;           /* its requests were told it waits */
} job;

typedef struct result_node {
    ocd_export_result    r;
    struct result_node *next;
} result_node;

struct ocd_export_worker {
    const ocd_export_codecs *codecs;     /* borrowed */
    ocd_blobstore           *bs;         /* borrowed */
    char                   *tmp_dir;
    ocd_export_gate_fn       gate;
    void                   *gate_ctx;
    pthread_t               thread;
    int                     threaded;   /* 1: the thread runs the work; 0: ocd_export_worker_step does */

    pthread_mutex_t         mu;
    pthread_cond_t          cv;         /* on CLOCK_MONOTONIC */
    job                    *in_head, *in_tail;
    size_t                  queued;
    job                    *running;    /* the export in progress, which requests may join */
    result_node            *out_head, *out_tail;
    volatile int            stopping;
    uint64_t                started;
    uint64_t                seq;        /* names temporary files */
    int                     mem_wait;   /* under mu: the next export waits for memory */

    int                     evfd;
};

static uint64_t fnv64(const char *s) {
    uint64_t h = 1469598103934665603ull;
    while (*s) { h ^= (uint8_t)*s++; h *= 1099511628211ull; }
    return h;
}

void ocd_export_copy_key(const ocd_export_codecs *codecs, uint64_t attachment_id, char *key, size_t cap) {
    snprintf(key, cap, "%016llx_%016llx", (unsigned long long)attachment_id,
             (unsigned long long)fnv64(codecs && codecs->version ? codecs->version : ""));
}

static void free_job(job *j) {
    if (!j) return;
    ocd_activity_end(OCD_BUSY_EXPORTS);                 /* every job freed here was queued */
    ocd_heavy_release(ocd_heavy_global(), &j->ask);   /* every path: done with its memory */
    for (req *r = j->reqs, *n; r; r = n) { n = r->next; free(r); }
    free(j->src_key);
    free(j);
}

/* Requests `user_id` has queued or running, under mu. */
static size_t user_load(ocd_export_worker *w, uint64_t user_id) {
    size_t n = 0;
    for (job *j = w->running; j; j = NULL)
        for (req *r = j->reqs; r; r = r->next) n += r->user_id == user_id;
    for (job *j = w->in_head; j; j = j->next)
        for (req *r = j->reqs; r; r = r->next) n += r->user_id == user_id;
    return n;
}

/* ---- the source, from the blob store ----------------------------------------------- */

static long blob_read(void *ctx, void *buf, size_t cap) { return ocd_blob_get_chunk(ctx, buf, cap); }

/* The finished file into the blob store, in chunks as uploads go, so the S3
 * backend streams it rather than holding it. 0, or -1. */
static int store_file(ocd_blobstore *bs, const char *path, const char *key, uint64_t size) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    ocd_blob_writer *bw = ocd_blob_put_begin(bs, key, size);
    int ok = bw != NULL;
    uint8_t buf[65536];
    size_t n;
    while (ok && (n = fread(buf, 1, sizeof buf, f)) > 0)
        if (ocd_blob_put_chunk(bw, buf, n) != 0) ok = 0;
    if (ferror(f)) ok = 0;
    fclose(f);
    if (bw && !ok) ocd_blob_put_abort(bw);
    else if (bw && ocd_blob_put_commit(bw) != 0) ok = 0;
    return ok ? 0 : -1;
}

static void run_one(ocd_export_worker *w, job *j, ocd_export_result *r, uint64_t seq) {
    char path[4096];
    snprintf(path, sizeof path, "%s/" TMP_PREFIX "%016llx-%llu" TMP_SUFFIX, w->tmp_dir,
             (unsigned long long)j->attachment_id, (unsigned long long)seq);
    uint64_t size = 0;
    ocd_blob_reader *rd = ocd_blob_get_begin(w->bs, j->src_key, &size);
    if (!rd) {
        r->status = OCD_EXPORT_FAILED;
        snprintf(r->reason, sizeof r->reason, "the video's bytes could not be opened");
        return;
    }
    char err[200] = "";
    struct timespec t0, t1, t2;
    ocs_clock_real_ts(&t0);
    r->status = ocd_export_render(w->codecs, blob_read, rd, size ? size : j->src_size, path, &w->stopping,
                                 &r->bytes, &r->duration_ms, err, sizeof err);
    ocd_blob_get_close(rd);
    ocs_clock_real_ts(&t1);
    if (r->status == OCD_EXPORT_OK) {
        ocd_export_copy_key(w->codecs, j->attachment_id, r->key, sizeof r->key);
        if (store_file(w->bs, path, r->key, r->bytes) != 0) {
            r->status = OCD_EXPORT_FAILED;
            r->key[0] = '\0';
            snprintf(r->reason, sizeof r->reason, "storing the copy failed");
        }
    } else {
        snprintf(r->reason, sizeof r->reason, "%.150s", err);
    }
    unlink(path);                                          /* whatever happened: no file stays */
    ocs_clock_real_ts(&t2);
    if (r->status == OCD_EXPORT_OK) {
        double ms_x = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
        double ms_s = (double)(t2.tv_sec - t1.tv_sec) * 1000.0 + (double)(t2.tv_nsec - t1.tv_nsec) / 1e6;
        fprintf(stderr, "export: %u ms of video into %llu bytes in %.0f ms, stored in %.0f ms\n",
                r->duration_ms, (unsigned long long)r->bytes, ms_x, ms_s);
    }
}

static void post(ocd_export_worker *w, result_node *n) {
    pthread_mutex_lock(&w->mu);
    n->next = NULL;
    if (w->out_tail) w->out_tail->next = n; else w->out_head = n;
    w->out_tail = n;
    pthread_mutex_unlock(&w->mu);
    uint64_t one = 1;
    ssize_t rc = write(w->evfd, &one, sizeof one);         /* wake the net loop */
    (void)rc;
}

static void wait_ms(ocd_export_worker *w, unsigned ms) {
    ocs_clock_wait_until(&w->cv, &w->mu, CLOCK_MONOTONIC, ocs_clock_mono_ms() + ms);
}

/* The oldest export waiting, taken off the queue and made the running one;
 * the caller holds mu and has seen the queue is not empty. Its sequence
 * number names its temporary file. */
static job *take(ocd_export_worker *w, uint64_t *seq) {
    job *j = w->in_head;
    w->in_head = j->next;
    if (!w->in_head) w->in_tail = NULL;
    w->queued--;
    j->next = NULL;
    w->running = j;
    w->started++;
    *seq = ++w->seq;
    return j;
}

static uint64_t estimate(const job *j) {
    return ocd_heavy_est_export(j->width ? j->width : 1920, j->height ? j->height : 1080);
}

/* Under mu: a QUEUED notice to the requests of `j`, once, onto the results;
 * 1 when one was added (the caller wakes the net loop once the lock is let go).
 * A request that joins it later is told by the net loop, which remembers. */
static int queue_told_locked(ocd_export_worker *w, job *j) {
    if (j->told) return 0;
    result_node *n = calloc(1, sizeof *n);
    if (!n) return 0;
    j->told = 1;
    n->r.attachment_id = j->attachment_id;
    n->r.status = OCD_EXPORT_QUEUED;
    n->r.req_ids = malloc((j->n_reqs ? j->n_reqs : 1) * sizeof *n->r.req_ids);
    for (req *r = j->reqs; n->r.req_ids && r; r = r->next) n->r.req_ids[n->r.n_req++] = r->req_id;
    OCD_HARNESS_WORK_BEGIN();                /* until it is taken, as a result is */
    if (w->out_tail) w->out_tail->next = n; else w->out_head = n;
    w->out_tail = n;
    return 1;
}

static void wake_net(ocd_export_worker *w) {
    uint64_t one = 1;
    ssize_t rc = write(w->evfd, &one, sizeof one);
    (void)rc;
}

/* The next export waits for memory (`j`, taken or at the head), or no longer
 * does: waiting, its requests and every export queued behind it are told, as
 * is a new one meanwhile (ocd_export_worker_submit). */
static void set_mem_wait(ocd_export_worker *w, job *j, int waiting) {
    int told = 0;
    pthread_mutex_lock(&w->mu);
    w->mem_wait = waiting;
    if (waiting) {
        if (j) told |= queue_told_locked(w, j);
        for (job *q = w->in_head; q; q = q->next) told |= queue_told_locked(w, q);
    }
    pthread_mutex_unlock(&w->mu);
    if (told) wake_net(w);
}

static int quit(void *ctx) { return ((ocd_export_worker *)ctx)->stopping; }

/* Make the copy `take` handed out and post its result, to every request that
 * joined it. */
static void export_one(ocd_export_worker *w, job *j, uint64_t seq) {
    result_node *n = calloc(1, sizeof *n);
    if (n) {
        n->r.attachment_id = j->attachment_id;
        run_one(w, j, &n->r, seq);
    }

    pthread_mutex_lock(&w->mu);
    w->running = NULL;
    /* Everyone who joined while it ran is answered by it too. */
    if (n) {
        n->r.req_ids = malloc((j->n_reqs ? j->n_reqs : 1) * sizeof *n->r.req_ids);
        for (req *r = j->reqs; n->r.req_ids && r; r = r->next) n->r.req_ids[n->r.n_req++] = r->req_id;
    }
    pthread_mutex_unlock(&w->mu);
    free_job(j);
    if (n && w->stopping) { ocd_export_result_free(&n->r); free(n); OCD_HARNESS_WORK_END(); return; }
    if (n) post(w, n);
    else OCD_HARNESS_WORK_END();
}

static void *run(void *arg) {
    ocd_export_worker *w = arg;
    /* This thread alone, below everything else the daemon does. */
    if (setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), WORKER_NICE) != 0)
        fprintf(stderr, "export: could not lower the worker's priority: %s\n", strerror(errno));
    for (;;) {
        pthread_mutex_lock(&w->mu);
        for (;;) {
            if (w->stopping) break;
            if (!w->in_head) { ocs_clock_wait_until(&w->cv, &w->mu, CLOCK_MONOTONIC, UINT64_MAX); continue; }
            /* Work is waiting: not while a read-aloud rendering holds the memory. */
            if (w->gate && w->gate(w->gate_ctx)) { wait_ms(w, GATE_POLL_MS); continue; }
            break;
        }
        if (w->stopping) { pthread_mutex_unlock(&w->mu); break; }
        uint64_t seq;
        job *j = take(w, &seq);
        pthread_mutex_unlock(&w->mu);
        /* Its memory first: waiting, its requests are told so. */
        ocd_heavy *hb = ocd_heavy_global();
        if (!ocd_heavy_ask_for(hb, &j->ask, OCD_HEAVY_EXPORT, estimate(j))) {
            set_mem_wait(w, j, 1);
            int got = ocd_heavy_wait(hb, &j->ask, quit, w);
            set_mem_wait(w, NULL, 0);
            if (!got) {
                pthread_mutex_lock(&w->mu);
                w->running = NULL;
                pthread_mutex_unlock(&w->mu);
                free_job(j);
                OCD_HARNESS_WORK_END();
                break;
            }
        }
        export_one(w, j, seq);
    }
    return NULL;
}

size_t ocd_export_worker_step(ocd_export_worker *w, uint64_t now) {
    (void)now;   /* nothing it does is due at a time; the gate is asked instead */
    if (!w || w->threaded) return 0;
    size_t done = 0;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        /* Work is waiting: not while a read-aloud rendering holds the memory. */
        int go = w->in_head && !w->stopping && !(w->gate && w->gate(w->gate_ctx));
        /* Its memory: asked the first time it is looked at; not granted, it
         * stays queued and its requests are told. */
        job *head = go ? w->in_head : NULL;
        if (head) {
            ocd_heavy *hb = ocd_heavy_global();
            go = head->ask.state ? ocd_heavy_granted(hb, &head->ask)
                                 : ocd_heavy_ask_for(hb, &head->ask, OCD_HEAVY_EXPORT, estimate(head));
        }
        uint64_t seq = 0;
        job *j = go ? take(w, &seq) : NULL;
        pthread_mutex_unlock(&w->mu);
        if (head && !j) { set_mem_wait(w, head, 1); break; }
        if (j) set_mem_wait(w, NULL, 0);
        if (!j) break;
        export_one(w, j, seq);
        done++;
    }
    return done;
}

/* Remove the temporary files a daemon that stopped mid-export left. */
static void sweep_tmp(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    char path[4096];
    size_t pl = strlen(TMP_PREFIX), sl = strlen(TMP_SUFFIX);
    while ((e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name);
        if (n > pl + sl && strncmp(e->d_name, TMP_PREFIX, pl) == 0 && strcmp(e->d_name + n - sl, TMP_SUFFIX) == 0) {
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            unlink(path);
        }
    }
    closedir(d);
}

ocd_export_worker *ocd_export_worker_new(const ocd_export_codecs *codecs, ocd_blobstore *bs, const char *tmp_dir,
                                       ocd_export_gate_fn gate, void *gate_ctx) {
    if (!codecs || !bs || !tmp_dir || !*tmp_dir) return NULL;
    ocd_export_worker *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->codecs = codecs;
    w->bs = bs;
    w->gate = gate;
    w->gate_ctx = gate_ctx;
    w->tmp_dir = strdup(tmp_dir);
    w->evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    int ok = w->tmp_dir && w->evfd >= 0 && pthread_mutex_init(&w->mu, NULL) == 0;
    if (ok) {
        pthread_condattr_t ca;
        pthread_condattr_init(&ca);
        pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
        ok = pthread_cond_init(&w->cv, &ca) == 0;
        pthread_condattr_destroy(&ca);
        if (!ok) pthread_mutex_destroy(&w->mu);
    }
    if (ok) sweep_tmp(w->tmp_dir);
    if (!ok) {
        if (w->evfd >= 0) close(w->evfd);
        free(w->tmp_dir);
        free(w);
        return NULL;
    }
    return w;
}

ocd_export_worker *ocd_export_worker_start(const ocd_export_codecs *codecs, ocd_blobstore *bs, const char *tmp_dir,
                                         ocd_export_gate_fn gate, void *gate_ctx) {
    ocd_export_worker *w = ocd_export_worker_new(codecs, bs, tmp_dir, gate, gate_ctx);
    if (!w) return NULL;
    if (pthread_create(&w->thread, NULL, run, w) != 0) { ocd_export_worker_stop(w); return NULL; }
    w->threaded = 1;
    return w;
}

void ocd_export_worker_stop(ocd_export_worker *w) {
    if (!w) return;
    pthread_mutex_lock(&w->mu);
    w->stopping = 1;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
    ocd_heavy_wake(ocd_heavy_global());      /* an export waiting for memory stops waiting */
    if (w->threaded) pthread_join(w->thread, NULL);
    for (job *j = w->in_head, *next; j; j = next) { next = j->next; free_job(j); OCD_HARNESS_WORK_END(); }
    for (result_node *n = w->out_head, *next; n; n = next) { next = n->next; ocd_export_result_free(&n->r); free(n); OCD_HARNESS_WORK_END(); }
    pthread_cond_destroy(&w->cv);
    pthread_mutex_destroy(&w->mu);
    close(w->evfd);
    free(w->tmp_dir);
    free(w);
}

int ocd_export_worker_eventfd(ocd_export_worker *w) { return w ? w->evfd : -1; }

int ocd_export_worker_submit(ocd_export_worker *w, uint64_t req_id, uint64_t user_id, uint64_t attachment_id,
                            const char *src_key, uint64_t src_size, uint32_t width, uint32_t height) {
    if (!w || !src_key) return -1;
    req *r = calloc(1, sizeof *r);
    if (!r) return -1;
    r->req_id = req_id;
    r->user_id = user_id;
    pthread_mutex_lock(&w->mu);
    if (w->stopping) { pthread_mutex_unlock(&w->mu); free(r); return -1; }
    if (user_load(w, user_id) >= OCD_EXPORT_PER_USER) { pthread_mutex_unlock(&w->mu); free(r); return -2; }
    /* The same video already on its way: one transcode answers both. */
    job *same = w->running && w->running->attachment_id == attachment_id ? w->running : NULL;
    for (job *j = w->in_head; !same && j; j = j->next) if (j->attachment_id == attachment_id) same = j;
    if (same) {
        r->next = same->reqs;
        same->reqs = r;
        same->n_reqs++;
        pthread_mutex_unlock(&w->mu);
        return 1;
    }
    if (w->queued >= OCD_EXPORT_QUEUE) { pthread_mutex_unlock(&w->mu); free(r); return -1; }
    job *j = calloc(1, sizeof *j);
    if (!j || !(j->src_key = strdup(src_key))) { pthread_mutex_unlock(&w->mu); free(j); free(r); return -1; }
    j->attachment_id = attachment_id;
    j->src_size = src_size;
    j->width = width; j->height = height;
    j->reqs = r;
    j->n_reqs = 1;
    if (w->in_tail) w->in_tail->next = j; else w->in_head = j;
    w->in_tail = j;
    OCD_HARNESS_WORK_BEGIN();                /* until its result is taken (harness.h) */
    ocd_activity_begin(OCD_BUSY_EXPORTS);    /* until the job is freed (activity.h) */
    w->queued++;
    int told = w->mem_wait && queue_told_locked(w, j);   /* asked while exports wait for memory */
    pthread_cond_signal(&w->cv);
    pthread_mutex_unlock(&w->mu);
    if (told) wake_net(w);
    return 0;
}

int ocd_export_worker_next_result(ocd_export_worker *w, ocd_export_result *out) {
    pthread_mutex_lock(&w->mu);
    result_node *n = w->out_head;
    if (n) {
        w->out_head = n->next;
        if (!w->out_head) w->out_tail = NULL;
    }
    pthread_mutex_unlock(&w->mu);
    if (!n) return 0;
    *out = n->r;
    free(n);
    OCD_HARNESS_WORK_END();
    return 1;
}

void ocd_export_result_free(ocd_export_result *r) {
    if (!r) return;
    free(r->req_ids);
    r->req_ids = NULL;
    r->n_req = 0;
}

uint64_t ocd_export_worker_started(ocd_export_worker *w) {
    pthread_mutex_lock(&w->mu);
    uint64_t n = w->started;
    pthread_mutex_unlock(&w->mu);
    return n;
}
