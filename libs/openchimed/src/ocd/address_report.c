/* The address report (AUTH.md §3.6). See address_report.h. The transport and the
 * signing are the push emitter's (push.h's ocd_machine_http), and each request
 * opens its own connection, so nothing is held across the wait between rounds;
 * this file is the rounds, the retries and what the answers mean. */

#include "ocs/clock.h"
#include "oct/json.h"
#include "ocd/address_report.h"
#include "ocd/harness.h"
#include "ocd/enroll.h"
#include "ocd/push.h"

#define JSMN_HEADER
#include "jsmn.h"

#include <errno.h>
#include <stdint.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct ocd_address_report {
    ocd_machine_http          *http;
    char                     *audience, *privkey, *body;
    ocd_address_report_timing  t;
    void                    (*on_round)(void *ctx);
    void                     *ctx;

    pthread_t                 thread;
    pthread_mutex_t           mu;
    pthread_cond_t            cv;
    int                       stopping;
    int                       threaded;      /* started with its thread, which stop joins */
    uint64_t                  due_ms;        /* monotonic: the next request, or the next round */
    uint64_t                  round_end_ms;  /* when the round under way gives up */
    uint64_t                  pause_ms;      /* the wait before its next retry */
    int                       in_round, refused;
};

static const ocd_address_report_timing PRODUCTION = {
    OCD_ADDRESS_FIRST_RETRY_SECS * 1000u, OCD_ADDRESS_RETRY_MAX_SECS * 1000u,
    OCD_ADDRESS_ROUND_SECS * 1000u, OCD_ADDRESS_REPEAT_SECS * 1000u,
};

static unsigned long long mono_ms(void) { return ocs_clock_mono_ms(); }

ocd_address_next ocd_address_report_disposition(int sent, int status) {
    if (!sent || status == 422 || status == 429 || status >= 500) return OCD_ADDRESS_RETRY;
    if (status >= 200 && status < 300) return OCD_ADDRESS_RECORDED;
    return OCD_ADDRESS_REFUSED;   /* any other 4xx: asking again gets the same answer */
}

int ocd_address_report_recorded(const char *resp, char *out, size_t cap) {
    if (!resp || !out || cap == 0) return -1;
    jsmn_parser p;
    jsmntok_t t[32];
    jsmn_init(&p);
    int n = jsmn_parse(&p, resp, strlen(resp), t, 32);
    if (oct_json_well_formed(t, n) != 0 || t[0].type != JSMN_OBJECT) return -1;
    for (int i = 1; i + 1 < n; i++) {
        if (t[i].type == JSMN_STRING && t[i].end - t[i].start == 7 && !memcmp(resp + t[i].start, "address", 7) &&
            t[i + 1].type == JSMN_STRING) {
            size_t len = (size_t)(t[i + 1].end - t[i + 1].start);
            if (len == 0 || len >= cap) return -1;
            /* Logged: printable ASCII only, so a reply cannot write control bytes into the log. */
            for (size_t k = 0; k < len; k++) {
                unsigned char c = (unsigned char)resp[t[i + 1].start + k];
                if (c < 0x21 || c > 0x7e || c == '\\') return -1;
            }
            memcpy(out, resp + t[i + 1].start, len);
            out[len] = '\0';
            return 0;
        }
    }
    return -1;
}

/* Wait up to `ms`, returning non-zero once stopping. Called with the lock held. */
static int wait_ms(ocd_address_report *r, unsigned long long ms) {
    uint64_t due = ocs_clock_mono_ms() + ms;
    int rc = 0;
    while (!r->stopping && rc != ETIMEDOUT)
        rc = ocs_clock_wait_until(&r->cv, &r->mu, CLOCK_MONOTONIC, due);
    return r->stopping;
}

