/* The feed worker (feed_worker.h). */

#include "ocd/feed_worker.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocd/harness.h"
#include "ocn/tls.h"

struct ocd_feed_worker {
    ocd_dbwriter   *dbw;
    ocd_feed_fetch  fetch;
    void           *ctx;
    ocn_tls_client  tls;
    int             tls_ok;
    pthread_t       th;
    int             started;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int             stop;
    int             depth;          /* queued and in flight */
    struct fw_task { struct fw_task *next; ocd_feed_due d; } *head, *tail;
};

void ocd_feed_request_headers(const ocd_feed_due *d, char *out, size_t cap) {
    if (!cap) return;
    out[0] = '\0';
    size_t o = 0;
    /* A validator with a line break in it is no validator: it is not sent. */
    if (d->etag[0] && !strpbrk(d->etag, "\r\n")) {
        int n = snprintf(out + o, cap - o, "If-None-Match: %s\r\n", d->etag);
        if (n > 0 && (size_t)n < cap - o) o += (size_t)n; else out[o] = '\0';
    }
    if (d->last_modified[0] && !strpbrk(d->last_modified, "\r\n")) {
        int n = snprintf(out + o, cap - o, "If-Modified-Since: %s\r\n", d->last_modified);
        if (n > 0 && (size_t)n < cap - o) o += (size_t)n; else out[o] = '\0';
    }
}

ocd_job *ocd_feed_store_job(const ocd_feed_due *d, int fetched, const ocd_public_resp *r) {
    ocd_job *j = ocd_job_new(OCD_JOB_FEED_STORE, 0);
    if (!j) return NULL;
    j->feed_id = d->feed_id;
    j->feed_outcome = OCD_FEED_FAILED;
    if (!fetched || !r) return j;
    if (r->status == 304) {
        j->feed_outcome = OCD_FEED_UNCHANGED;
        return j;
    }
    if (r->status != 200 || r->truncated || !r->body) return j;
    ocd_feed *f = calloc(1, sizeof *f);
    if (!f) return j;
    if (ocd_feed_parse(r->body, r->len, f) != 0) { free(f); return j; }
    j->feed_outcome = OCD_FEED_OK;
    j->feed_etag = strdup(r->etag);
    j->feed_lm = strdup(r->last_modified);
    j->feed_title = strdup(f->title);
    if (f->n > 0) j->feed_last_item = strdup(f->items[0].id);
    int n = 0, more = 0;
    ocd_feed_new_items(f, d->last_item, &n, &more);
    if (n > 0) {
        j->feed_posts = calloc((size_t)n, sizeof *j->feed_posts);
        char body[OCW_FEED_TITLE_MAX + OCW_FEED_URL_MAX + sizeof f->items[0].summary + 16];
        for (int i = 0; j->feed_posts && i < n; i++) {
            size_t bl = ocd_feed_item_body(&f->items[n - 1 - i], body, sizeof body);   /* oldest first */
            j->feed_posts[i] = strndup(body, bl);
            j->feed_n_posts = i + 1;
        }
    }
    j->feed_more = more;
    free(f);
    return j;
}

static int real_fetch(void *ctx, const char *url, const char *extra, ocd_public_resp *out) {
    ocd_feed_worker *w = ctx;
    return ocd_public_get(w->tls_ok ? &w->tls : NULL, url,
                          "application/rss+xml, application/atom+xml, application/xml;q=0.9, text/xml;q=0.9, */*;q=0.5",
                          extra, OCD_FEED_MAX_BYTES, OCD_FEED_TIMEOUT_MS, out);
}

static void run(ocd_feed_worker *w, const ocd_feed_due *d) {
    char extra[512];
    ocd_feed_request_headers(d, extra, sizeof extra);
    ocd_public_resp r;
    memset(&r, 0, sizeof r);
    int got = w->fetch(w->fetch == real_fetch ? (void *)w : w->ctx, d->url, extra, &r) == 0;
    ocd_job *j = ocd_feed_store_job(d, got, &r);
    ocd_public_resp_free(&r);
    if (j) ocd_dbwriter_submit(w->dbw, j);
}

