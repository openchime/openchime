/* The stop watch (stopwatch.h). */

#include "ocd/stopwatch.h"
#include "ocs/clock.h"

#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdlib.h>
#include <time.h>

struct ocd_stopwatch {
    uint64_t        limit_ms;
    void          (*overdue)(void *ctx, const char *stage);
    void           *ctx;

    pthread_mutex_t mu;
    pthread_cond_t  cv;
    sem_t           go;
    pthread_t       thread;
    int             armed;
    int             begun, done, called;
    uint64_t        due_ms;
    const char     *stage;
};

ocd_stopwatch *ocd_stopwatch_new(uint64_t limit_ms, void (*overdue)(void *ctx, const char *stage), void *ctx) {
    if (!overdue) return NULL;
    ocd_stopwatch *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->limit_ms = limit_ms;
    w->overdue = overdue;
    w->ctx = ctx;
    w->stage = "starting to stop";
    pthread_condattr_t ca;
    if (pthread_condattr_init(&ca) != 0) { free(w); return NULL; }
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    int cv_ok = pthread_cond_init(&w->cv, &ca) == 0;
    pthread_condattr_destroy(&ca);
    if (!cv_ok) { free(w); return NULL; }
    if (pthread_mutex_init(&w->mu, NULL) != 0) { pthread_cond_destroy(&w->cv); free(w); return NULL; }
    if (sem_init(&w->go, 0, 0) != 0) {
        pthread_mutex_destroy(&w->mu);
        pthread_cond_destroy(&w->cv);
        free(w);
        return NULL;
    }
    return w;
}

void ocd_stopwatch_begin(ocd_stopwatch *w, uint64_t now_ms) {
    if (!w) return;
    pthread_mutex_lock(&w->mu);
    if (!w->begun) { w->begun = 1; w->due_ms = now_ms + w->limit_ms; }
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
}

void ocd_stopwatch_stage(ocd_stopwatch *w, const char *stage) {
    if (!w || !stage) return;
    pthread_mutex_lock(&w->mu);
    w->stage = stage;
    pthread_mutex_unlock(&w->mu);
}

void ocd_stopwatch_done(ocd_stopwatch *w) {
    if (!w) return;
    pthread_mutex_lock(&w->mu);
    w->done = 1;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
}

uint64_t ocd_stopwatch_step(ocd_stopwatch *w, uint64_t now_ms) {
    if (!w) return UINT64_MAX;
    pthread_mutex_lock(&w->mu);
    if (!w->begun || w->done || w->called) { pthread_mutex_unlock(&w->mu); return UINT64_MAX; }
    if (now_ms < w->due_ms) { uint64_t due = w->due_ms; pthread_mutex_unlock(&w->mu); return due; }
    w->called = 1;
    const char *stage = w->stage;
    pthread_mutex_unlock(&w->mu);
    w->overdue(w->ctx, stage);
    return UINT64_MAX;
}

/* The thread: wait for the trigger, then step until the stop is done or the hook called. */
static void *worker(void *arg) {
    ocd_stopwatch *w = arg;
    while (sem_wait(&w->go) != 0 && errno == EINTR) {}
    pthread_mutex_lock(&w->mu);
    int done = w->done;
    pthread_mutex_unlock(&w->mu);
    if (done) return NULL;
    ocd_stopwatch_begin(w, ocs_clock_mono_ms());
    for (;;) {
        uint64_t due = ocd_stopwatch_step(w, ocs_clock_mono_ms());
        if (due == UINT64_MAX) break;
        pthread_mutex_lock(&w->mu);
        int rc = 0;
        while (!w->done && rc != ETIMEDOUT) rc = ocs_clock_wait_until(&w->cv, &w->mu, CLOCK_MONOTONIC, due);
        pthread_mutex_unlock(&w->mu);
    }
    return NULL;
}

int ocd_stopwatch_arm(ocd_stopwatch *w) {
    if (!w || w->armed) return -1;
    if (pthread_create(&w->thread, NULL, worker, w) != 0) return -1;
    w->armed = 1;
    return 0;
}

void ocd_stopwatch_trigger(ocd_stopwatch *w) {
    if (w) sem_post(&w->go);
}

void ocd_stopwatch_free(ocd_stopwatch *w) {
    if (!w) return;
    ocd_stopwatch_done(w);
    if (w->armed) {
        sem_post(&w->go);                    /* a thread still waiting for the trigger sees done */
        pthread_join(w->thread, NULL);
    }
    sem_destroy(&w->go);
    pthread_mutex_destroy(&w->mu);
    pthread_cond_destroy(&w->cv);
    free(w);
}
