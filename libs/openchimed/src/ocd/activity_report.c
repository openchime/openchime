/* The activity report (AUTH.md §3.6). See activity_report.h. The transport and
 * the signing are the push emitter's (push.h's ocd_machine_http), the answers
 * the address report's; this file is when a report is sent. */

#include "ocd/activity_report.h"
#include "ocd/activity.h"
#include "ocd/address_report.h"
#include "ocd/harness.h"
#include "ocd/push.h"
#include "ocs/clock.h"
#include "ocw/central.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct ocd_activity_report {
    ocd_machine_http           *http;
    char                       *audience, *privkey;
    ocd_activity_report_timing  t;

    pthread_t                   thread;
    pthread_mutex_t             mu;
    pthread_cond_t              cv;
    int                         stopping;
    int                         threaded;
    int                         changed;       /* went idle or busy since the last report */
    int                         told, ended;   /* counted until a step looks (harness.h); the thread is over */
    int                         retrying;      /* the last report failed: due_ms is its retry */
    int                         refused;
    uint64_t                    due_ms;        /* monotonic: the next report */
    uint64_t                    pause_ms;      /* the wait before the next retry */
};

static const ocd_activity_report_timing PRODUCTION = {
    OCD_ACTIVITY_REPORT_SECS * 1000u, OCD_ACTIVITY_FIRST_RETRY_SECS * 1000u,
    OCD_ACTIVITY_RETRY_MAX_SECS * 1000u,
};

/* The activity's watcher: the daemon went idle or busy, so a report is due now,
 * unless one failed and its retry is already waiting. */
static void on_change(void *ctx) {
    ocd_activity_report *r = ctx;
    pthread_mutex_lock(&r->mu);
    r->changed = 1;
    if (r->threaded && !r->ended && !r->retrying && !r->told) { r->told = 1; OCD_HARNESS_WORK_BEGIN(); }   /* until a step has looked (harness.h) */
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
}

uint64_t ocd_activity_report_step(ocd_activity_report *r, uint64_t now_ms) {
    if (!r) return UINT64_MAX;
    /* A look at the activity first: a request that stopped counting is a change. */
    ocd_activity_snap s;
    ocd_activity_snapshot(&s);
    pthread_mutex_lock(&r->mu);
    if (r->changed && !r->retrying && !r->refused) r->due_ms = now_ms;
    while (!r->stopping && !r->refused && r->due_ms <= now_ms) {
        r->changed = 0;
        pthread_mutex_unlock(&r->mu);
        ocd_activity_snapshot(&s);
        char body[512];
        int status = 0, sent = 0;
        if (ocd_activity_body(&s, body, sizeof body) > 0)
            sent = ocd_machine_http_post(r->http, OCW_CENTRAL_ACTIVITY, r->audience, r->privkey, body,
                                         &status) == 0;
        ocd_address_next next = ocd_address_report_disposition(sent, status);
        pthread_mutex_lock(&r->mu);
        if (next == OCD_ADDRESS_RECORDED) {
            r->retrying = 0;
            r->due_ms = now_ms + r->t.interval_ms;
        } else if (next == OCD_ADDRESS_REFUSED) {
            fprintf(stderr, "openchimed: central refused this workspace's activity report (HTTP %d); "
                            "reporting again on next start\n", status);
            r->refused = 1;
        } else {
            if (!r->retrying) {
                r->retrying = 1;
                r->pause_ms = r->t.first_retry_ms;
                fprintf(stderr, "openchimed: central did not take this workspace's activity report; "
                                "trying again\n");
            }
            r->due_ms = now_ms + r->pause_ms;
            r->pause_ms = r->pause_ms * 2 > r->t.retry_max_ms ? r->t.retry_max_ms : r->pause_ms * 2;
        }
    }
    uint64_t due = (r->stopping || r->refused) ? UINT64_MAX : r->due_ms;
    pthread_mutex_unlock(&r->mu);
    if (due != UINT64_MAX) {
        uint64_t quiet = ocd_activity_quiet_at_ms();    /* when it may go idle on its own */
        if (quiet < due) due = quiet;
    }
    return due;
}

