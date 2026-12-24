/* The read-aloud render worker (tts_worker.h). */
#define _POSIX_C_SOURCE 200809L
#include "ocs/clock.h"
#include "ocd/tts_worker.h"
#include "ocd/harness.h"
#include "ocd/heavy_budget.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

typedef struct job {
    uint64_t    req_id;
    uint8_t     handle[32];
    int         voice;
    char       *text;
    struct job *next;
    ocd_heavy_ask ask;     /* its memory (heavy_budget.h) */
    int         told;      /* whoever asked was told it waits */
} job;

typedef struct result_node {
    ocd_tts_result       r;
    struct result_node *next;
} result_node;

struct ocd_tts_worker {
    const ocd_tts_engine *engine;         /* borrowed */
    ocd_blobstore        *bs;             /* borrowed */
    size_t               queue_cap;
    unsigned             idle_ms;
    pthread_t            thread;
    int                  threaded;       /* 1: the thread runs the work; 0: ocd_tts_worker_step does */
    void                *engine_h;       /* the open engine, or NULL; touched only where the work runs */
    uint64_t             last_ms;        /* step: when the last render was made */

    pthread_mutex_t      mu;
    pthread_cond_t       cv;             /* on CLOCK_MONOTONIC, for the idle timeout */
    job                 *in_head, *in_tail;
    size_t               queued;
    result_node         *out_head, *out_tail;
    int                  stopping;
    int                  engine_is_open; /* read under mu */
    int                  rendering;      /* read under mu: a render is running */
    int                  mem_wait;       /* under mu: the next render waits for memory */

    int                  evfd;
};

static uint64_t fnv64(const char *s) {
    uint64_t h = 1469598103934665603ull;
    while (*s) { h ^= (uint8_t)*s++; h *= 1099511628211ull; }
    return h;
}

void ocd_tts_render_key(const ocd_tts_engine *engine, const uint8_t handle[32], char *key, size_t cap) {
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", handle[i]);
    snprintf(key, cap, "%s-%016llx", hex, (unsigned long long)fnv64(engine->version));
}

static void store(ocd_tts_worker *w, const job *j, const uint8_t *mp4, size_t len, uint32_t ms, ocd_tts_result *r) {
    ocd_tts_render_key(w->engine, j->handle, r->key, sizeof r->key);
    ocd_blob_writer *bw = ocd_blob_put_begin(w->bs, r->key, len);
    int ok = bw != NULL;
    /* In chunks, as uploads are, so the S3 backend streams rather than holds. */
    for (size_t at = 0; ok && at < len; at += 65536) {
        size_t n = len - at < 65536 ? len - at : 65536;
        if (ocd_blob_put_chunk(bw, mp4 + at, n) != 0) ok = 0;
    }
    if (bw && !ok) ocd_blob_put_abort(bw);
    else if (bw && ocd_blob_put_commit(bw) != 0) ok = 0;
    if (!ok) {
        r->status = OCD_TTS_FAILED;
        r->key[0] = '\0';
        snprintf(r->reason, sizeof r->reason, "storing the render failed");
        return;
    }
    r->bytes = len;
    r->duration_ms = ms;
}

static void post(ocd_tts_worker *w, result_node *n) {
    pthread_mutex_lock(&w->mu);
    n->next = NULL;
    if (w->out_tail) w->out_tail->next = n; else w->out_head = n;
    w->out_tail = n;
    pthread_mutex_unlock(&w->mu);
    uint64_t one = 1;
    ssize_t rc = write(w->evfd, &one, sizeof one);          /* wake the net loop */
    (void)rc;
}

/* Close the engine, giving the model's memory back. Called without the lock,
 * so a submit is never kept waiting on it. */
static void close_engine(ocd_tts_worker *w) {
    pthread_mutex_lock(&w->mu);
    w->engine_is_open = 0;
    pthread_mutex_unlock(&w->mu);
    w->engine->close(w->engine_h);
    w->engine_h = NULL;
}

/* The oldest render waiting, taken off the queue; the caller holds mu and
 * has seen the queue is not empty. */
