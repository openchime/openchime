/* The driver's S3 endpoint (docs/details/TESTING.md §2.2c): the object store
 * the daemon keeps attachments in when OPENCHIME_S3=http+s3://KEY:SECRET@
 * 127.0.0.1:<port>/<bucket>, on loopback. Objects live in memory: PUT stores
 * one, GET and HEAD read it, DELETE removes it, and GET ?list-type=2 lists a
 * prefix as ListObjectsV2 does, a page at a time. A request must carry an AWS
 * Signature Version 4 authorization for the key the store was given, or it is
 * refused as S3 refuses it. The flow can make the store answer a status of its
 * choosing for a while (stub_s3_fail), to see the daemon ride out an outage.
 * Every request is recorded (stubhttp.h). Header-only. */
#ifndef OC_NIGHTLY_STUBS3_H
#define OC_NIGHTLY_STUBS3_H

#include "stubhttp.h"

#include <time.h>

#define STUB_S3_MAX 4096

typedef struct {
    stub_http      *http;
    char            bucket[64], key_id[64];
    pthread_mutex_t mu;
    struct { char key[1100]; uint8_t *b; size_t n; uint64_t at_ms; } o[STUB_S3_MAX];
    int             n;
    int             fail_status, fail_left;    /* answer this, this many times (-1: until lifted) */
    int             page;                      /* keys a listing page holds */
    uint64_t        now_ms;
} stub_s3;

/* A query value percent-decoded. */
static inline void stub_pct_decode_s3(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const char *p = in; *p && o + 1 < cap; p++) {
        if (*p == '%' && p[1] && p[2]) { char h[3] = { p[1], p[2], 0 }; out[o++] = (char)strtol(h, NULL, 16); p += 2; }
        else out[o++] = *p;
    }
    out[o] = '\0';
}

static inline int stub_s3_find(stub_s3 *s, const char *key) {
    for (int i = 0; i < s->n; i++) if (!strcmp(s->o[i].key, key)) return i;
    return -1;
}

static inline void stub_s3_iso(uint64_t ms, char *out, size_t cap) {
    time_t t = (time_t)(ms / 1000u);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, cap, "%Y-%m-%dT%H:%M:%S.000Z", &tm);
}