static void *worker_main(void *arg) {
    ocd_feed_worker *w = arg;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        while (!w->stop && !w->head) pthread_cond_wait(&w->cv, &w->mu);
        if (w->stop) { pthread_mutex_unlock(&w->mu); break; }
        struct fw_task *t = w->head;
        w->head = t->next;
        if (!w->head) w->tail = NULL;
        pthread_mutex_unlock(&w->mu);
        run(w, &t->d);
        free(t);
        pthread_mutex_lock(&w->mu);
        w->depth--;
        pthread_mutex_unlock(&w->mu);
        OCD_HARNESS_WORK_END();
    }
    return NULL;
}

/* The worker without its thread, `fetch` NULL the real one. */
static ocd_feed_worker *fw_make(ocd_dbwriter *dbw, ocd_feed_fetch fetch, void *ctx) {
    if (!dbw) return NULL;
    ocd_feed_worker *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->dbw = dbw;
    w->fetch = fetch ? fetch : real_fetch;
    w->ctx = ctx;
    if (!fetch) {
        w->tls_ok = ocn_tls_client_init_ca(&w->tls) == 0;
        if (!w->tls_ok) fprintf(stderr, "feeds: TLS client could not be set up; https feeds disabled\n");
    }
    pthread_mutex_init(&w->mu, NULL);
    pthread_cond_init(&w->cv, NULL);
    return w;
}

static void fw_free(ocd_feed_worker *w) {
    if (w->tls_ok) ocn_tls_client_free(&w->tls);
    pthread_mutex_destroy(&w->mu);
    pthread_cond_destroy(&w->cv);
    free(w);
}

ocd_feed_worker *ocd_feed_worker_new(ocd_dbwriter *dbw, ocd_feed_fetch fetch, void *ctx) {
    return fw_make(dbw, fetch, ctx);
}

ocd_feed_worker *ocd_feed_worker_start(ocd_dbwriter *dbw, ocd_feed_fetch fetch, void *ctx) {
    ocd_feed_worker *w = fw_make(dbw, fetch, ctx);
    if (!w) return NULL;
    if (pthread_create(&w->th, NULL, worker_main, w) != 0) { fw_free(w); return NULL; }
    w->started = 1;
    return w;
}

int ocd_feed_worker_step(ocd_feed_worker *w) {
    if (!w) return 0;
    int n = 0;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        struct fw_task *t = w->stop ? NULL : w->head;
        if (t) { w->head = t->next; if (!w->head) w->tail = NULL; }
        pthread_mutex_unlock(&w->mu);
        if (!t) return n;
        run(w, &t->d);
        free(t);
        pthread_mutex_lock(&w->mu);
        w->depth--;
        pthread_mutex_unlock(&w->mu);
        OCD_HARNESS_WORK_END();
        n++;
    }
}

void ocd_feed_worker_poll(ocd_feed_worker *w, const ocd_feed_due *d) {
    if (!w || !d) return;
    struct fw_task *t = calloc(1, sizeof *t);
    if (!t) return;
    t->d = *d;
    pthread_mutex_lock(&w->mu);
    if (w->stop || w->depth >= OCD_FEED_INFLIGHT_MAX) {
        pthread_mutex_unlock(&w->mu);
        free(t);
        return;
    }
    if (w->tail) w->tail->next = t; else w->head = t;
    w->tail = t;
    w->depth++;
    OCD_HARNESS_WORK_BEGIN();           /* until its store is with the writer (harness.h) */
    pthread_cond_signal(&w->cv);
    pthread_mutex_unlock(&w->mu);
}

int ocd_feed_worker_pending(ocd_feed_worker *w) {
    if (!w) return 0;
    pthread_mutex_lock(&w->mu);
    int n = w->depth;
    pthread_mutex_unlock(&w->mu);
    return n;
}

void ocd_feed_worker_stop(ocd_feed_worker *w) {
    if (!w) return;
    pthread_mutex_lock(&w->mu);
    w->stop = 1;
    struct fw_task *t = w->head;
    while (t) { struct fw_task *nx = t->next; free(t); t = nx; OCD_HARNESS_WORK_END(); }
    w->head = w->tail = NULL;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
    if (w->started) pthread_join(w->th, NULL);
    fw_free(w);
}