/* The thread: a step, then a sleep until the next is due or the activity changes. */
static void *worker(void *arg) {
    ocd_activity_report *r = arg;
    int counted = 1;                         /* the start's step, by who started it (harness.h) */
    pthread_mutex_lock(&r->mu);
    while (!r->stopping) {
        pthread_mutex_unlock(&r->mu);
        uint64_t due = ocd_activity_report_step(r, ocs_clock_mono_ms());
        if (counted) { counted = 0; OCD_HARNESS_WORK_END(); }
        pthread_mutex_lock(&r->mu);
        if (due == UINT64_MAX) break;
        int rc = 0;
        while (!r->stopping && !(r->changed && !r->retrying) && rc != ETIMEDOUT)
            rc = ocs_clock_wait_until(&r->cv, &r->mu, CLOCK_MONOTONIC, due);
        counted = r->told;
        r->told = 0;
    }
    r->ended = 1;                            /* a change after this is no step's */
    if (r->told) { r->told = 0; OCD_HARNESS_WORK_END(); }
    pthread_mutex_unlock(&r->mu);
    if (counted) OCD_HARNESS_WORK_END();
    return NULL;
}

ocd_activity_report *ocd_activity_report_new(const char *enroll_url, const char *audience,
                                            const char *privkey_pem,
                                            const ocd_activity_report_timing *timing) {
    if (!enroll_url || !*enroll_url || !audience || !privkey_pem) return NULL;
    ocd_activity_report *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->t = timing ? *timing : PRODUCTION;
    if (r->t.first_retry_ms == 0) r->t.first_retry_ms = 1;
    if (r->t.retry_max_ms < r->t.first_retry_ms) r->t.retry_max_ms = r->t.first_retry_ms;
    if (r->t.interval_ms == 0) r->t.interval_ms = 1;
    r->due_ms = ocs_clock_mono_ms();        /* the first report at once */
    r->audience = strdup(audience);
    r->privkey  = strdup(privkey_pem);
    r->http     = ocd_machine_http_open(enroll_url);
    if (!r->audience || !r->privkey || !r->http) goto fail;

    pthread_condattr_t ca;
    if (pthread_condattr_init(&ca) != 0) goto fail;
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    int cv_ok = pthread_cond_init(&r->cv, &ca) == 0;
    pthread_condattr_destroy(&ca);
    if (!cv_ok) goto fail;
    if (pthread_mutex_init(&r->mu, NULL) != 0) { pthread_cond_destroy(&r->cv); goto fail; }
    ocd_activity_watch(on_change, r);
    return r;

fail:
    ocd_machine_http_close(r->http);
    free(r->audience);
    free(r->privkey);
    free(r);
    return NULL;
}

ocd_activity_report *ocd_activity_report_start(const char *enroll_url, const char *audience,
                                              const char *privkey_pem,
                                              const ocd_activity_report_timing *timing) {
    ocd_activity_report *r = ocd_activity_report_new(enroll_url, audience, privkey_pem, timing);
    if (!r) return NULL;
    OCD_HARNESS_WORK_BEGIN();                /* until its first step is done (harness.h) */
    if (pthread_create(&r->thread, NULL, worker, r) != 0) {
        OCD_HARNESS_WORK_END();
        ocd_activity_report_stop(r);
        return NULL;
    }
    r->threaded = 1;
    return r;
}

void ocd_activity_report_stop(ocd_activity_report *r) {
    if (!r) return;
    ocd_activity_watch(NULL, NULL);          /* no change calls into a report going away */
    pthread_mutex_lock(&r->mu);
    r->stopping = 1;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
    if (r->threaded) pthread_join(r->thread, NULL);
    pthread_cond_destroy(&r->cv);
    pthread_mutex_destroy(&r->mu);
    ocd_machine_http_close(r->http);
    free(r->audience);
    free(r->privkey);
    free(r);
}
