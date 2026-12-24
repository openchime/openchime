/* The driver's summary endpoint (docs/details/TESTING.md §2.2c): the hosted
 * model the daemon is pointed at by OPENCHIME_SUMMARY=cloud:<url>,<model>, an
 * OpenAI-style chat-completions endpoint on loopback. It answers each request
 * with the next of the answers the flow queued -- a status, and the content
 * the model "wrote" -- and, past the last, with the flow's standing answer, so
 * what the daemon summarizes is the flow's to choose and the same on every
 * run. Every request is recorded (stubhttp.h): what the daemon asked, prompt
 * and all. Header-only. */
#ifndef OC_NIGHTLY_STUBSUMMARY_H
#define OC_NIGHTLY_STUBSUMMARY_H

#include "stubhttp.h"

#define STUB_SUMMARY_QUEUE 32

typedef struct {
    stub_http      *http;
    char            url[96];          /* http://127.0.0.1:<port>/v1/chat/completions */
    pthread_mutex_t mu;
    struct { int status; char *content; char retry_after[16]; } q[STUB_SUMMARY_QUEUE];
    int             head, n;
    char           *standing;         /* the answer past the queue */
    pthread_cond_t  cv;
    int             held;             /* answers wait while set (stub_summary_hold) */
    int             waiting;          /* requests waiting on the hold */
} stub_summary;

/* `s` as the inside of a JSON string, appended into `out`. */
static inline size_t stub_json_esc_into(char *out, size_t cap, const char *s) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p && o + 7 < cap; p++) {
        if (*p == '"' || *p == '\\') { out[o++] = '\\'; out[o++] = (char)*p; }
        else if (*p == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (*p < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", *p);
        else out[o++] = (char)*p;
    }
    out[o] = '\0';
    return o;
}

static inline void stub_summary_handle(void *ctx, const stub_req *rq, stub_resp *rs) {
    stub_summary *s = ctx;
    if (!stub_req_is(rq, "POST", "/v1/chat/completions")) { stub_resp_text(rs, 404, "application/json", "{}"); return; }
    pthread_mutex_lock(&s->mu);
    s->waiting++;
    pthread_cond_broadcast(&s->cv);
    while (s->held) pthread_cond_wait(&s->cv, &s->mu);
    s->waiting--;
    int status = 200;
    const char *content = s->standing ? s->standing : "- [1] The conversation so far. | 1";
    char retry[16] = "";
    char *owned = NULL;
    if (s->n) {
        status = s->q[s->head].status;
        owned = s->q[s->head].content;
        content = owned ? owned : "";
        snprintf(retry, sizeof retry, "%s", s->q[s->head].retry_after);
        s->head = (s->head + 1) % STUB_SUMMARY_QUEUE;
        s->n--;
    }
    size_t cap = 2 * strlen(content) + 64;
    char *esc = malloc(cap);
    if (esc) stub_json_esc_into(esc, cap, content);
    if (retry[0]) stub_resp_header(rs, "Retry-After: %s", retry);
    if (status == 200)
        stub_resp_text(rs, 200, "application/json",
                       "{\"choices\":[{\"message\":{\"content\":\"%s\"},\"finish_reason\":\"stop\"}],"
                       "\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":10}}", esc ? esc : "");
    else
        stub_resp_text(rs, status, "application/json", "{\"error\":{\"message\":\"%s\"}}", esc ? esc : "");
    free(esc);
    free(owned);
    pthread_mutex_unlock(&s->mu);
}

static inline stub_summary *stub_summary_start(void) {
    stub_summary *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    pthread_mutex_init(&s->mu, NULL);
    pthread_cond_init(&s->cv, NULL);
    s->http = stub_http_start(stub_summary_handle, s, NULL, NULL);
    if (!s->http) { free(s); return NULL; }
    snprintf(s->url, sizeof s->url, "http://127.0.0.1:%d/v1/chat/completions", stub_http_port(s->http));
    return s;
}

static inline const char *stub_summary_url(const stub_summary *s) { return s->url; }

/* The next answer: `status` (200, or an error such as 429 or 503, `content`
 * then its message), with a Retry-After (NULL for none). */
static inline void stub_summary_answer(stub_summary *s, int status, const char *content, const char *retry_after) {
    pthread_mutex_lock(&s->mu);
    if (s->n < STUB_SUMMARY_QUEUE) {
        int i = (s->head + s->n) % STUB_SUMMARY_QUEUE;
        s->q[i].status = status;
        s->q[i].content = strdup(content ? content : "");
        snprintf(s->q[i].retry_after, sizeof s->q[i].retry_after, "%s", retry_after ? retry_after : "");
        s->n++;
    }
    pthread_mutex_unlock(&s->mu);
}

/* What every request past the queue is answered with (200). */
static inline void stub_summary_standing(stub_summary *s, const char *content) {
    pthread_mutex_lock(&s->mu);
    free(s->standing);
    s->standing = content ? strdup(content) : NULL;
    pthread_mutex_unlock(&s->mu);
}

/* While `on`, every answer waits (the model "thinking"), so what the daemon
 * asks next stays queued behind it; off, they are answered. */
static inline void stub_summary_hold(stub_summary *s, int on) {
    pthread_mutex_lock(&s->mu);
    s->held = on;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
}

/* Until a request is waiting on the hold: the daemon is in the middle of a call. */
static inline void stub_summary_until_waiting(stub_summary *s) {
    pthread_mutex_lock(&s->mu);
    while (!s->waiting) pthread_cond_wait(&s->cv, &s->mu);
    pthread_mutex_unlock(&s->mu);
}

static inline int   stub_summary_count(stub_summary *s) { return stub_http_count(s->http, "/v1/chat/completions"); }
static inline char *stub_summary_last(stub_summary *s) { return stub_http_last_body(s->http, "/v1/chat/completions"); }

static inline void stub_summary_stop(stub_summary *s) {
    if (!s) return;
    stub_summary_hold(s, 0);
    stub_http_stop(s->http);
    for (int i = 0; i < s->n; i++) free(s->q[(s->head + i) % STUB_SUMMARY_QUEUE].content);
    free(s->standing);
    pthread_mutex_destroy(&s->mu);
    pthread_cond_destroy(&s->cv);
    free(s);
}

#endif /* OC_NIGHTLY_STUBSUMMARY_H */
