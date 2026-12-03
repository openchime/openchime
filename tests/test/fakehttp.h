/* A stand-in for the servers the daemon calls out to, installed as the
 * outgoing-request hook (ocd/https_client.h): no socket, no thread. Each
 * request is recorded -- its method, URL, path, head, body and the machine
 * signature's headers -- and answered with the next of the answers the test
 * set, in turn; past the last, with `fallback`. An answer whose status is 0 is
 * no answer at all: the request fails as a connection nobody took would.
 * Header-only; every function is static inline. */
#ifndef OC_TEST_FAKEHTTP_H
#define OC_TEST_FAKEHTTP_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "ocd/https_client.h"

#define FAKE_HTTP_MAX 16

typedef struct {
    int         status;    /* 0: no answer */
    const char *headers;   /* lines each ending "\r\n"; may be NULL */
    const char *body;      /* may be NULL */
} fake_http_answer;

typedef struct {
    fake_http_answer answers[FAKE_HTTP_MAX];
    int              n_answers;
    fake_http_answer fallback;
    int              seen;                       /* requests made, recorded or not */
    char             method[FAKE_HTTP_MAX][8];
    char             url[FAKE_HTTP_MAX][512];
    char             path[FAKE_HTTP_MAX][256];
    char             head[FAKE_HTTP_MAX][2048];
    char             body[FAKE_HTTP_MAX][4096];
    char             aud[FAKE_HTTP_MAX][128];    /* X-OpenChime-Audience */
    long             ts[FAKE_HTTP_MAX];          /* X-OpenChime-Timestamp */
    char             sig[FAKE_HTTP_MAX][256];    /* X-OpenChime-Signature */
    char             ver[FAKE_HTTP_MAX][8];      /* X-OpenChime-Signature-Version */
} fake_http;

/* The value of header `name` (with its colon) in `head`, trimmed, into `out`;
 * "" when it is not there. */
static inline void fake_http_header(const char *head, const char *name, char *out, size_t cap) {
    out[0] = '\0';
    const char *h = strcasestr(head, name);
    if (!h) return;
    h += strlen(name);
    while (*h == ' ') h++;
    size_t n = strcspn(h, "\r\n");
    if (n >= cap) n = cap - 1;
    memcpy(out, h, n);
    out[n] = '\0';
}

/* Record `rq` as request number f->seen, without answering it. */
static inline void fake_http_record(fake_http *f, const ocd_https_req *rq) {
    int i = f->seen++;
    if (i >= FAKE_HTTP_MAX) return;
    snprintf(f->method[i], sizeof f->method[i], "%s", rq->method);
    snprintf(f->url[i], sizeof f->url[i], "%s", rq->url);
    const char *sp = strchr(rq->head, ' ');
    size_t pl = sp ? strcspn(sp + 1, " ") : 0;
    if (pl >= sizeof f->path[i]) pl = sizeof f->path[i] - 1;
    if (sp) memcpy(f->path[i], sp + 1, pl);
    f->path[i][pl] = '\0';
    snprintf(f->head[i], sizeof f->head[i], "%s", rq->head);
    size_t bl = rq->body ? rq->body_len : 0;
    if (bl >= sizeof f->body[i]) bl = sizeof f->body[i] - 1;
    if (bl) memcpy(f->body[i], rq->body, bl);
    f->body[i][bl] = '\0';
    char ts[32];
    fake_http_header(rq->head, "X-OpenChime-Audience:", f->aud[i], sizeof f->aud[i]);
    fake_http_header(rq->head, "X-OpenChime-Timestamp:", ts, sizeof ts);
    fake_http_header(rq->head, "X-OpenChime-Signature:", f->sig[i], sizeof f->sig[i]);
    fake_http_header(rq->head, "X-OpenChime-Signature-Version:", f->ver[i], sizeof f->ver[i]);
    f->ts[i] = strtol(ts, NULL, 10);
}

/* Answer `r` with `a`: 0, or -1 for no answer. */
static inline int fake_http_answer_with(const fake_http_answer *a, ocd_https_resp *r, char *err, size_t errcap) {
    if (!a->status) {
        snprintf(err, errcap, "nobody answered");
        return -1;
    }
    const char *b = a->body ? a->body : "";
    return ocd_https_resp_set(r, a->status, a->headers, b, strlen(b));
}

/* The hook: record, then answer in turn. */
static inline int fake_http_hook(void *ctx, const ocd_https_req *rq, ocd_https_resp *r,
                                 char *err, size_t errcap) {
    fake_http *f = ctx;
    int i = f->seen;
    fake_http_record(f, rq);
    const fake_http_answer *a = i < f->n_answers ? &f->answers[i] : &f->fallback;
    return fake_http_answer_with(a, r, err, errcap);
}

/* Clear `f`, give it `n` answers to make in turn and `fallback` after them, and
 * install it as the hook. */
static inline void fake_http_install(fake_http *f, const fake_http_answer *answers, int n,
                                     fake_http_answer fallback) {
    memset(f, 0, sizeof *f);
    if (n > FAKE_HTTP_MAX) n = FAKE_HTTP_MAX;
    if (n > 0) memcpy(f->answers, answers, (size_t)n * sizeof *answers);
    f->n_answers = n;
    f->fallback = fallback;
    ocd_https_seam_set_hook(fake_http_hook, f);
}

/* The network back as it was. */
static inline void fake_http_remove(void) { ocd_https_seam_set_hook(NULL, NULL); }

#endif /* OC_TEST_FAKEHTTP_H */