static job *take(ocd_tts_worker *w) {
    job *j = w->in_head;
    w->in_head = j->next;
    if (!w->in_head) w->in_tail = NULL;
    w->queued--;
    return j;
}

/* Render one, opening the engine first when it is closed, store it and post
 * the result. */
static void render_one(ocd_tts_worker *w, job *j) {
    result_node *n = calloc(1, sizeof *n);
    if (!n) { ocd_heavy_release(ocd_heavy_global(), &j->ask); free(j->text); free(j); OCD_HARNESS_WORK_END(); return; }   /* no memory to report with */
    n->r.req_id = j->req_id;
    memcpy(n->r.handle, j->handle, 32);

    char err[256] = "";
    int opened_now = 0;
    if (!w->engine_h) {
        struct timespec o0, o1;
        ocs_clock_real_ts(&o0);
        w->engine_h = w->engine->open(w->engine->ctx, err, sizeof err);
        ocs_clock_real_ts(&o1);
        opened_now = 1;
        if (w->engine_h) {
            fprintf(stderr, "tts: model loaded in %.0f ms\n",
                    (double)(o1.tv_sec - o0.tv_sec) * 1000.0 + (double)(o1.tv_nsec - o0.tv_nsec) / 1e6);
            pthread_mutex_lock(&w->mu);
            w->engine_is_open = 1;
            pthread_mutex_unlock(&w->mu);
        }
    }
    if (!w->engine_h) {
        n->r.status = OCD_TTS_FAILED;
        snprintf(n->r.reason, sizeof n->r.reason, "opening the engine: %.120s", err);
    } else {
        uint8_t *mp4 = NULL;
        size_t len = 0;
        uint32_t ms = 0;
        struct timespec t0, t1, t2;
        ocs_clock_real_ts(&t0);
        pthread_mutex_lock(&w->mu);
        w->rendering = 1;
        pthread_mutex_unlock(&w->mu);
        n->r.status = ocd_tts_render(w->engine, w->engine_h, j->text, j->voice, &mp4, &len, &ms, err, sizeof err);
        pthread_mutex_lock(&w->mu);
        w->rendering = 0;
        pthread_mutex_unlock(&w->mu);
        ocs_clock_real_ts(&t1);
        if (n->r.status == OCD_TTS_OK) store(w, j, mp4, len, ms, &n->r);
        ocs_clock_real_ts(&t2);
        /* Where the wait goes, per render: the model's time and the store's,
         * separately. A single total cannot tell "the model is slow" from
         * "the blob store is", and the answer decides what is worth doing
         * about it (docs/details/READ-ALOUD.md §5). */
        if (n->r.status == OCD_TTS_OK) {
            double render_ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
            double store_ms  = (double)(t2.tv_sec - t1.tv_sec) * 1000.0 + (double)(t2.tv_nsec - t1.tv_nsec) / 1e6;
            fprintf(stderr, "tts: rendered %zu chars, %u ms of audio in %.0f ms (%.2fx), stored in %.0f ms%s\n",
                    strlen(j->text), ms, render_ms,
                    ms ? render_ms / (double)ms : 0.0, store_ms,
                    opened_now ? " (model loaded first)" : "");
        }
        else if (n->r.status == OCD_TTS_FAILED) snprintf(n->r.reason, sizeof n->r.reason, "%.150s", err);
        free(mp4);
    }
    ocd_heavy_release(ocd_heavy_global(), &j->ask);   /* every path: done with its memory */
    free(j->text);
    free(j);
    post(w, n);
}

/* Under mu: a QUEUED notice for `j`, once, onto the results; 1 when one was
 * added (the caller wakes the net loop once the lock is let go). */
static int queue_told_locked(ocd_tts_worker *w, job *j) {
    if (j->told) return 0;
    result_node *n = calloc(1, sizeof *n);
    if (!n) return 0;
    j->told = 1;
    n->r.req_id = j->req_id;
    memcpy(n->r.handle, j->handle, 32);
    n->r.status = OCD_TTS_QUEUED;
    OCD_HARNESS_WORK_BEGIN();                /* until it is taken, as a result is */
    if (w->out_tail) w->out_tail->next = n; else w->out_head = n;
    w->out_tail = n;
    return 1;
}

