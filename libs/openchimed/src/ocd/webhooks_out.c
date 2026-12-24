/* Outgoing webhooks' delivery worker (webhooks_out.h, docs/details/WEBHOOKS.md). */
#include "ocs/clock.h"
#include "ocd/activity.h"
#include "ocd/webhooks_out.h"
#include "ocd/harness.h"

#include "ocd/auth.h"           /* ocd_rand_bytes */
#include "ocd/https_client.h"
#include "ocd/unfurl.h"         /* ocd_unfurl_url_public */
#include "ocd/widget.h"         /* OCD_WIDGET_VOUCH_MS, ocd_widget_vouched */
#include "oct/json.h"

#include <errno.h>
#include <mbedtls/md.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#define OWH_RESULTS_MAX 256

typedef struct task {
    int           check;            /* an endpoint check, not a delivery */
    int           vouch;            /* a widget's verification: url, body, its secret's text */
    int           run;              /* an app's command or shortcut: url, body (a form), its secret's text */
    char         *body, *secret_text;
    ocd_outwh_due  d;                /* a delivery: its strings heap */
    char          last_reason[24];  /* why the attempt before failed */
    uint64_t      tag;              /* a check's */
    char         *url;              /* a check's, heap */
    uint8_t       secret[OCD_OUTWH_SECRET_LEN];
    struct task  *next;
} task;

struct ocd_webhooks_out {
    uint8_t         key[OCD_FACTOR_KEY_LEN];
    ocd_owh_sender   send;
    ocd_owh_clock    clock;
    void           *ctx;
    int             evfd;

    pthread_t       thread;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    task           *head, *tail;
    int             pending;        /* deliveries handed over, not finished */
    ocd_owh_result   results[OWH_RESULTS_MAX];
    int             r_head, r_count;
    int             stopping;
    int             threaded;       /* started with its thread, which stop joins */
};

void ocd_owh_secret_text(const uint8_t raw[OCD_OUTWH_SECRET_LEN], char out[2 * OCD_OUTWH_SECRET_LEN + 1]) {
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < OCD_OUTWH_SECRET_LEN; i++) {
        out[2 * i] = hx[raw[i] >> 4];
        out[2 * i + 1] = hx[raw[i] & 15];
    }
    out[2 * OCD_OUTWH_SECRET_LEN] = '\0';
}

int ocd_owh_sign(const char *secret_text, uint64_t ts, const char *body, size_t len, char out[3 + 64 + 1]) {
    const mbedtls_md_info_t *sha = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    mbedtls_md_context_t ctx;
    unsigned char mac[32];
    char pre[32];
    int pn = snprintf(pre, sizeof pre, "v0:%llu:", (unsigned long long)ts);
    if (!sha || pn < 0 || (size_t)pn >= sizeof pre) return -1;
    mbedtls_md_init(&ctx);
    int rc = mbedtls_md_setup(&ctx, sha, 1) != 0 ||
             mbedtls_md_hmac_starts(&ctx, (const unsigned char *)secret_text, strlen(secret_text)) != 0 ||
             mbedtls_md_hmac_update(&ctx, (const unsigned char *)pre, (size_t)pn) != 0 ||
             mbedtls_md_hmac_update(&ctx, (const unsigned char *)body, len) != 0 ||
             mbedtls_md_hmac_finish(&ctx, mac) != 0;
    mbedtls_md_free(&ctx);
    if (rc) return -1;
    static const char hx[] = "0123456789abcdef";
    memcpy(out, "v0=", 3);
    for (size_t i = 0; i < sizeof mac; i++) {
        out[3 + 2 * i] = hx[mac[i] >> 4];
        out[3 + 2 * i + 1] = hx[mac[i] & 15];
    }
    out[3 + 64] = '\0';
    return 0;
}

int ocd_owh_echoes(const char *body, size_t len, const char *challenge) {
    if (!body || !challenge || !*challenge) return 0;
    size_t s = 0, e = len;
    while (s < e && (body[s] == ' ' || body[s] == '\r' || body[s] == '\n' || body[s] == '\t')) s++;
    while (e > s && (body[e - 1] == ' ' || body[e - 1] == '\r' || body[e - 1] == '\n' || body[e - 1] == '\t')) e--;
    size_t cl = strlen(challenge);
    if (e - s == cl && memcmp(body + s, challenge, cl) == 0) return 1;
    if (e > s && body[s] == '{') {
        oct_json d;
        if (oct_json_parse(&d, body + s, e - s) != 0) return 0;
        char got[128];
        int ok = oct_json_get_str(&d, 0, "challenge", got, sizeof got) == 0 && strcmp(got, challenge) == 0;
        oct_json_free(&d);
        return ok;
    }
    return 0;
}

