/* The recordings' worker (callrec_worker.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <mbedtls/sha256.h>
#include "ocs/clock.h"
#include "ocd/activity.h"
#include "ocd/callrec_worker.h"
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

#define TMP_PREFIX   "render-"
#define TMP_SUFFIX   ".mp4"
#define GATE_POLL_MS 50
#define WORKER_NICE  10

typedef struct job { uint64_t rec_id; char *spool; struct job *next; ocd_heavy_ask ask; } job;   /* ask: its memory (heavy_budget.h) */
typedef struct result_node { ocd_callrec_result r; struct result_node *next; } result_node;

struct ocd_callrec_worker {
    const ocd_callrec_codecs *codecs;
    ocd_blobstore            *bs;
    char                    *tmp_dir;
    ocd_callrec_gate_fn       gate;
    void                    *gate_ctx;
    pthread_t                thread;
    int                      threaded;   /* 1: the thread runs the work; 0: ocd_callrec_worker_step does */
    pthread_mutex_t          mu;
    pthread_cond_t           cv;
    job                     *in_head, *in_tail;
    size_t                   queued;
    uint64_t                 running;
    result_node             *out_head, *out_tail;
    volatile int             stopping;
    int                      held;
    int                      evfd;
};

void ocd_callrec_blob_key(uint64_t rec_id, char *key, size_t cap) {
    snprintf(key, cap, "ca11_%016llx", (unsigned long long)rec_id);
}

/* A spool, and everything in it, gone. */
static void remove_spool(const char *dir) {
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        char path[4200];
        while ((e = readdir(d)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            unlink(path);
        }
        closedir(d);
    }
    rmdir(dir);
}

/* The file into the store under `key`, its SHA-256 taken on the way: an
 * attachment is served only with its digest (REQ-141). */
static int store_file(ocd_blobstore *bs, const char *path, const char *key, uint64_t size, uint8_t sha[32]) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    ocd_blob_writer *bw = ocd_blob_put_begin(bs, key, size);
    int ok = bw != NULL;
    mbedtls_sha256_context h;
    mbedtls_sha256_init(&h);
    if (mbedtls_sha256_starts(&h, 0) != 0) ok = 0;
    uint8_t buf[65536];
    size_t n;
    while (ok && (n = fread(buf, 1, sizeof buf, f)) > 0)
        if (ocd_blob_put_chunk(bw, buf, n) != 0 || mbedtls_sha256_update(&h, buf, n) != 0) ok = 0;
    if (ferror(f)) ok = 0;
    if (ok && mbedtls_sha256_finish(&h, sha) != 0) ok = 0;
    mbedtls_sha256_free(&h);
    fclose(f);
    if (bw && !ok) ocd_blob_put_abort(bw);
    else if (bw && ocd_blob_put_commit(bw) != 0) ok = 0;
    return ok ? 0 : -1;
}

/* An avatar's bytes, from the store, for the recording's picture: at most 8 MB. */
static int load_blob(void *ctx, const char *key, uint8_t **data, size_t *len) {
    uint64_t size = 0;
    ocd_blob_reader *rd = ocd_blob_get_begin((ocd_blobstore *)ctx, key, &size);
    if (!rd) return -1;
    uint8_t *buf = size && size <= (8u << 20) ? malloc((size_t)size) : NULL;
    size_t at = 0;
    long k;
    while (buf && at < size && (k = ocd_blob_get_chunk(rd, buf + at, (size_t)size - at)) > 0) at += (size_t)k;
    ocd_blob_get_close(rd);
    if (!buf || at != size) { free(buf); return -1; }
    *data = buf;
    *len = at;
    return 0;
}

static void run_one(ocd_callrec_worker *w, job *j, ocd_callrec_result *r) {
    char path[4200], err[200] = "";
    snprintf(path, sizeof path, "%s/" TMP_PREFIX "%016llx" TMP_SUFFIX, w->tmp_dir, (unsigned long long)j->rec_id);
    struct timespec t0, t1;
    ocs_clock_real_ts(&t0);
    ocd_callrec_assets assets = { load_blob, w->bs };
    r->status = ocd_callrec_render(w->codecs, &assets, j->spool, path, &w->stopping, &r->bytes, &r->duration_ms,
                                  err, sizeof err);
    ocs_clock_real_ts(&t1);
    if (r->status == OCD_CALLREC_OK) {
        ocd_callrec_blob_key(j->rec_id, r->key, sizeof r->key);
        if (store_file(w->bs, path, r->key, r->bytes, r->sha256) != 0) {
            r->status = OCD_CALLREC_FAILED;
            r->key[0] = '\0';
            snprintf(r->reason, sizeof r->reason, "storing the recording failed");
        }
    } else {
        snprintf(r->reason, sizeof r->reason, "%.150s", err);
    }
    unlink(path);
    /* Made, or never to be: the spool goes. Cancelled: it stays for the next start. */
    if (r->status == OCD_CALLREC_OK || r->status == OCD_CALLREC_FAILED || r->status == OCD_CALLREC_EMPTY)
        remove_spool(j->spool);
    double ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    if (r->status == OCD_CALLREC_OK)
        fprintf(stderr, "callrec: recording %llu, %u ms, made in %.0f ms, %llu bytes\n",
                (unsigned long long)j->rec_id, r->duration_ms, ms, (unsigned long long)r->bytes);
    else if (r->status != OCD_CALLREC_CANCELLED)
        fprintf(stderr, "callrec: recording %llu not made: %s\n", (unsigned long long)j->rec_id, r->reason);
}

