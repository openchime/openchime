/* The voice-input recognition worker (stt_worker.h). */
#define _POSIX_C_SOURCE 200809L
#include "ocs/clock.h"
#include "ocd/activity.h"
#include "ocd/stt_worker.h"
#include "ocd/harness.h"
#include "ocd/heavy_budget.h"
#include "ocd/config.h"

#include <ctype.h>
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
    int16_t    *pcm;
    size_t      samples;
    struct job *next;
    ocd_heavy_ask ask;     /* its memory (heavy_budget.h) */
} job;

typedef struct result_node {
    ocd_stt_result       r;
    struct result_node *next;
} result_node;

struct ocd_stt_worker {
    const ocd_stt_engine *engine;         /* borrowed */
    size_t               queue_cap;
    unsigned             idle_ms;
    pthread_t            thread;
    int                  threaded;       /* 1: the thread runs the work; 0: ocd_stt_worker_step does */
    void                *engine_h;       /* the open engine, or NULL; touched only where the work runs */
    uint64_t             last_ms;        /* step: when the last segment was heard */

    pthread_mutex_t      mu;
    pthread_cond_t       cv;             /* on CLOCK_MONOTONIC, for the idle timeout */
    job                 *in_head, *in_tail;
    size_t               queued;
    result_node         *out_head, *out_tail;
    int                  stopping;
    int                  engine_is_open; /* read under mu */

    int                  evfd;
};

static double ms_between(const struct timespec *a, const struct timespec *b) {
    return (double)(b->tv_sec - a->tv_sec) * 1000.0 + (double)(b->tv_nsec - a->tv_nsec) / 1e6;
}

#define WINDOW_RATE 16000u   /* samples a second, as the wire carries them */

size_t ocd_stt_window(const int16_t *pcm, size_t samples, size_t max, size_t search) {
    if (samples <= max) return samples;
    const size_t frame = WINDOW_RATE / 50;                   /* 20 ms */
    if (max < frame) return max ? max : 1;
    size_t lo = max - (search < max - frame ? search : max - frame);
    size_t best = max;
    uint64_t best_energy = UINT64_MAX;
    for (size_t at = lo; at + frame <= max; at += frame / 2) {
        uint64_t energy = 0;
        for (size_t i = at; i < at + frame; i++) energy += (uint64_t)((int64_t)pcm[i] * pcm[i]);
        if (energy < best_energy) { best_energy = energy; best = at + frame / 2; }
    }
    return best;
}

int ocd_stt_hear_windowed(const ocd_stt_engine *e, void *engine, const int16_t *pcm, size_t samples,
                         char **text, char *err, size_t errcap) {
    const size_t max = (size_t)OCD_STT_WINDOW_SECS * WINDOW_RATE;
    const size_t search = (size_t)OCD_STT_CUT_SEARCH_MS * WINDOW_RATE / 1000;
    *text = NULL;
    if (samples <= max) return e->hear(engine, pcm, samples, text, err, errcap);
    char *all = NULL;
    size_t len = 0;
    for (size_t off = 0; off < samples; ) {
        size_t n = ocd_stt_window(pcm + off, samples - off, max, search);
        char *part = NULL;
        if (e->hear(engine, pcm + off, n, &part, err, errcap) != 0 || !part) {
            if (!err[0]) snprintf(err, errcap, "recognition failed");
            free(part);
            free(all);
            return -1;
        }
        off += n;
        /* The window's words, without the space at either end. */
        const char *s = part;
        size_t k = strlen(s);
        while (*s && isspace((unsigned char)*s)) { s++; k--; }
        while (k && isspace((unsigned char)s[k - 1])) k--;
        if (k) {
            char *grown = realloc(all, len + (len ? 1 : 0) + k + 1);
            if (!grown) { free(part); free(all); snprintf(err, errcap, "out of memory"); return -1; }
            all = grown;
            if (len) all[len++] = ' ';
            memcpy(all + len, s, k);
            len += k;
            all[len] = '\0';
        }
        free(part);
    }
    *text = all ? all : strdup("");
    if (!*text) { snprintf(err, errcap, "out of memory"); return -1; }
    return 0;
}