/* ---- the real sender and clock ---- */

static int https_send(void *ctx, const char *url, const char *headers, const char *body, size_t len,
                      int timeout_ms, ocd_owh_reply *out) {
    (void)ctx;
    memset(out, 0, sizeof *out);
    ocd_https_resp r;
    char err[256] = "";
    errno = 0;
    /* A form's own Content-Type rides in `headers`. */
    const char *ctype = strstr(headers, "Content-Type:") ? NULL : "application/json";
    if (ocd_https_request("POST", url, ctype, body, len, headers, timeout_ms, &r, err, sizeof err) != 0) {
        int e = errno;
        out->timed_out = (e == EAGAIN || e == EWOULDBLOCK || e == ETIMEDOUT) && strncmp(err, "read from", 9) == 0;
        return -1;
    }
    out->status = r.status;
    char nr[8];
    out->no_retry = ocd_https_header(&r, "X-Slack-No-Retry", nr, sizeof nr) == 1 && !strcmp(nr, "1");
    out->body = r.body;           /* taken over */
    out->body_len = r.body_len;
    r.body = NULL;
    ocd_https_resp_free(&r);
    return 0;
}

static uint64_t real_clock(void *ctx) {
    (void)ctx;
    return ocs_clock_wall_ms();
}

/* ---- the worker ---- */

static void wipe(void *p, size_t n) {
    for (volatile unsigned char *z = p; n--; z++) *z = 0;
}

static void push_result(ocd_webhooks_out *o, const ocd_owh_result *res) {
    pthread_mutex_lock(&o->mu);
    if (o->r_count < OWH_RESULTS_MAX) {
        o->results[(o->r_head + o->r_count) % OWH_RESULTS_MAX] = *res;
        o->r_count++;
    } else {
        free(res->body);                     /* no room: its result is dropped, and its work done */
        OCD_HARNESS_WORK_END(); ocd_activity_end(OCD_BUSY_OUTGOING);
    }
    pthread_mutex_unlock(&o->mu);
    uint64_t one = 1;
    ssize_t wr = write(o->evfd, &one, sizeof one);
    (void)wr;
}

/* POST `body`, signed with `secret` (its text); `retry` the headers a retry
 * adds, or "". 1 when a 2xx came back, else 0 with the retry reason, and the
 * reply's body when `reply` asks for it. */
static int post_signed(ocd_webhooks_out *o, uint64_t now_ms, const char *url, const char *secret, const char *body, size_t len,
                       const char *retry, int timeout_ms, char reason[24], ocd_owh_reply *keep) {
    uint64_t ts = now_ms / 1000u;
    char sig[3 + 64 + 1];
    if (ocd_owh_sign(secret, ts, body, len, sig) != 0) { snprintf(reason, 24, "connection_failed"); return 0; }
    char headers[512];
    snprintf(headers, sizeof headers, "X-Slack-Request-Timestamp: %llu\r\nX-Slack-Signature: %s\r\n%s",
             (unsigned long long)ts, sig, retry);
    ocd_owh_reply rep;
    memset(&rep, 0, sizeof rep);
    int sent = o->send(o->ctx, url, headers, body, len, timeout_ms, &rep);
    int ok = sent == 0 && rep.status >= 200 && rep.status < 300;
    if (!ok) snprintf(reason, 24, "%s", sent != 0 ? (rep.timed_out ? "http_timeout" : "connection_failed")
                                       : rep.no_retry ? OCD_OUTWH_NO_RETRY : "http_error");
    if (keep) *keep = rep;
    else free(rep.body);
    return ok;
}