static void wait_ms(ocd_callrec_worker *w, unsigned ms) {
    ocs_clock_wait_until(&w->cv, &w->mu, CLOCK_MONOTONIC, ocs_clock_mono_ms() + ms);
}

/* The oldest recording waiting, taken off the queue and made the running one;
 * the caller holds mu and has seen the queue is not empty. */
static job *take(ocd_callrec_worker *w) {
    job *j = w->in_head;
    w->in_head = j->next;
    if (!w->in_head) w->in_tail = NULL;
    w->queued--;
    w->running = j->rec_id;
    return j;
}

/* Make the recording `take` handed out and post its result; a cancelled one,
 * or one finished while the worker stops, posts none. */
static void make_one(ocd_callrec_worker *w, job *j) {
    result_node *n = calloc(1, sizeof *n);
    if (n) { n->r.rec_id = j->rec_id; run_one(w, j, &n->r); }
    ocd_heavy_release(ocd_heavy_global(), &j->ask);   /* every path: done with its memory */
    free(j->spool);
    free(j);
    ocd_activity_end(OCD_BUSY_CALL_WORK);
    pthread_mutex_lock(&w->mu);
    w->running = 0;
    if (!n || w->stopping || n->r.status == OCD_CALLREC_CANCELLED) { free(n); n = NULL; OCD_HARNESS_WORK_END(); }
    if (n) {
        if (w->out_tail) w->out_tail->next = n; else w->out_head = n;
        w->out_tail = n;
    }
    pthread_mutex_unlock(&w->mu);
    if (n) { uint64_t one = 1; ssize_t rc = write(w->evfd, &one, sizeof one); (void)rc; }
}

static uint64_t estimate(void) { return ocd_heavy_est_callrec(OCD_CALLREC_WIDTH, OCD_CALLREC_HEIGHT); }
static int quit(void *ctx) { return ((ocd_callrec_worker *)ctx)->stopping; }

static void *run(void *arg) {
    ocd_callrec_worker *w = arg;
    if (setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), WORKER_NICE) != 0)
        fprintf(stderr, "callrec: could not lower the worker's priority: %s\n", strerror(errno));
    for (;;) {
        pthread_mutex_lock(&w->mu);
        for (;;) {
            if (w->stopping) break;
            if (!w->in_head || w->held) { ocs_clock_wait_until(&w->cv, &w->mu, CLOCK_MONOTONIC, UINT64_MAX); continue; }
            if (w->gate && w->gate(w->gate_ctx)) { wait_ms(w, GATE_POLL_MS); continue; }
            break;
        }
        if (w->stopping) { pthread_mutex_unlock(&w->mu); break; }
        job *j = take(w);
        pthread_mutex_unlock(&w->mu);
        ocd_heavy *hb = ocd_heavy_global();     /* its memory first */
        if (!ocd_heavy_ask_for(hb, &j->ask, OCD_HEAVY_CALLREC, estimate()) && !ocd_heavy_wait(hb, &j->ask, quit, w)) {
            pthread_mutex_lock(&w->mu);
            w->running = 0;
            pthread_mutex_unlock(&w->mu);
            free(j->spool); free(j); OCD_HARNESS_WORK_END();   /* its spool stays for the next start */
            ocd_activity_end(OCD_BUSY_CALL_WORK);
            break;
        }
        make_one(w, j);
    }
    return NULL;
}

size_t ocd_callrec_worker_step(ocd_callrec_worker *w, uint64_t now) {
    (void)now;   /* nothing it does is due at a time; the gate is asked instead */
    if (!w || w->threaded) return 0;
    size_t done = 0;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        int go = w->in_head && !w->held && !w->stopping && !(w->gate && w->gate(w->gate_ctx));
        if (go) {                               /* its memory: not granted, it stays queued */
            job *h = w->in_head;
            ocd_heavy *hb = ocd_heavy_global();
            go = h->ask.state ? ocd_heavy_granted(hb, &h->ask) : ocd_heavy_ask_for(hb, &h->ask, OCD_HEAVY_CALLREC, estimate());
        }
        job *j = go ? take(w) : NULL;
        pthread_mutex_unlock(&w->mu);
        if (!j) break;
        make_one(w, j);
        done++;
    }
    return done;
}