static void wake_net(ocd_tts_worker *w) {
    uint64_t one = 1;
    ssize_t rc = write(w->evfd, &one, sizeof one);
    (void)rc;
}

/* The next render waits for memory (`j`, taken or at the head), or no longer
 * does: waiting, its asker and everyone queued behind it are told, as is
 * anyone who asks meanwhile (ocd_tts_worker_submit). */
static void set_mem_wait(ocd_tts_worker *w, job *j, int waiting) {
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

static int quit(void *ctx) {
    ocd_tts_worker *w = ctx;
    pthread_mutex_lock(&w->mu);
    int s = w->stopping;
    pthread_mutex_unlock(&w->mu);
    return s;
}

/* The oldest render, if its memory is granted; asked for the first time it is
 * looked at, and its asker told when it must wait. The caller holds mu and has
 * seen the queue is not empty; NULL leaves it queued. */
static job *take_granted(ocd_tts_worker *w) {
    job *j = w->in_head;
    ocd_heavy *hb = ocd_heavy_global();
    int ok = j->ask.state ? ocd_heavy_granted(hb, &j->ask)
                          : ocd_heavy_ask_for(hb, &j->ask, OCD_HEAVY_TTS, ocd_heavy_est_tts(strlen(j->text)));
    return ok ? take(w) : NULL;
}

static void *run(void *arg) {
    ocd_tts_worker *w = arg;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        while (!w->in_head && !w->stopping) {
            if (!w->engine_h) { ocs_clock_wait_until(&w->cv, &w->mu, CLOCK_MONOTONIC, UINT64_MAX); continue; }
            /* Open and idle: wait for work, but not beyond the idle timeout. */
            uint64_t due = ocs_clock_mono_ms() + w->idle_ms;
            int rc = 0;
            while (!w->in_head && !w->stopping && rc != ETIMEDOUT)
                rc = ocs_clock_wait_until(&w->cv, &w->mu, CLOCK_MONOTONIC, due);
            if (!w->in_head && !w->stopping) {
                /* Nothing came: the engine closes. */
                pthread_mutex_unlock(&w->mu);
                close_engine(w);
                pthread_mutex_lock(&w->mu);
            }
        }
        if (w->stopping) { pthread_mutex_unlock(&w->mu); break; }
        job *j = take(w);
        pthread_mutex_unlock(&w->mu);
        /* Its memory first: waiting, whoever asked is told so. */
        ocd_heavy *hb = ocd_heavy_global();
        if (!ocd_heavy_ask_for(hb, &j->ask, OCD_HEAVY_TTS, ocd_heavy_est_tts(strlen(j->text)))) {
            set_mem_wait(w, j, 1);
            int got = ocd_heavy_wait(hb, &j->ask, quit, w);
            set_mem_wait(w, NULL, 0);
            if (!got) { free(j->text); free(j); OCD_HARNESS_WORK_END(); break; }
        }
        render_one(w, j);
    }
    if (w->engine_h) close_engine(w);
    return NULL;
}

size_t ocd_tts_worker_step(ocd_tts_worker *w, uint64_t now) {
    if (!w || w->threaded) return 0;
    size_t done = 0;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        job *head = w->in_head && !w->stopping ? w->in_head : NULL;
        job *j = head ? take_granted(w) : NULL;
        pthread_mutex_unlock(&w->mu);
        if (head && !j) { set_mem_wait(w, head, 1); break; }   /* it waits for memory, queued */
        if (j) set_mem_wait(w, NULL, 0);
        if (!j) break;
        render_one(w, j);
        w->last_ms = now;
        done++;
    }
    /* Open and idle for `idle_ms` since the last render: the engine closes. */
    if (w->engine_h && now - w->last_ms >= w->idle_ms) { close_engine(w); done++; }
    return done;
}