static void post(ocd_stt_worker *w, result_node *n) {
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
static void close_engine(ocd_stt_worker *w) {
    pthread_mutex_lock(&w->mu);
    w->engine_is_open = 0;
    pthread_mutex_unlock(&w->mu);
    w->engine->close(w->engine_h);
    w->engine_h = NULL;
}

/* The oldest segment waiting, taken off the queue; the caller holds mu and
 * has seen the queue is not empty. */
static job *take(ocd_stt_worker *w) {
    job *j = w->in_head;
    w->in_head = j->next;
    if (!w->in_head) w->in_tail = NULL;
    w->queued--;
    return j;
}

/* Hear one segment, opening the engine first when it is closed, and post the
 * result. The segment's audio is freed here. */
static void hear_one(ocd_stt_worker *w, job *j) {
    result_node *n = calloc(1, sizeof *n);
    if (!n) {
        ocd_heavy_release(ocd_heavy_global(), &j->ask); free(j->pcm); free(j); OCD_HARNESS_WORK_END();
        ocd_activity_end(OCD_BUSY_CALL_WORK);
        return;
    }
    n->r.req_id = j->req_id;

    char err[256] = "";
    if (!w->engine_h) {
        struct timespec o0, o1;
        ocs_clock_real_ts(&o0);
        w->engine_h = w->engine->open(w->engine->ctx, err, sizeof err);
        ocs_clock_real_ts(&o1);
        if (w->engine_h) {
            fprintf(stderr, "stt: model loaded in %.0f ms\n", ms_between(&o0, &o1));
            pthread_mutex_lock(&w->mu);
            w->engine_is_open = 1;
            pthread_mutex_unlock(&w->mu);
        }
    }
    if (!w->engine_h) {
        snprintf(n->r.reason, sizeof n->r.reason, "opening the engine: %.120s", err);
    } else {
        /* Wire order to host order, in place: sample i is read from the two
         * bytes it is then written over. */
        const uint8_t *le = (const uint8_t *)j->pcm;
        for (size_t i = 0; i < j->samples; i++)
            j->pcm[i] = (int16_t)(uint16_t)(le[2 * i] | le[2 * i + 1] << 8);
        struct timespec t0, t1;
        ocs_clock_real_ts(&t0);
        err[0] = '\0';
        int rc = ocd_stt_hear_windowed(w->engine, w->engine_h, j->pcm, j->samples, &n->r.text, err, sizeof err);
        ocs_clock_real_ts(&t1);
        if (rc == 0 && n->r.text) {
            n->r.ok = 1;
            double audio_ms = (double)j->samples * 1000.0 / 16000.0;
            double took = ms_between(&t0, &t1);
            fprintf(stderr, "stt: heard %.0f ms of audio in %.0f ms (%.2fx)\n", audio_ms, took,
                    audio_ms > 0 ? took / audio_ms : 0.0);
        } else {
            free(n->r.text);
            n->r.text = NULL;
            snprintf(n->r.reason, sizeof n->r.reason, "%.150s", err[0] ? err : "recognition failed");
        }
    }
    /* The audio is done with: freed here, never kept; and its memory given back. */
    ocd_heavy_release(ocd_heavy_global(), &j->ask);
    free(j->pcm);
    free(j);
    ocd_activity_end(OCD_BUSY_CALL_WORK);
    post(w, n);
}

static uint64_t estimate(const job *j) { return ocd_heavy_est_stt((uint32_t)(j->samples / 16)); }   /* 16 kHz */

static int quit(void *ctx) {
    ocd_stt_worker *w = ctx;
    pthread_mutex_lock(&w->mu);
    int s = w->stopping;
    pthread_mutex_unlock(&w->mu);
    return s;
}

static void *run(void *arg) {
    ocd_stt_worker *w = arg;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        while (!w->in_head && !w->stopping) {
            if (!w->engine_h) { ocs_clock_wait_until(&w->cv, &w->mu, CLOCK_MONOTONIC, UINT64_MAX); continue; }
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
        ocd_heavy *hb = ocd_heavy_global();     /* its memory first */
        if (!ocd_heavy_ask_for(hb, &j->ask, OCD_HEAVY_STT, estimate(j)) && !ocd_heavy_wait(hb, &j->ask, quit, w)) {
            free(j->pcm); free(j); OCD_HARNESS_WORK_END();
            ocd_activity_end(OCD_BUSY_CALL_WORK);
            break;
        }
        hear_one(w, j);
    }
    if (w->engine_h) close_engine(w);
    return NULL;
}

size_t ocd_stt_worker_step(ocd_stt_worker *w, uint64_t now) {
    if (!w || w->threaded) return 0;
    size_t done = 0;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        job *j = NULL;
        if (w->in_head && !w->stopping) {
            job *h = w->in_head;                /* its memory: not granted, it stays queued */
            ocd_heavy *hb = ocd_heavy_global();
            int ok = h->ask.state ? ocd_heavy_granted(hb, &h->ask) : ocd_heavy_ask_for(hb, &h->ask, OCD_HEAVY_STT, estimate(h));
            if (ok) j = take(w);
        }
        pthread_mutex_unlock(&w->mu);
        if (!j) break;
        hear_one(w, j);
        w->last_ms = now;
        done++;
    }
    /* Open and idle for `idle_ms` since the last segment: the engine closes. */
    if (w->engine_h && now - w->last_ms >= w->idle_ms) { close_engine(w); done++; }
    return done;
}