static void run_delivery(ocd_webhooks_out *o, task *t, uint64_t now_ms) {
    ocd_owh_result res;
    memset(&res, 0, sizeof res);
    res.delivery = t->d.id;
    res.app = t->d.app;
    uint8_t raw[OCD_OUTWH_SECRET_LEN];
    char secret[sizeof t->d.app_secret > 2 * OCD_OUTWH_SECRET_LEN + 1 ? sizeof t->d.app_secret : 2 * OCD_OUTWH_SECRET_LEN + 1];
    if (t->d.app) {
        /* An app's event: signed with its own secret (APPS.md §5.2). */
        snprintf(secret, sizeof secret, "%s", t->d.app_secret);
        wipe(t->d.app_secret, sizeof t->d.app_secret);
        if (!secret[0]) {
            snprintf(res.reason, sizeof res.reason, "connection_failed");
            push_result(o, &res);
            return;
        }
    } else if (ocd_factor_open(o->key, t->d.webhook_id, t->d.sealed, t->d.sealed_len, raw) != 0) {
        snprintf(res.reason, sizeof res.reason, "connection_failed");   /* nothing can be signed */
        push_result(o, &res);
        return;
    }
    if (!t->d.app) ocd_owh_secret_text(raw, secret);
    wipe(raw, sizeof raw);
    char retry[96] = "";
    if (t->d.attempts)
        snprintf(retry, sizeof retry, "X-Slack-Retry-Num: %u\r\nX-Slack-Retry-Reason: %s\r\n",
                 (unsigned)t->d.attempts, t->last_reason[0] ? t->last_reason : "http_error");
    res.ok = post_signed(o, now_ms, t->d.url, secret, t->d.payload, strlen(t->d.payload), retry, OCD_OUTWH_TIMEOUT_MS, res.reason, NULL);
    wipe(secret, sizeof secret);
    push_result(o, &res);
}

static void run_check(ocd_webhooks_out *o, task *t, uint64_t now_ms) {
    ocd_owh_result res;
    memset(&res, 0, sizeof res);
    res.check_tag = t->tag;
    uint8_t rnd[16];
    char challenge[2 * sizeof rnd + 1], secret[2 * OCD_OUTWH_SECRET_LEN + 1], body[96];
    if (ocd_rand_bytes(rnd, sizeof rnd) == 0) {
        for (size_t i = 0; i < sizeof rnd; i++) snprintf(challenge + 2 * i, 3, "%02x", rnd[i]);
        int n = snprintf(body, sizeof body, "{\"type\":\"url_verification\",\"challenge\":\"%s\"}", challenge);
        ocd_owh_secret_text(t->secret, secret);
        ocd_owh_reply rep;
        memset(&rep, 0, sizeof rep);
        if (post_signed(o, now_ms, t->url, secret, body, (size_t)n, "", OCD_OUTWH_TIMEOUT_MS, res.reason, &rep))
            res.ok = ocd_owh_echoes(rep.body, rep.body ? rep.body_len : 0, challenge);
        free(rep.body);
        wipe(secret, sizeof secret);
    }
    push_result(o, &res);
}

/* A widget's verification: only at a public address, unless a test stands in for the network. */
static void run_vouch(ocd_webhooks_out *o, task *t, uint64_t now_ms) {
    ocd_owh_result res;
    memset(&res, 0, sizeof res);
    res.vouch = 1;
    res.check_tag = t->tag;
    if (o->send != https_send || ocd_unfurl_url_public(t->url)) {
        ocd_owh_reply rep;
        memset(&rep, 0, sizeof rep);
        if (post_signed(o, now_ms, t->url, t->secret_text, t->body, strlen(t->body), "", OCD_WIDGET_VOUCH_MS, res.reason, &rep))
            res.ok = ocd_widget_vouched(rep.body, rep.body ? rep.body_len : 0);
        free(rep.body);
    } else snprintf(res.reason, sizeof res.reason, "private_address");
    push_result(o, &res);
}

/* An app's command or shortcut: its answer kept for the loop. */
static void run_app(ocd_webhooks_out *o, task *t, uint64_t now_ms) {
    ocd_owh_result res;
    memset(&res, 0, sizeof res);
    res.run = 1;
    res.check_tag = t->tag;
    ocd_owh_reply rep;
    memset(&rep, 0, sizeof rep);
    if (post_signed(o, now_ms, t->url, t->secret_text, t->body, strlen(t->body),
                    "Content-Type: application/x-www-form-urlencoded\r\n", OCD_OUTWH_TIMEOUT_MS, res.reason, &rep)) {
        res.ok = 1;
        res.body = rep.body;           /* taken over */
        rep.body = NULL;
    }
    free(rep.body);
    push_result(o, &res);
}