ocd_tts_worker *ocd_tts_worker_new(const ocd_tts_engine *engine, ocd_blobstore *bs, size_t queue_cap,
                                 unsigned idle_ms) {
    if (!engine || !bs) return NULL;
    ocd_tts_worker *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->engine = engine;
    w->bs = bs;
    w->queue_cap = queue_cap ? queue_cap : 1;
    w->idle_ms = idle_ms;
    w->evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    pthread_condattr_t ca;
    int ok = w->evfd >= 0 && pthread_mutex_init(&w->mu, NULL) == 0;
    if (ok) {
        pthread_condattr_init(&ca);
        pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
        ok = pthread_cond_init(&w->cv, &ca) == 0;
        pthread_condattr_destroy(&ca);
        if (!ok) pthread_mutex_destroy(&w->mu);
    }
    if (!ok) {
        if (w->evfd >= 0) close(w->evfd);
        free(w);
        return NULL;
    }
    return w;
}

ocd_tts_worker *ocd_tts_worker_start(const ocd_tts_engine *engine, ocd_blobstore *bs, size_t queue_cap,
                                   unsigned idle_ms) {
    ocd_tts_worker *w = ocd_tts_worker_new(engine, bs, queue_cap, idle_ms);
    if (!w) return NULL;
    if (pthread_create(&w->thread, NULL, run, w) != 0) { ocd_tts_worker_stop(w); return NULL; }
    w->threaded = 1;
    return w;
}

void ocd_tts_worker_stop(ocd_tts_worker *w) {
    if (!w) return;
    pthread_mutex_lock(&w->mu);
    w->stopping = 1;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
    ocd_heavy_wake(ocd_heavy_global());      /* a render waiting for memory stops waiting */
    if (w->threaded) pthread_join(w->thread, NULL);
    else if (w->engine_h) close_engine(w);
    for (job *j = w->in_head, *next; j; j = next) {
        next = j->next;
        ocd_heavy_release(ocd_heavy_global(), &j->ask);
        free(j->text); free(j); OCD_HARNESS_WORK_END();
    }
    for (result_node *n = w->out_head, *next; n; n = next) { next = n->next; free(n); OCD_HARNESS_WORK_END(); }
    pthread_cond_destroy(&w->cv);
    pthread_mutex_destroy(&w->mu);
    close(w->evfd);
    free(w);
}

int ocd_tts_worker_eventfd(ocd_tts_worker *w) { return w ? w->evfd : -1; }

int ocd_tts_worker_submit(ocd_tts_worker *w, uint64_t req_id, const uint8_t handle[32], int voice,
                         const char *text) {
    if (!w || !text || voice < 0 || voice >= w->engine->voices) return -1;
    job *j = calloc(1, sizeof *j);
    if (!j || !(j->text = strdup(text))) { free(j); return -1; }
    j->req_id = req_id;
    memcpy(j->handle, handle, 32);
    j->voice = voice;
    pthread_mutex_lock(&w->mu);
    if (w->queued >= w->queue_cap || w->stopping) {
        pthread_mutex_unlock(&w->mu);
        free(j->text);
        free(j);
        return -1;
    }
    if (w->in_tail) w->in_tail->next = j; else w->in_head = j;
    w->in_tail = j;
    OCD_HARNESS_WORK_BEGIN();                /* until its result is taken (harness.h) */
    w->queued++;
    int told = w->mem_wait && queue_told_locked(w, j);   /* asked while renders wait for memory */
    pthread_cond_signal(&w->cv);
    pthread_mutex_unlock(&w->mu);
    if (told) wake_net(w);
    return 0;
}

int ocd_tts_worker_next_result(ocd_tts_worker *w, ocd_tts_result *out) {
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

int ocd_tts_worker_engine_open(ocd_tts_worker *w) {
    pthread_mutex_lock(&w->mu);
    int open = w->engine_is_open;
    pthread_mutex_unlock(&w->mu);
    return open;
}

int ocd_tts_worker_rendering(ocd_tts_worker *w) {
    if (!w) return 0;
    pthread_mutex_lock(&w->mu);
    int r = w->rendering;
    pthread_mutex_unlock(&w->mu);
    return r;
}