ocd_stt_worker *ocd_stt_worker_new(const ocd_stt_engine *engine, size_t queue_cap, unsigned idle_ms) {
    if (!engine) return NULL;
    ocd_stt_worker *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->engine = engine;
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

ocd_stt_worker *ocd_stt_worker_start(const ocd_stt_engine *engine, size_t queue_cap, unsigned idle_ms) {
    ocd_stt_worker *w = ocd_stt_worker_new(engine, queue_cap, idle_ms);
    if (!w) return NULL;
    if (pthread_create(&w->thread, NULL, run, w) != 0) { ocd_stt_worker_stop(w); return NULL; }
    w->threaded = 1;
    return w;
}

void ocd_stt_worker_stop(ocd_stt_worker *w) {
    if (!w) return;
    pthread_mutex_lock(&w->mu);
    w->stopping = 1;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
    ocd_heavy_wake(ocd_heavy_global());
    if (w->threaded) pthread_join(w->thread, NULL);
    else if (w->engine_h) close_engine(w);
    for (job *j = w->in_head, *next; j; j = next) {
        next = j->next;
        ocd_heavy_release(ocd_heavy_global(), &j->ask);
        free(j->pcm); free(j); OCD_HARNESS_WORK_END();
        ocd_activity_end(OCD_BUSY_CALL_WORK);
    }
    for (result_node *n = w->out_head, *next; n; n = next) { next = n->next; free(n->r.text); free(n); OCD_HARNESS_WORK_END(); }
    pthread_cond_destroy(&w->cv);
    pthread_mutex_destroy(&w->mu);
    close(w->evfd);
    free(w);
}

int ocd_stt_worker_eventfd(ocd_stt_worker *w) { return w ? w->evfd : -1; }

int ocd_stt_worker_submit(ocd_stt_worker *w, uint64_t req_id, int16_t *pcm, size_t samples) {
    if (!w) { free(pcm); return -1; }
    job *j = calloc(1, sizeof *j);
    if (!j) { free(pcm); return -1; }
    j->req_id = req_id;
    j->pcm = pcm;
    j->samples = samples;
    pthread_mutex_lock(&w->mu);
    if (w->queued >= w->queue_cap || w->stopping) {
        pthread_mutex_unlock(&w->mu);
        free(j->pcm);
        free(j);
        return -1;
    }
    if (w->in_tail) w->in_tail->next = j; else w->in_head = j;
    w->in_tail = j;
    OCD_HARNESS_WORK_BEGIN();                /* until its result is taken (harness.h) */
    ocd_activity_begin(OCD_BUSY_CALL_WORK);  /* until it is heard, or dropped (activity.h) */
    w->queued++;
    pthread_cond_signal(&w->cv);
    pthread_mutex_unlock(&w->mu);
    return 0;
}

int ocd_stt_worker_next_result(ocd_stt_worker *w, ocd_stt_result *out) {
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

int ocd_stt_worker_engine_open(ocd_stt_worker *w) {
    pthread_mutex_lock(&w->mu);
    int open = w->engine_is_open;
    pthread_mutex_unlock(&w->mu);
    return open;
}

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The harness's fixed recognizer (stt_worker.h). */
typedef struct { char *phrases; unsigned next; pthread_mutex_t mu; } harness_stt;

static harness_stt g_harness_stt = { NULL, 0, PTHREAD_MUTEX_INITIALIZER };
static int g_harness_stt_token;

static void *harness_stt_open(void *ctx, char *err, size_t errcap) {
    (void)ctx; (void)err; (void)errcap;
    return &g_harness_stt_token;
}

static void harness_stt_close(void *engine) { (void)engine; }

static int harness_stt_hear(void *engine, const int16_t *pcm, size_t samples, char **text, char *err, size_t errcap) {
    (void)engine; (void)err; (void)errcap;
    int sound = 0;
    for (size_t i = 0; i < samples && !sound; i++) sound = pcm[i] > 64 || pcm[i] < -64;
    pthread_mutex_lock(&g_harness_stt.mu);
    const char *all = g_harness_stt.phrases ? g_harness_stt.phrases : "";
    unsigned count = all[0] ? 1 : 0;
    for (const char *p = all; *p; p++) count += *p == '|';
    const char *at = all;
    size_t len = 0;
    if (sound && count) {
        unsigned k = g_harness_stt.next++ % count;
        for (unsigned i = 0; i < k; i++) at = strchr(at, '|') + 1;
        len = strcspn(at, "|");
    }
    pthread_mutex_unlock(&g_harness_stt.mu);
    *text = malloc(len + 1);
    if (!*text) return -1;
    memcpy(*text, at, len);
    (*text)[len] = '\0';
    return 0;
}

static const ocd_stt_engine g_harness_stt_engine = {
    "harness-1", "en-US", NULL, harness_stt_open, harness_stt_close, harness_stt_hear,
};

const ocd_stt_engine *ocd_stt_engine_harness(const char *phrases) {
    pthread_mutex_lock(&g_harness_stt.mu);
    free(g_harness_stt.phrases);
    g_harness_stt.phrases = phrases ? strdup(phrases) : NULL;
    g_harness_stt.next = 0;
    pthread_mutex_unlock(&g_harness_stt.mu);
    return &g_harness_stt_engine;
}
#endif