static void task_free(task *t) {
    if (!t) return;
    free(t->body);
    if (t->secret_text) { wipe(t->secret_text, strlen(t->secret_text)); free(t->secret_text); }
    free(t->d.url); free(t->d.event_id); free(t->d.payload);
    wipe(t->d.app_secret, sizeof t->d.app_secret);
    free(t->url);
    wipe(t->secret, sizeof t->secret);
    free(t);
}

int ocd_webhooks_out_step(ocd_webhooks_out *o, uint64_t now_ms) {
    if (!o) return 0;
    int done = 0;
    for (;;) {
        pthread_mutex_lock(&o->mu);
        task *t = o->stopping ? NULL : o->head;
        if (t) {
            o->head = t->next;
            if (!o->head) o->tail = NULL;
        }
        pthread_mutex_unlock(&o->mu);
        if (!t) break;
        if (t->run) run_app(o, t, now_ms);
        else if (t->vouch) run_vouch(o, t, now_ms);
        else if (t->check) run_check(o, t, now_ms);
        else run_delivery(o, t, now_ms);
        if (!t->check && !t->vouch && !t->run) {
            pthread_mutex_lock(&o->mu);
            o->pending--;
            pthread_mutex_unlock(&o->mu);
        }
        task_free(t);
        done++;
    }
    return done;
}

/* The thread: asleep until something is queued, then a step. */
static void *worker_main(void *arg) {
    ocd_webhooks_out *o = arg;
    pthread_mutex_lock(&o->mu);
    for (;;) {
        while (!o->head && !o->stopping) pthread_cond_wait(&o->cv, &o->mu);
        if (o->stopping) break;
        pthread_mutex_unlock(&o->mu);
        ocd_webhooks_out_step(o, o->clock(o->ctx));
        pthread_mutex_lock(&o->mu);
    }
    pthread_mutex_unlock(&o->mu);
    return NULL;
}

ocd_webhooks_out *ocd_webhooks_out_new(const uint8_t key[OCD_FACTOR_KEY_LEN], ocd_owh_sender send,
                                     ocd_owh_clock clock, void *ctx) {
    if (!key) return NULL;
    ocd_webhooks_out *o = calloc(1, sizeof *o);
    if (!o) return NULL;
    memcpy(o->key, key, sizeof o->key);
    o->send = send ? send : https_send;
    o->clock = clock ? clock : real_clock;
    o->ctx = ctx;
    o->evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    pthread_mutex_init(&o->mu, NULL);
    pthread_cond_init(&o->cv, NULL);
    if (o->evfd < 0) {
        pthread_mutex_destroy(&o->mu);
        pthread_cond_destroy(&o->cv);
        wipe(o->key, sizeof o->key);
        free(o);
        return NULL;
    }
    return o;
}

ocd_webhooks_out *ocd_webhooks_out_start(const uint8_t key[OCD_FACTOR_KEY_LEN], ocd_owh_sender send,
                                       ocd_owh_clock clock, void *ctx) {
    ocd_webhooks_out *o = ocd_webhooks_out_new(key, send, clock, ctx);
    if (!o) return NULL;
    if (pthread_create(&o->thread, NULL, worker_main, o) != 0) {
        ocd_webhooks_out_stop(o);
        return NULL;
    }
    o->threaded = 1;
    return o;
}

int ocd_webhooks_out_eventfd(ocd_webhooks_out *o) { return o ? o->evfd : -1; }

int ocd_webhooks_out_pending(ocd_webhooks_out *o) {
    if (!o) return 0;
    pthread_mutex_lock(&o->mu);
    int n = o->pending;
    pthread_mutex_unlock(&o->mu);
    return n;
}

/* Queue `t`: a check goes first, so a person creating a webhook does not wait
 * behind the deliveries. */