static inline void stub_s3_handle(void *ctx, const stub_req *rq, stub_resp *rs) {
    stub_s3 *s = ctx;
    char auth[512];
    pthread_mutex_lock(&s->mu);
    if (s->fail_left) {
        if (s->fail_left > 0) s->fail_left--;
        stub_resp_text(rs, s->fail_status, "application/xml", "<Error><Code>ServiceUnavailable</Code></Error>");
        pthread_mutex_unlock(&s->mu);
        return;
    }
    char cred[96];
    snprintf(cred, sizeof cred, "Credential=%s/", s->key_id);
    if (!stub_req_header(rq, "Authorization", auth, sizeof auth) || strncmp(auth, "AWS4-HMAC-SHA256 ", 17) ||
        !strstr(auth, cred) || !strstr(auth, "Signature=")) {
        stub_resp_text(rs, 403, "application/xml", "<Error><Code>SignatureDoesNotMatch</Code></Error>");
        pthread_mutex_unlock(&s->mu);
        return;
    }
    char want[80];
    snprintf(want, sizeof want, "/%s", s->bucket);
    size_t bl = strlen(want), pl = strcspn(rq->path, "?");
    char key[1100] = "";
    if (pl > bl + 1 && !strncmp(rq->path, want, bl) && rq->path[bl] == '/')
        snprintf(key, sizeof key, "%.*s", (int)(pl - bl - 1), rq->path + bl + 1);
    if (!strcmp(rq->method, "GET") && strstr(rq->path, "list-type=2")) {
        char pfx[1100] = "", raw[1100], tok[64] = "";
        if (stub_req_query(rq, "prefix", raw, sizeof raw)) stub_pct_decode_s3(raw, pfx, sizeof pfx);
        stub_req_query(rq, "continuation-token", tok, sizeof tok);
        int from = atoi(tok), shown = 0, i = 0, page = s->page ? s->page : 1000;
        size_t cap = 4096 + (size_t)s->n * 1300, o = 0;
        char *x = malloc(cap);
        if (!x) { stub_resp_text(rs, 500, NULL, ""); pthread_mutex_unlock(&s->mu); return; }
        o += (size_t)snprintf(x + o, cap - o, "<?xml version=\"1.0\"?><ListBucketResult><Name>%s</Name>", s->bucket);
        int matched = 0, more = 0;
        for (i = 0; i < s->n; i++) {
            if (strncmp(s->o[i].key, pfx, strlen(pfx))) continue;
            if (matched++ < from) continue;
            if (shown == page) { more = 1; break; }
            char when[40];
            stub_s3_iso(s->o[i].at_ms, when, sizeof when);
            o += (size_t)snprintf(x + o, cap - o, "<Contents><Key>%s</Key><LastModified>%s</LastModified><Size>%zu</Size></Contents>",
                                  s->o[i].key, when, s->o[i].n);
            shown++;
        }
        o += (size_t)snprintf(x + o, cap - o, "<IsTruncated>%s</IsTruncated>", more ? "true" : "false");
        if (more) o += (size_t)snprintf(x + o, cap - o, "<NextContinuationToken>%d</NextContinuationToken>", from + shown);
        snprintf(x + o, cap - o, "</ListBucketResult>");
        stub_resp_text(rs, 200, "application/xml", "%s", x);
        free(x);
    } else if (!key[0]) {
        stub_resp_text(rs, 404, "application/xml", "<Error><Code>NoSuchBucket</Code></Error>");
    } else if (!strcmp(rq->method, "PUT")) {
        int i = stub_s3_find(s, key);
        if (i < 0 && s->n < STUB_S3_MAX) { i = s->n++; snprintf(s->o[i].key, sizeof s->o[i].key, "%s", key); }
        if (i < 0) stub_resp_text(rs, 507, NULL, "");
        else {
            free(s->o[i].b);
            s->o[i].b = malloc(rq->body_len + 1);
            if (s->o[i].b && rq->body_len) memcpy(s->o[i].b, rq->body, rq->body_len);
            s->o[i].n = rq->body_len;
            s->o[i].at_ms = s->now_ms;
            stub_resp_header(rs, "ETag: \"%zu\"", rq->body_len);
            stub_resp_text(rs, 200, NULL, "");
        }
    } else if (!strcmp(rq->method, "GET") || !strcmp(rq->method, "HEAD")) {
        int i = stub_s3_find(s, key);
        if (i < 0) stub_resp_text(rs, 404, "application/xml", "<Error><Code>NoSuchKey</Code></Error>");
        else stub_resp_bytes(rs, 200, "application/octet-stream", s->o[i].b, s->o[i].n);
    } else if (!strcmp(rq->method, "DELETE")) {
        int i = stub_s3_find(s, key);
        if (i >= 0) { free(s->o[i].b); s->o[i] = s->o[--s->n]; }
        stub_resp_text(rs, 204, NULL, "");
    } else {
        stub_resp_text(rs, 405, NULL, "");
    }
    pthread_mutex_unlock(&s->mu);
}

/* An endpoint for `bucket`, taking `key_id`'s signatures. */
static inline stub_s3 *stub_s3_start(const char *bucket, const char *key_id) {
    stub_s3 *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    pthread_mutex_init(&s->mu, NULL);
    snprintf(s->bucket, sizeof s->bucket, "%s", bucket);
    snprintf(s->key_id, sizeof s->key_id, "%s", key_id);
    s->now_ms = UI_T0;
    s->http = stub_http_start(stub_s3_handle, s, NULL, NULL);
    if (!s->http) { free(s); return NULL; }
    return s;
}

static inline int stub_s3_port(const stub_s3 *s) { return stub_http_port(s->http); }

/* The next `times` requests (-1: every one, until 0 lifts it) answered `status`. */
static inline void stub_s3_fail(stub_s3 *s, int status, int times) {
    pthread_mutex_lock(&s->mu); s->fail_status = status; s->fail_left = times; pthread_mutex_unlock(&s->mu);
}

static inline void stub_s3_page(stub_s3 *s, int keys) { pthread_mutex_lock(&s->mu); s->page = keys; pthread_mutex_unlock(&s->mu); }
static inline void stub_s3_now(stub_s3 *s, uint64_t ms) { pthread_mutex_lock(&s->mu); s->now_ms = ms; pthread_mutex_unlock(&s->mu); }

/* How many objects it holds whose key begins with `prefix` (NULL: all). */
static inline int stub_s3_objects(stub_s3 *s, const char *prefix) {
    int n = 0;
    pthread_mutex_lock(&s->mu);
    for (int i = 0; i < s->n; i++) if (!prefix || !strncmp(s->o[i].key, prefix, strlen(prefix))) n++;
    pthread_mutex_unlock(&s->mu);
    return n;
}

static inline int stub_s3_count(stub_s3 *s, const char *prefix) { return stub_http_count(s->http, prefix); }

static inline void stub_s3_stop(stub_s3 *s) {
    if (!s) return;
    stub_http_stop(s->http);
    for (int i = 0; i < s->n; i++) free(s->o[i].b);
    pthread_mutex_destroy(&s->mu);
    free(s);
}

#endif /* OC_NIGHTLY_STUBS3_H */