static void sweep_tmp(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    char path[4200];
    size_t pl = strlen(TMP_PREFIX);
    while ((e = readdir(d)) != NULL)
        if (strncmp(e->d_name, TMP_PREFIX, pl) == 0) {
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            unlink(path);
        }
    closedir(d);
}

ocd_callrec_worker *ocd_callrec_worker_new(const ocd_callrec_codecs *codecs, ocd_blobstore *bs, const char *tmp_dir,
                                         ocd_callrec_gate_fn gate, void *gate_ctx) {
    if (!codecs || !bs || !tmp_dir || !*tmp_dir) return NULL;
    ocd_callrec_worker *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->codecs = codecs; w->bs = bs; w->gate = gate; w->gate_ctx = gate_ctx;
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

ocd_callrec_worker *ocd_callrec_worker_start(const ocd_callrec_codecs *codecs, ocd_blobstore *bs, const char *tmp_dir,
                                           ocd_callrec_gate_fn gate, void *gate_ctx) {
    ocd_callrec_worker *w = ocd_callrec_worker_new(codecs, bs, tmp_dir, gate, gate_ctx);
    if (!w) return NULL;
    if (pthread_create(&w->thread, NULL, run, w) != 0) { ocd_callrec_worker_stop(w); return NULL; }
    w->threaded = 1;
    return w;
}

void ocd_callrec_worker_stop(ocd_callrec_worker *w) {
    if (!w) return;
    pthread_mutex_lock(&w->mu);
    w->stopping = 1;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
    ocd_heavy_wake(ocd_heavy_global());
    if (w->threaded) pthread_join(w->thread, NULL);
    for (job *j = w->in_head, *next; j; j = next) {
        next = j->next;
        ocd_heavy_release(ocd_heavy_global(), &j->ask);
        free(j->spool); free(j); OCD_HARNESS_WORK_END();
        ocd_activity_end(OCD_BUSY_CALL_WORK);
    }
    for (result_node *n = w->out_head, *next; n; n = next) { next = n->next; free(n); OCD_HARNESS_WORK_END(); }
    pthread_cond_destroy(&w->cv);
    pthread_mutex_destroy(&w->mu);
    close(w->evfd);
    free(w->tmp_dir);
    free(w);
}

int ocd_callrec_worker_eventfd(ocd_callrec_worker *w) { return w ? w->evfd : -1; }

int ocd_callrec_worker_submit(ocd_callrec_worker *w, uint64_t rec_id, const char *spool_dir) {
    if (!w || !spool_dir) return -1;
    pthread_mutex_lock(&w->mu);
    int dup = w->running == rec_id;
    for (job *j = w->in_head; !dup && j; j = j->next) dup = j->rec_id == rec_id;
    if (dup || w->stopping || w->queued >= OCD_CALLREC_QUEUE) {
        pthread_mutex_unlock(&w->mu);
        return dup ? 0 : -1;
    }
    job *j = calloc(1, sizeof *j);
    if (!j || !(j->spool = strdup(spool_dir))) { pthread_mutex_unlock(&w->mu); free(j); return -1; }
    j->rec_id = rec_id;
    if (w->in_tail) w->in_tail->next = j; else w->in_head = j;
    w->in_tail = j;
    OCD_HARNESS_WORK_BEGIN();                /* until its result is taken (harness.h) */
    ocd_activity_begin(OCD_BUSY_CALL_WORK);  /* until it is made, or dropped (activity.h) */
    w->queued++;
    pthread_cond_signal(&w->cv);
    pthread_mutex_unlock(&w->mu);
    return 0;
}

int ocd_callrec_worker_next_result(ocd_callrec_worker *w, ocd_callrec_result *out) {
    pthread_mutex_lock(&w->mu);
    result_node *n = w->out_head;
    if (n) { w->out_head = n->next; if (!w->out_head) w->out_tail = NULL; }
    pthread_mutex_unlock(&w->mu);
    if (!n) return 0;
    *out = n->r;
    free(n);
    OCD_HARNESS_WORK_END();
    return 1;
}

void ocd_callrec_worker_hold(ocd_callrec_worker *w, int on) {
    if (!w) return;
    pthread_mutex_lock(&w->mu);
    w->held = on ? 1 : 0;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
}