uint64_t ocd_address_report_step(ocd_address_report *r, uint64_t now_ms) {
    if (!r) return UINT64_MAX;
    pthread_mutex_lock(&r->mu);
    while (!r->stopping && r->due_ms <= now_ms) {
        if (!r->refused && !r->in_round) {       /* a round begins */
            r->in_round = 1;
            r->round_end_ms = now_ms + r->t.round_ms;
            r->pause_ms = r->t.first_retry_ms;
        }
        if (r->in_round) {
            pthread_mutex_unlock(&r->mu);
            char resp[1024];
            int status = 0;
            int sent = ocd_machine_http_post_read(r->http, OCD_ADDRESS_REPORT_PATH, r->audience, r->privkey,
                                                 r->body, &status, resp, sizeof resp) == 0;
            ocd_address_next next = ocd_address_report_disposition(sent, status);
            pthread_mutex_lock(&r->mu);
            if (next == OCD_ADDRESS_RECORDED) {
                char addr[300];
                if (ocd_address_report_recorded(resp, addr, sizeof addr) == 0)
                    fprintf(stderr, "openchimed: central recorded this workspace's address (%s)\n", addr);
                else
                    fprintf(stderr, "openchimed: central recorded the address this server is reached at\n");
            } else if (next == OCD_ADDRESS_REFUSED) {
                fprintf(stderr, "openchimed: central refused this workspace's address report (HTTP %d); "
                                "reporting again on next start\n", status);
                r->refused = 1;
            } else if (now_ms >= r->round_end_ms) {
                fprintf(stderr, "openchimed: central could not record this workspace's address; "
                                "trying again in %u minutes\n", r->t.repeat_ms / 60000u);
            } else {
                /* Tried again after a pause, the pause doubling up to the most. */
                r->due_ms = now_ms + r->pause_ms;
                r->pause_ms = r->pause_ms * 2 > r->t.retry_max_ms ? r->t.retry_max_ms : r->pause_ms * 2;
                continue;
            }
            r->in_round = 0;
        }
        /* The round is over: the hook, then the next round a repeat on. */
        if (r->on_round) {
            pthread_mutex_unlock(&r->mu);
            r->on_round(r->ctx);
            pthread_mutex_lock(&r->mu);
        }
        if (r->refused && !r->on_round) { r->due_ms = UINT64_MAX; break; }   /* nothing left until the next start */
        r->due_ms = now_ms + r->t.repeat_ms;
    }
    uint64_t due = r->stopping ? UINT64_MAX : r->due_ms;
    pthread_mutex_unlock(&r->mu);
    return due;
}

/* The thread: a step, then a sleep until the next request or round is due. */
static void *worker(void *arg) {
    ocd_address_report *r = arg;
    int first = 1;
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    /* A step can need the listener (central proves the address by dialling
     * the box's /enroll-proof), which the loop serves only once the advance
     * that woke this thread returns: so an advance does not wait for it, and
     * each step counts as work instead, as the certificate worker's does. */
    ocs_clock_settle_exempt_harness();
#endif
    pthread_mutex_lock(&r->mu);
    while (!r->stopping) {
        pthread_mutex_unlock(&r->mu);
        if (!first) OCD_HARNESS_WORK_BEGIN();
        uint64_t due = ocd_address_report_step(r, mono_ms());
        OCD_HARNESS_WORK_END();                  /* this step's work is done (harness.h) */
        first = 0;
        pthread_mutex_lock(&r->mu);
        if (due == UINT64_MAX) break;
        uint64_t now = mono_ms();
        if (due > now && wait_ms(r, due - now)) break;
    }
    pthread_mutex_unlock(&r->mu);
    if (first) OCD_HARNESS_WORK_END();       /* stopped before its first step */
    return NULL;
}

ocd_address_report *ocd_address_report_new(const char *enroll_url, const char *audience,
                                         const char *privkey_pem, const char *body,
                                         const ocd_address_report_timing *timing,
                                         void (*on_round)(void *ctx), void *ctx) {
    if (!enroll_url || !*enroll_url || !audience || !privkey_pem || !body) return NULL;
    ocd_address_report *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->t = timing ? *timing : PRODUCTION;
    r->on_round = on_round;
    r->ctx = ctx;
    if (r->t.first_retry_ms == 0) r->t.first_retry_ms = 1;
    if (r->t.retry_max_ms < r->t.first_retry_ms) r->t.retry_max_ms = r->t.first_retry_ms;
    r->due_ms = mono_ms();                  /* the first round at once */
    r->audience = strdup(audience);
    r->privkey  = strdup(privkey_pem);
    r->body     = strdup(body);
    r->http     = ocd_machine_http_open(enroll_url);
    if (!r->audience || !r->privkey || !r->body || !r->http) goto fail;

    pthread_condattr_t ca;
    if (pthread_condattr_init(&ca) != 0) goto fail;
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    int cv_ok = pthread_cond_init(&r->cv, &ca) == 0;
    pthread_condattr_destroy(&ca);
    if (!cv_ok) goto fail;
    if (pthread_mutex_init(&r->mu, NULL) != 0) { pthread_cond_destroy(&r->cv); goto fail; }
    return r;

fail:
    ocd_machine_http_close(r->http);
    free(r->audience);
    free(r->privkey);
    free(r->body);
    free(r);
    return NULL;
}

ocd_address_report *ocd_address_report_start(const char *enroll_url, const char *audience,
                                           const char *privkey_pem, const char *body,
                                           const ocd_address_report_timing *timing,
                                           void (*on_round)(void *ctx), void *ctx) {
    ocd_address_report *r = ocd_address_report_new(enroll_url, audience, privkey_pem, body, timing,
                                                  on_round, ctx);
    if (!r) return NULL;
    OCD_HARNESS_WORK_BEGIN();                /* until its first step is done (harness.h) */
    if (pthread_create(&r->thread, NULL, worker, r) != 0) {
        OCD_HARNESS_WORK_END();
        ocd_address_report_stop(r);
        return NULL;
    }
    r->threaded = 1;
    return r;
}

void ocd_address_report_stop(ocd_address_report *r) {
    if (!r) return;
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
    free(r->body);
    free(r);
}