static void enqueue(ocd_webhooks_out *o, task *t) {
    pthread_mutex_lock(&o->mu);
    if (o->stopping) { pthread_mutex_unlock(&o->mu); task_free(t); return; }
    if (t->check || t->vouch || t->run) {     /* ahead of deliveries, and not one of them */
        t->next = o->head;
        o->head = t;
        if (!o->tail) o->tail = t;
    } else {
        if (o->tail) o->tail->next = t; else o->head = t;
        o->tail = t;
        o->pending++;
    }
    OCD_HARNESS_WORK_BEGIN(); ocd_activity_begin(OCD_BUSY_OUTGOING);   /* until its result is taken (harness.h) */
    pthread_cond_signal(&o->cv);
    pthread_mutex_unlock(&o->mu);
}

void ocd_webhooks_out_deliver(ocd_webhooks_out *o, const ocd_outwh_due *d) {
    if (!o || !d || !d->url || !d->payload) return;
    task *t = calloc(1, sizeof *t);
    if (!t) return;
    t->d = *d;
    t->d.url = strdup(d->url);
    t->d.event_id = d->event_id ? strdup(d->event_id) : NULL;
    t->d.payload = strdup(d->payload);
    snprintf(t->last_reason, sizeof t->last_reason, "%s", d->last_reason);
    if (!t->d.url || !t->d.payload) { task_free(t); return; }
    enqueue(o, t);
}

void ocd_webhooks_out_check(ocd_webhooks_out *o, uint64_t tag, const char *url,
                           const uint8_t secret[OCD_OUTWH_SECRET_LEN]) {
    if (!o || !url) return;
    task *t = calloc(1, sizeof *t);
    if (!t) return;
    t->check = 1;
    t->tag = tag;
    t->url = strdup(url);
    memcpy(t->secret, secret, sizeof t->secret);
    if (!t->url) { task_free(t); return; }
    enqueue(o, t);
}

void ocd_webhooks_out_vouch(ocd_webhooks_out *o, uint64_t tag, const char *url, const char *secret, const char *body) {
    if (!o || !url || !secret || !body) return;
    task *t = calloc(1, sizeof *t);
    if (!t) return;
    t->vouch = 1;
    t->tag = tag;
    t->url = strdup(url);
    t->body = strdup(body);
    t->secret_text = strdup(secret);
    if (!t->url || !t->body || !t->secret_text) { task_free(t); return; }
    enqueue(o, t);
}

void ocd_webhooks_out_run(ocd_webhooks_out *o, uint64_t tag, const char *url, const char *secret, const char *form) {
    if (!o || !url || !secret || !form) return;
    task *t = calloc(1, sizeof *t);
    if (!t) return;
    t->run = 1;
    t->tag = tag;
    t->url = strdup(url);
    t->body = strdup(form);
    t->secret_text = strdup(secret);
    if (!t->url || !t->body || !t->secret_text) { task_free(t); return; }
    enqueue(o, t);
}

int ocd_webhooks_out_next(ocd_webhooks_out *o, ocd_owh_result *r) {
    if (!o) return 0;
    pthread_mutex_lock(&o->mu);
    int got = o->r_count > 0;
    if (got) {
        *r = o->results[o->r_head];
        o->r_head = (o->r_head + 1) % OWH_RESULTS_MAX;
        o->r_count--;
        OCD_HARNESS_WORK_END(); ocd_activity_end(OCD_BUSY_OUTGOING);
    }
    pthread_mutex_unlock(&o->mu);
    return got;
}

void ocd_webhooks_out_stop(ocd_webhooks_out *o) {
    if (!o) return;
    pthread_mutex_lock(&o->mu);
    o->stopping = 1;
    pthread_cond_broadcast(&o->cv);
    pthread_mutex_unlock(&o->mu);
    if (o->threaded) pthread_join(o->thread, NULL);
    for (task *t = o->head, *n; t; t = n) { n = t->next; task_free(t); OCD_HARNESS_WORK_END(); ocd_activity_end(OCD_BUSY_OUTGOING); }
    for (int i = 0; i < o->r_count; i++) {
        free(o->results[(o->r_head + i) % OWH_RESULTS_MAX].body);
        OCD_HARNESS_WORK_END(); ocd_activity_end(OCD_BUSY_OUTGOING);
    }
    close(o->evfd);
    pthread_mutex_destroy(&o->mu);
    pthread_cond_destroy(&o->cv);
    wipe(o->key, sizeof o->key);
    free(o);
}
