/* Send-time data-loss prevention's workers (dlp.h, docs/details/DLP.md). */
#include "ocd/dlp.h"

#include "ocd/auth.h"           /* ocd_rand_bytes, ocd_sha256 */
#include "ocd/blobstore.h"
#include "ocd/harness.h"
#include "ocd/heavy_budget.h"
#include "ocd/https_client.h"
#include "ocd/push.h"           /* ocd_push_sign, central's signature (ARCH-85) */
#include "ocd/webhooks_out.h"   /* ocd_owh_sign, the HMAC signature */
#include "ocs/clock.h"
#include "ocw/protocol.h"       /* OCW_MAX_BODY_SIZE, OCW_SESSION_TOKEN_LEN */
#include "oct/json.h"
#include "sqlite3.h"

#include <errno.h>
#include <mbedtls/base64.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

/* A retry is made only with at least this much of the budget left. */
#define DLP_RETRY_MIN_MS 100
/* A file is read and encoded in pieces of this many bytes (a multiple of 3). */
#define DLP_READ_PIECE   (3u * 64u * 1024u)

const char *ocd_dlp_cause_name(int cause) {
    switch (cause) {
    case OCD_DLP_F_CONNECT:    return "connect";
    case OCD_DLP_F_TLS:        return "tls";
    case OCD_DLP_F_TIMEOUT:    return "timeout";
    case OCD_DLP_F_IO:         return "io";
    case OCD_DLP_F_TOO_LARGE:  return "answer_too_large";
    case OCD_DLP_F_STATUS:     return "status";
    case OCD_DLP_F_MALFORMED:  return "malformed";
    case OCD_DLP_F_FILE_SIZE:  return "file_too_large";
    case OCD_DLP_F_MEMORY:     return "memory";
    case OCD_DLP_F_FILE_READ:  return "file_unreadable";
    case OCD_DLP_F_QUEUE_FULL: return "queue_full";
    case OCD_DLP_F_STOPPED:    return "stopped";
    default:                   return "unknown";
    }
}

/* ---- JSON out ---- */

typedef struct { char *p; size_t n, cap; int oom; } jbuf;

static void jb_add(jbuf *b, const char *s, size_t n) {
    if (b->oom) return;
    if (b->n + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap : 1024;
        while (c < b->n + n + 1) c *= 2;
        char *g = realloc(b->p, c);
        if (!g) { b->oom = 1; return; }
        b->p = g; b->cap = c;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}
static void jb_puts(jbuf *b, const char *s) { jb_add(b, s, strlen(s)); }
static void jb_fmt(jbuf *b, const char *fmt, unsigned long long v) {
    char t[64];
    int n = snprintf(t, sizeof t, fmt, v);
    if (n > 0) jb_add(b, t, (size_t)n);
}
/* A JSON string of `len` bytes: quoted, escaped. */
static void jb_str(jbuf *b, const char *s, size_t len) {
    static const char hx[] = "0123456789abcdef";
    jb_add(b, "\"", 1);
    size_t run = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch >= 0x20 && ch != '"' && ch != '\\') continue;
        jb_add(b, s + run, i - run);
        run = i + 1;
        char e[7];
        switch (ch) {
        case '"':  jb_add(b, "\\\"", 2); break;
        case '\\': jb_add(b, "\\\\", 2); break;
        case '\n': jb_add(b, "\\n", 2); break;
        case '\r': jb_add(b, "\\r", 2); break;
        case '\t': jb_add(b, "\\t", 2); break;
        default:
            e[0] = '\\'; e[1] = 'u'; e[2] = '0'; e[3] = '0'; e[4] = hx[ch >> 4]; e[5] = hx[ch & 15];
            jb_add(b, e, 6);
        }
    }
    jb_add(b, s + run, len - run);
    jb_add(b, "\"", 1);
}
static void jb_cstr(jbuf *b, const char *s) { jb_str(b, s ? s : "", s ? strlen(s) : 0); }

/* The fields every request starts with, and the channel and author. */
static void body_head(jbuf *b, const char *kind, const ocd_dlp_config *cfg, const ocd_dlp_request *rq,
                      const ocd_dlp_names *nm, const char *request_id) {
    jb_fmt(b, "{\"version\":%llu,\"kind\":", OCD_DLP_VERSION);
    jb_cstr(b, kind);
    jb_puts(b, ",\"request_id\":");
    jb_cstr(b, request_id);
    jb_puts(b, ",\"workspace\":");
    jb_cstr(b, cfg && cfg->workspace ? cfg->workspace : "");
    jb_fmt(b, ",\"channel\":{\"id\":%llu,\"kind\":", (unsigned long long)nm->channel_id);
    jb_cstr(b, nm->channel_kind[0] ? nm->channel_kind : "public");
    jb_puts(b, ",\"name\":");
    jb_cstr(b, nm->channel_name);
    jb_fmt(b, "},\"author\":{\"id\":%llu,\"name\":", (unsigned long long)nm->author_id);
    jb_cstr(b, nm->author_name);
    jb_puts(b, ",\"email\":");
    jb_cstr(b, nm->author_email);
    jb_puts(b, "}");
    (void)rq;
}

char *ocd_dlp_message_body(const ocd_dlp_config *cfg, const ocd_dlp_request *rq, const ocd_dlp_names *nm,
                           const char *request_id, uint64_t ts_ms, size_t *len) {
    jbuf b = {0};
    body_head(&b, "message", cfg, rq, nm, request_id);
    jb_puts(&b, ",\"event\":");
    jb_cstr(&b, rq->event ? rq->event : "send");
    jb_fmt(&b, ",\"thread_root\":%llu", (unsigned long long)rq->thread_root);
    jb_fmt(&b, ",\"message_id\":%llu", (unsigned long long)rq->message_id);
    jb_puts(&b, ",\"text\":");
    jb_str(&b, rq->text ? (const char *)rq->text : "", rq->text ? rq->text_len : 0);
    jb_puts(&b, ",\"extra_text\":[");
    for (size_t i = 0; i < rq->n_extra; i++) {
        if (i) jb_puts(&b, ",");
        jb_cstr(&b, rq->extra[i]);
    }
    jb_puts(&b, "],\"attachments\":[");
    for (size_t i = 0; i < rq->n_attach; i++) jb_fmt(&b, i ? ",%llu" : "%llu", (unsigned long long)rq->attach_ids[i]);
    jb_fmt(&b, "],\"ts\":%llu}", (unsigned long long)ts_ms);
    if (b.oom) { free(b.p); return NULL; }
    *len = b.n;
    return b.p;
}

char *ocd_dlp_file_body(const ocd_dlp_config *cfg, const ocd_dlp_request *rq, const ocd_dlp_names *nm,
                        const char *request_id, uint64_t ts_ms, const char *b64, size_t b64_len, size_t *len) {
    static const char hx[] = "0123456789abcdef";
    jbuf b = {0};
    /* Room for the content at once: it is most of the body. */
    b.cap = b64_len + 4096;
    if (!(b.p = malloc(b.cap))) return NULL;
    b.p[0] = '\0';
    body_head(&b, "file", cfg, rq, nm, request_id);
    jb_fmt(&b, ",\"file\":{\"id\":%llu,\"name\":", (unsigned long long)rq->file_id);
    jb_cstr(&b, rq->file_name);
    jb_puts(&b, ",\"mime\":");
    jb_cstr(&b, rq->file_mime);
    jb_fmt(&b, ",\"size\":%llu,\"sha256\":\"", (unsigned long long)rq->file_size);
    for (int i = 0; i < 32; i++) {
        char h[2] = { hx[rq->file_sha256[i] >> 4], hx[rq->file_sha256[i] & 15] };
        jb_add(&b, h, 2);
    }
    jb_puts(&b, "\"},\"content_base64\":\"");
    jb_add(&b, b64 ? b64 : "", b64 ? b64_len : 0);
    jb_fmt(&b, "\",\"ts\":%llu}", (unsigned long long)ts_ms);
    if (b.oom) { free(b.p); return NULL; }
    *len = b.n;
    return b.p;
}

int ocd_dlp_sign(const ocd_dlp_config *cfg, const char *path, const char *body, size_t len, long ts_s,
                 char *out, size_t cap) {
    if (!cfg || !out || !cap) return -1;
    if (cfg->secret && cfg->secret[0]) {
        char sig[3 + 64 + 1];
        if (ocd_owh_sign(cfg->secret, (uint64_t)ts_s, body, len, sig) != 0) return -1;
        int n = snprintf(out, cap, "X-OpenChime-Timestamp: %ld\r\nX-OpenChime-Signature: %s\r\n", ts_s, sig);
        return n > 0 && (size_t)n < cap ? 0 : -1;
    }
    if (!cfg->audience || !cfg->privkey_pem) return -1;
    /* Central's signature is over the body as a C string: a request body has no NUL. */
    if (memchr(body, '\0', len)) return -1;
    char sig[512];
    if (ocd_push_sign(cfg->privkey_pem, "POST", path, cfg->audience, body, ts_s, sig, sizeof sig) != 0) return -1;
    int n = snprintf(out, cap, "X-OpenChime-Audience: %s\r\nX-OpenChime-Timestamp: %ld\r\nX-OpenChime-Signature: %s\r\n"
                     OCD_MACHINE_SIG_VERSION_HEADER, cfg->audience, ts_s, sig);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

/* ---- the answer ---- */

/* Whether `s` (`n` bytes) is well-formed UTF-8 with no NUL. */
static int utf8_ok(const unsigned char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned char c = s[i];
        if (c == 0) return 0;
        if (c < 0x80) { i++; continue; }
        size_t k; uint32_t cp, min;
        if ((c & 0xE0) == 0xC0) { k = 1; cp = c & 0x1F; min = 0x80; }
        else if ((c & 0xF0) == 0xE0) { k = 2; cp = c & 0x0F; min = 0x800; }
        else if ((c & 0xF8) == 0xF0) { k = 3; cp = c & 0x07; min = 0x10000; }
        else return 0;
        if (i + k >= n) return 0;                 /* the sequence runs past the end */
        for (size_t j = 1; j <= k; j++) {
            if ((s[i + j] & 0xC0) != 0x80) return 0;
            cp = (cp << 6) | (s[i + j] & 0x3F);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
        i += k + 1;
    }
    return 1;
}

/* The string token `i`, unescaped onto the heap: its length in *len. NULL when
 * it is not a string or does not unescape. */
static char *tok_str(const oct_json *d, int i, size_t *len) {
    if (i < 0 || i >= d->n || d->t[i].type != JSMN_STRING) return NULL;
    size_t raw = (size_t)(d->t[i].end - d->t[i].start);
    char *s = malloc(raw + 1);
    if (!s) return NULL;
    long n = oct_json_unescape(d->js + d->t[i].start, raw, s, raw + 1);
    if (n < 0) { free(s); return NULL; }
    s[n] = '\0';
    *len = (size_t)n;
    return s;
}

/* `s` cut to at most `max` characters, at a character's boundary, into `out`. */
static void cut_chars(const char *s, size_t len, size_t max, char *out, size_t cap) {
    size_t i = 0, chars = 0;
    while (i < len && chars < max) {
        unsigned char c = (unsigned char)s[i];
        size_t k = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : 4;
        if (i + k > len || i + k >= cap) break;
        i += k;
        chars++;
    }
    memcpy(out, s, i);
    out[i] = '\0';
}

static void fail_with(ocd_dlp_result *r, int cause) {
    free(r->text); r->text = NULL; r->text_len = 0;
    for (size_t i = 0; i < r->n_extra; i++) free(r->extra[i]);
    free(r->extra); r->extra = NULL; r->n_extra = 0;
    r->reason[0] = '\0';
    r->verdict = OCD_DLP_FAILED;
    r->cause = cause;
}

void ocd_dlp_read_answer(int kind, int text_sent, size_t n_extra, int status, const char *body, size_t len, ocd_dlp_result *r) {
    r->status = status;
    if (status != 200) { fail_with(r, OCD_DLP_F_STATUS); return; }
    oct_json d;
    if (!body || !len || oct_json_parse(&d, body, len) != 0) { fail_with(r, OCD_DLP_F_MALFORMED); return; }
    if (d.n < 1 || d.t[0].type != JSMN_OBJECT) { oct_json_free(&d); fail_with(r, OCD_DLP_F_MALFORMED); return; }
    int vi = oct_json_get(&d, 0, "version");
    uint64_t ver = 0;
    if (vi >= 0 && (oct_json_u64(&d, vi, &ver) != 0 || ver != OCD_DLP_VERSION)) {
        oct_json_free(&d); fail_with(r, OCD_DLP_F_MALFORMED); return;
    }
    char verdict[16];
    if (oct_json_get_str(&d, 0, "verdict", verdict, sizeof verdict) != 0) {
        oct_json_free(&d); fail_with(r, OCD_DLP_F_MALFORMED); return;
    }
    if (!strcmp(verdict, "allow")) {
        r->verdict = OCD_DLP_ALLOW;
    } else if (!strcmp(verdict, "block")) {
        size_t rl = 0;
        char *reason = tok_str(&d, oct_json_get(&d, 0, "reason"), &rl);
        if (!reason || !rl || !utf8_ok((const unsigned char *)reason, rl)) {
            free(reason); oct_json_free(&d); fail_with(r, OCD_DLP_F_MALFORMED); return;
        }
        cut_chars(reason, rl, OCD_DLP_REASON_MAX, r->reason, sizeof r->reason);
        free(reason);
        r->verdict = OCD_DLP_BLOCK;
    } else if (!strcmp(verdict, "replace") && kind == OCD_DLP_MESSAGE) {
        size_t tl = 0;
        char *text = tok_str(&d, oct_json_get(&d, 0, "text"), &tl);
        /* An empty replacement is no replacement of text that was sent; a
         * request with none (a poll's options alone) gets one back empty. */
        if (!text || (text_sent && !tl) || tl > OCW_MAX_BODY_SIZE || (tl && !utf8_ok((const unsigned char *)text, tl))) {
            free(text); oct_json_free(&d); fail_with(r, OCD_DLP_F_MALFORMED); return;
        }
        r->text = text;
        r->text_len = tl;
        if (n_extra) {
            int ai = oct_json_get(&d, 0, "extra_text");
            if (ai < 0 || d.t[ai].type != JSMN_ARRAY || (size_t)d.t[ai].size != n_extra ||
                !(r->extra = calloc(n_extra, sizeof *r->extra))) {
                oct_json_free(&d); fail_with(r, OCD_DLP_F_MALFORMED); return;
            }
            for (int i = ai + 1, k = 0; k < (int)n_extra; k++, i = oct_json_skip(&d, i)) {
                size_t el = 0;
                char *e = tok_str(&d, i, &el);
                if (!e || el > OCW_MAX_BODY_SIZE || !utf8_ok((const unsigned char *)e, el)) {
                    free(e); oct_json_free(&d); fail_with(r, OCD_DLP_F_MALFORMED); return;
                }
                r->extra[r->n_extra++] = e;
            }
        }
        r->verdict = OCD_DLP_REPLACE;
    } else {
        oct_json_free(&d); fail_with(r, OCD_DLP_F_MALFORMED); return;
    }
    oct_json_free(&d);
}

/* ---- the pool ---- */

typedef struct task {
    ocd_dlp_request rq;      /* its strings and arrays heap */
    uint64_t        deadline_ms;   /* set when first taken, on the monotonic clock */
    ocd_heavy_ask   ask;           /* a file's body's memory, while asked */
    int             asked;
    struct task    *next;
} task;

typedef struct rnode {
    ocd_dlp_result  r;
    struct rnode   *next;
} rnode;

typedef struct {
    ocd_dlp        *d;
    pthread_t       thread;
    ocd_https_keep *keep;
    sqlite3        *rdb;
} worker;

struct ocd_dlp {
    ocd_dlp_config  cfg;          /* its strings heap */
    char           *path;         /* the URL's path, signed by central's signature */
    int             evfd;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    task           *head, *tail;
    int             queued, running;
    rnode          *rhead, *rtail;
    int             stopping;
    int             threaded;
    int             n_workers;
    worker         *w;
};

static char *dupn(const char *s) { return s ? strdup(s) : NULL; }

static int dlp_stopping(void *ctx) {
    ocd_dlp *d = ctx;
    return __atomic_load_n(&d->stopping, __ATOMIC_ACQUIRE);
}

static void task_free(task *t) {
    if (!t) return;
    free((void *)t->rq.event);
    free((void *)t->rq.attach_ids);
    free((void *)t->rq.text);
    for (size_t i = 0; i < t->rq.n_extra; i++) free((void *)t->rq.extra[i]);
    free((void *)t->rq.extra);
    free((void *)t->rq.webhook_token);
    free((void *)t->rq.file_key);
    free((void *)t->rq.file_name);
    free((void *)t->rq.file_mime);
    free(t);
}

void ocd_dlp_result_free(ocd_dlp_result *r) {
    if (!r) return;
    free(r->text);
    for (size_t i = 0; i < r->n_extra; i++) free(r->extra[i]);
    free(r->extra);
    r->text = NULL; r->extra = NULL; r->n_extra = 0; r->text_len = 0;
}

static void push_result(ocd_dlp *d, const ocd_dlp_result *r) {
    rnode *n = calloc(1, sizeof *n);
    pthread_mutex_lock(&d->mu);
    if (n) {
        n->r = *r;
        if (d->rtail) d->rtail->next = n; else d->rhead = n;
        d->rtail = n;
    }
    pthread_mutex_unlock(&d->mu);
    if (!n) { ocd_dlp_result tmp = *r; ocd_dlp_result_free(&tmp); }
    uint64_t one = 1;
    ssize_t wr = write(d->evfd, &one, sizeof one);
    (void)wr;
}

/* The channel's and the author's names, read on the worker's own connection. */
static void read_names(worker *w, const ocd_dlp_request *rq, ocd_dlp_names *nm, int *unknown_hook) {
    memset(nm, 0, sizeof *nm);
    nm->channel_id = rq->channel_id;
    nm->author_id = rq->author_id;
    *unknown_hook = 0;
    if (!w->rdb && w->d->cfg.db_path) {
        if (sqlite3_open_v2(w->d->cfg.db_path, &w->rdb, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, NULL) != SQLITE_OK) {
            sqlite3_close(w->rdb);
            w->rdb = NULL;
        } else sqlite3_busy_timeout(w->rdb, 1000);
    }
    if (!w->rdb) return;
    sqlite3_stmt *st = NULL;
    if (rq->webhook_token && rq->token_len) {
        /* A webhook's post: its channel, and its label as the author's name. */
        uint8_t hash[OCD_SHA256_LEN];
        *unknown_hook = 1;
        if (ocd_sha256(rq->webhook_token, rq->token_len, hash) == 0 &&
            sqlite3_prepare_v2(w->rdb, "SELECT channel_id, creator_id, COALESCE(label,'') FROM webhooks WHERE token_hash=?1 AND disabled=0;",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_TRANSIENT);
            if (sqlite3_step(st) == SQLITE_ROW) {
                *unknown_hook = 0;
                nm->channel_id = (uint64_t)sqlite3_column_int64(st, 0);
                nm->author_id = (uint64_t)sqlite3_column_int64(st, 1);
                snprintf(nm->author_name, sizeof nm->author_name, "%s", (const char *)sqlite3_column_text(st, 2));
            }
        }
        sqlite3_finalize(st); st = NULL;
    }
    if (!nm->channel_id && rq->call_id &&
        sqlite3_prepare_v2(w->rdb, "SELECT id FROM channels WHERE call_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)rq->call_id);
        if (sqlite3_step(st) == SQLITE_ROW) nm->channel_id = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st); st = NULL;
    if (nm->channel_id && sqlite3_prepare_v2(w->rdb,
            "SELECT kind, COALESCE(name,''), is_public, (SELECT COUNT(*) FROM channel_members m WHERE m.channel_id=c.id) "
            "FROM channels c WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)nm->channel_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const char *kind = (const char *)sqlite3_column_text(st, 0);
            int dm = kind && !strcmp(kind, "dm");
            snprintf(nm->channel_kind, sizeof nm->channel_kind, "%s",
                     dm ? (sqlite3_column_int(st, 3) > 2 ? "group_dm" : "dm")
                        : (sqlite3_column_int(st, 2) ? "public" : "private"));
            snprintf(nm->channel_name, sizeof nm->channel_name, "%s", (const char *)sqlite3_column_text(st, 1));
        }
    }
    sqlite3_finalize(st); st = NULL;
    if (nm->author_id && !(rq->webhook_token && rq->token_len) && sqlite3_prepare_v2(w->rdb,
            "SELECT COALESCE(NULLIF(display_name,''), subject, ''), COALESCE(email,'') FROM users WHERE id=?1;",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)nm->author_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            snprintf(nm->author_name, sizeof nm->author_name, "%s", (const char *)sqlite3_column_text(st, 0));
            snprintf(nm->author_email, sizeof nm->author_email, "%s", (const char *)sqlite3_column_text(st, 1));
        }
    }
    sqlite3_finalize(st);
}

/* What a file's body is estimated to hold at its peak: the base64 and the body
 * around it, and a piece being read. */
static uint64_t file_peak(uint64_t size) {
    return ((size + 2) / 3) * 4 * 2 + DLP_READ_PIECE + 64 * 1024;
}

typedef struct { ocd_dlp *d; uint64_t deadline_ms; } heavy_quit_ctx;
static int heavy_quit(void *ctx) {
    heavy_quit_ctx *q = ctx;
    return dlp_stopping(q->d) || ocs_clock_mono_ms() >= q->deadline_ms;
}

/* The file's bytes, base64, onto the heap: 0, or a cause. */
static int read_file_b64(ocd_dlp *d, const ocd_dlp_request *rq, char **out, size_t *out_len) {
    *out = NULL; *out_len = 0;
    if (!d->cfg.blobs || !rq->file_key) return OCD_DLP_F_FILE_READ;
    uint64_t size = 0;
    ocd_blob_reader *br = ocd_blob_get_begin(d->cfg.blobs, rq->file_key, &size);
    if (!br) return OCD_DLP_F_FILE_READ;
    size_t cap = (size_t)((size + 2) / 3) * 4 + 1;
    char *b64 = malloc(cap);
    unsigned char *piece = malloc(DLP_READ_PIECE);
    int rc = 0;
    size_t used = 0, held = 0;
    if (!b64 || !piece) rc = OCD_DLP_F_MEMORY;
    while (!rc) {
        long got = ocd_blob_get_chunk(br, piece + held, DLP_READ_PIECE - held);
        if (got < 0) { rc = OCD_DLP_F_FILE_READ; break; }
        held += (size_t)got;
        int end = got == 0;
        size_t take = end ? held : held - held % 3;
        if (take) {
            size_t olen = 0;
            if (mbedtls_base64_encode((unsigned char *)b64 + used, cap - used, &olen, piece, take) != 0) {
                rc = OCD_DLP_F_FILE_READ; break;
            }
            used += olen;
            memmove(piece, piece + take, held - take);
            held -= take;
        }
        if (end) break;
    }
    ocd_blob_get_close(br);
    free(piece);
    if (rc) { free(b64); return rc; }
    b64[used] = '\0';
    *out = b64;
    *out_len = used;
    return 0;
}

static void new_request_id(char out[OCD_DLP_ID_LEN + 1]) {
    static const char hx[] = "0123456789abcdef";
    uint8_t r[OCD_DLP_ID_LEN / 2];
    if (ocd_rand_bytes(r, sizeof r) != 0) memset(r, 0, sizeof r);
    for (size_t i = 0; i < sizeof r; i++) { out[2 * i] = hx[r[i] >> 4]; out[2 * i + 1] = hx[r[i] & 15]; }
    out[OCD_DLP_ID_LEN] = '\0';
}

static int cause_of(int https_cause) {
    switch (https_cause) {
    case OCD_HTTPS_TLS:       return OCD_DLP_F_TLS;
    case OCD_HTTPS_TIMEOUT:   return OCD_DLP_F_TIMEOUT;
    case OCD_HTTPS_IO:        return OCD_DLP_F_IO;
    case OCD_HTTPS_TOO_LARGE: return OCD_DLP_F_TOO_LARGE;
    default:                  return OCD_DLP_F_CONNECT;
    }
}

/* One scan, start to verdict: 0 with `res` filled, or 1 when a stepped pool
 * must come back to it (a file's memory not yet granted, its deadline not
 * yet passed). */
static int run_scan(worker *w, task *t, ocd_dlp_result *res) {
    ocd_dlp *d = w->d;
    const ocd_dlp_request *rq = &t->rq;
    memset(res, 0, sizeof *res);
    res->tag = rq->tag;
    new_request_id(res->request_id);
    int file = rq->kind == OCD_DLP_FILE;
    if (!t->deadline_ms)
        t->deadline_ms = ocs_clock_mono_ms() + (uint64_t)(file ? d->cfg.file_timeout_ms : d->cfg.timeout_ms);
    uint64_t deadline = t->deadline_ms;
    ocd_dlp_names nm;
    int unknown_hook = 0;
    read_names(w, rq, &nm, &unknown_hook);
    res->channel_id = nm.channel_id;
    res->author_id = nm.author_id;
    if (unknown_hook) {
        /* No such webhook: nothing to scan, and the writer refuses the post. */
        res->verdict = OCD_DLP_ALLOW;
        return 0;
    }
    char *body = NULL;
    size_t blen = 0;
    if (file) {
        if (rq->file_size > d->cfg.max_file_bytes) { fail_with(res, OCD_DLP_F_FILE_SIZE); return 0; }
        if (!t->asked) {
            t->asked = 1;
            if (!ocd_heavy_ask_for(d->cfg.heavy, &t->ask, OCD_HEAVY_DLP, file_peak(rq->file_size)) && d->threaded) {
                heavy_quit_ctx q = { d, deadline };
                if (!ocd_heavy_wait(d->cfg.heavy, &t->ask, heavy_quit, &q)) {
                    ocd_heavy_release(d->cfg.heavy, &t->ask);
                    t->asked = 0;
                    fail_with(res, dlp_stopping(d) ? OCD_DLP_F_STOPPED : OCD_DLP_F_MEMORY);
                    return 0;
                }
            }
        }
        if (!ocd_heavy_granted(d->cfg.heavy, &t->ask)) {
            /* Stepped: asked, not granted; tried again at a later step, until its time is up. */
            if (ocs_clock_mono_ms() < deadline && !dlp_stopping(d)) return 1;
            ocd_heavy_release(d->cfg.heavy, &t->ask);
            t->asked = 0;
            fail_with(res, dlp_stopping(d) ? OCD_DLP_F_STOPPED : OCD_DLP_F_MEMORY);
            return 0;
        }
        char *b64 = NULL;
        size_t b64_len = 0;
        int rc = read_file_b64(d, rq, &b64, &b64_len);
        if (rc) { ocd_heavy_release(d->cfg.heavy, &t->ask); t->asked = 0; fail_with(res, rc); return 0; }
        body = ocd_dlp_file_body(&d->cfg, rq, &nm, res->request_id, ocs_clock_wall_ms(), b64, b64_len, &blen);
        free(b64);
    } else {
        body = ocd_dlp_message_body(&d->cfg, rq, &nm, res->request_id, ocs_clock_wall_ms(), &blen);
    }
    if (!body) {
        if (t->asked) { ocd_heavy_release(d->cfg.heavy, &t->ask); t->asked = 0; }
        fail_with(res, OCD_DLP_F_MEMORY);
        return 0;
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        if (dlp_stopping(d)) { fail_with(res, OCD_DLP_F_STOPPED); break; }
        char hdrs[1024];
        if (ocd_dlp_sign(&d->cfg, d->path, body, blen, (long)ocs_clock_wall_s(), hdrs, sizeof hdrs) != 0) {
            fail_with(res, OCD_DLP_F_CONNECT);
            break;
        }
        ocd_https_resp hr;
        int cause = 0;
        char err[256] = "";
        if (ocd_https_keep_post(w->keep, d->cfg.url, "application/json", body, blen, hdrs, deadline,
                                &hr, &cause, err, sizeof err) != 0) {
            fail_with(res, dlp_stopping(d) ? OCD_DLP_F_STOPPED : cause_of(cause));
        } else {
            ocd_dlp_read_answer(rq->kind, rq->text_len > 0, rq->n_extra, hr.status, hr.body, hr.body_len, res);
            ocd_https_resp_free(&hr);
        }
        if (res->verdict != OCD_DLP_FAILED) break;
        /* No retry past the deadline: the connection itself takes nothing
         * after it, so a late answer is a timeout, never a verdict. */
        uint64_t now = ocs_clock_mono_ms();
        if (now >= deadline || deadline - now < DLP_RETRY_MIN_MS || res->cause == OCD_DLP_F_STOPPED) break;
    }
    free(body);
    if (t->asked) { ocd_heavy_release(d->cfg.heavy, &t->ask); t->asked = 0; }
    return 0;
}

static task *take(ocd_dlp *d) {
    task *t = d->head;
    if (t) {
        d->head = t->next;
        if (!d->head) d->tail = NULL;
        d->queued--;
        d->running++;
    }
    return t;
}

static void done(ocd_dlp *d, task *t, ocd_dlp_result *res) {
    push_result(d, res);
    pthread_mutex_lock(&d->mu);
    d->running--;
    pthread_mutex_unlock(&d->mu);
    task_free(t);
    OCD_HARNESS_WORK_END();
}

static void *worker_main(void *arg) {
    worker *w = arg;
    ocd_dlp *d = w->d;
    for (;;) {
        pthread_mutex_lock(&d->mu);
        while (!d->head && !d->stopping) pthread_cond_wait(&d->cv, &d->mu);
        if (d->stopping) { pthread_mutex_unlock(&d->mu); break; }
        task *t = take(d);
        pthread_mutex_unlock(&d->mu);
        ocd_dlp_result res;
        run_scan(w, t, &res);                    /* threaded: never deferred */
        done(d, t, &res);
    }
    return NULL;
}

size_t ocd_dlp_step(ocd_dlp *d) {
    if (!d || d->threaded) return 0;
    size_t n = 0;
    pthread_mutex_lock(&d->mu);
    int round = d->queued;               /* each waiting one once: a deferred one waits for the next step */
    pthread_mutex_unlock(&d->mu);
    for (int i = 0; i < round; i++) {
        pthread_mutex_lock(&d->mu);
        task *t = take(d);
        pthread_mutex_unlock(&d->mu);
        if (!t) break;
        ocd_dlp_result res;
        if (run_scan(&d->w[0], t, &res)) {
            pthread_mutex_lock(&d->mu);
            d->running--;
            d->queued++;
            t->next = NULL;
            if (d->tail) d->tail->next = t; else d->head = t;
            d->tail = t;
            pthread_mutex_unlock(&d->mu);
            continue;
        }
        done(d, t, &res);
        n++;
    }
    return n;
}

static ocd_dlp *make(const ocd_dlp_config *cfg, int threaded) {
    if (!cfg || !cfg->url) return NULL;
    ocd_dlp *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->cfg = *cfg;
    d->cfg.url = dupn(cfg->url);
    d->cfg.secret = dupn(cfg->secret);
    d->cfg.audience = dupn(cfg->audience);
    d->cfg.privkey_pem = dupn(cfg->privkey_pem);
    d->cfg.workspace = dupn(cfg->workspace);
    d->cfg.db_path = dupn(cfg->db_path);
    d->cfg.anchor_pem = NULL;
    if (cfg->anchor_pem && cfg->anchor_len) {
        char *a = malloc(cfg->anchor_len);
        if (a) { memcpy(a, cfg->anchor_pem, cfg->anchor_len); d->cfg.anchor_pem = a; }
    }
    if (!d->cfg.timeout_ms) d->cfg.timeout_ms = 1000;
    if (!d->cfg.file_timeout_ms) d->cfg.file_timeout_ms = 10000;
    if (!d->cfg.queue_max) d->cfg.queue_max = OCD_DLP_QUEUE_MAX;
    /* The path central's signature covers: what follows the authority. */
    const char *p = strstr(d->cfg.url ? d->cfg.url : "", "://");
    p = p ? p + 3 : "";
    p += strcspn(p, "/?#");
    d->path = strdup(*p ? p : "/");
    d->n_workers = threaded ? (cfg->workers > 0 ? cfg->workers : OCD_DLP_WORKERS) : 1;
    d->w = calloc((size_t)d->n_workers, sizeof *d->w);
    d->evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    pthread_mutex_init(&d->mu, NULL);
    pthread_cond_init(&d->cv, NULL);
    if (!d->cfg.url || !d->path || !d->w || d->evfd < 0 || (cfg->anchor_len && !d->cfg.anchor_pem)) {
        d->n_workers = d->w ? d->n_workers : 0;
        ocd_dlp_stop(d);
        return NULL;
    }
    for (int i = 0; i < d->n_workers; i++) {
        d->w[i].d = d;
        d->w[i].keep = ocd_https_keep_new(d->cfg.anchor_pem, d->cfg.anchor_pem ? cfg->anchor_len : 0, OCD_DLP_ANSWER_MAX);
        if (!d->w[i].keep) { ocd_dlp_stop(d); return NULL; }
        ocd_https_keep_set_stop(d->w[i].keep, dlp_stopping, d);
    }
    if (threaded) {
        for (int i = 0; i < d->n_workers; i++) {
            if (pthread_create(&d->w[i].thread, NULL, worker_main, &d->w[i]) != 0) {
                d->n_workers = i;
                d->threaded = 1;
                ocd_dlp_stop(d);
                return NULL;
            }
        }
        d->threaded = 1;
    }
    return d;
}

ocd_dlp *ocd_dlp_start(const ocd_dlp_config *cfg) { return make(cfg, 1); }
ocd_dlp *ocd_dlp_new(const ocd_dlp_config *cfg) { return make(cfg, 0); }

static const char **dup_strs(const char *const *v, size_t n) {
    if (!n) return NULL;
    const char **o = calloc(n, sizeof *o);
    if (!o) return NULL;
    for (size_t i = 0; i < n; i++) if (!(o[i] = strdup(v[i] ? v[i] : ""))) {
        for (size_t k = 0; k < i; k++) free((void *)o[k]);
        free(o);
        return NULL;
    }
    return o;
}

static void *dup_mem(const void *p, size_t n) {
    if (!p || !n) return NULL;
    void *o = malloc(n + 1);
    if (o) { memcpy(o, p, n); ((char *)o)[n] = '\0'; }
    return o;
}

int ocd_dlp_submit(ocd_dlp *d, const ocd_dlp_request *rq) {
    if (!d || !rq) return -1;
    size_t n_extra = rq->n_extra > OCD_DLP_EXTRA_MAX ? OCD_DLP_EXTRA_MAX : rq->n_extra;
    task *t = calloc(1, sizeof *t);
    if (!t) return -1;
    t->rq = *rq;
    t->rq.n_extra = n_extra;
    t->rq.event = dupn(rq->event ? rq->event : "send");
    t->rq.attach_ids = dup_mem(rq->attach_ids, rq->n_attach * sizeof *rq->attach_ids);
    t->rq.text = dup_mem(rq->text, rq->text_len);
    t->rq.extra = (const char *const *)dup_strs(rq->extra, n_extra);
    t->rq.webhook_token = dup_mem(rq->webhook_token, rq->token_len);
    t->rq.file_key = dupn(rq->file_key);
    t->rq.file_name = dupn(rq->file_name);
    t->rq.file_mime = dupn(rq->file_mime);
    if (!t->rq.event || (rq->n_attach && !t->rq.attach_ids) || (rq->text_len && !t->rq.text) ||
        (n_extra && !t->rq.extra) || (rq->token_len && !t->rq.webhook_token) ||
        (rq->file_key && !t->rq.file_key) || (rq->file_name && !t->rq.file_name) ||
        (rq->file_mime && !t->rq.file_mime)) {
        task_free(t);
        return -1;
    }
    pthread_mutex_lock(&d->mu);
    if (d->stopping || d->queued >= d->cfg.queue_max) {
        pthread_mutex_unlock(&d->mu);
        task_free(t);
        return -1;
    }
    if (d->tail) d->tail->next = t; else d->head = t;
    d->tail = t;
    d->queued++;
    OCD_HARNESS_WORK_BEGIN();
    pthread_cond_signal(&d->cv);
    pthread_mutex_unlock(&d->mu);
    return 0;
}

int ocd_dlp_eventfd(ocd_dlp *d) { return d ? d->evfd : -1; }

int ocd_dlp_next(ocd_dlp *d, ocd_dlp_result *r) {
    if (!d) return 0;
    pthread_mutex_lock(&d->mu);
    rnode *n = d->rhead;
    if (n) {
        d->rhead = n->next;
        if (!d->rhead) d->rtail = NULL;
    }
    pthread_mutex_unlock(&d->mu);
    if (!n) return 0;
    *r = n->r;
    free(n);
    return 1;
}

int ocd_dlp_pending(ocd_dlp *d) {
    if (!d) return 0;
    pthread_mutex_lock(&d->mu);
    int n = d->queued + d->running;
    pthread_mutex_unlock(&d->mu);
    return n;
}

void ocd_dlp_stop(ocd_dlp *d) {
    if (!d) return;
    pthread_mutex_lock(&d->mu);
    __atomic_store_n(&d->stopping, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&d->cv);
    pthread_mutex_unlock(&d->mu);
    if (d->cfg.heavy) ocd_heavy_wake(d->cfg.heavy);
    if (d->threaded)
        for (int i = 0; i < d->n_workers; i++) pthread_join(d->w[i].thread, NULL);
    for (task *t = d->head, *n; t; t = n) {
        n = t->next;
        if (t->asked) ocd_heavy_release(d->cfg.heavy, &t->ask);
        task_free(t);
        OCD_HARNESS_WORK_END();
    }
    for (rnode *r = d->rhead, *n; r; r = n) { n = r->next; ocd_dlp_result_free(&r->r); free(r); }
    for (int i = 0; d->w && i < d->n_workers; i++) {
        ocd_https_keep_free(d->w[i].keep);
        if (d->w[i].rdb) sqlite3_close(d->w[i].rdb);
    }
    free(d->w);
    if (d->evfd >= 0) close(d->evfd);
    pthread_mutex_destroy(&d->mu);
    pthread_cond_destroy(&d->cv);
    free((void *)d->cfg.url);
    free((void *)d->cfg.secret);
    free((void *)d->cfg.audience);
    free((void *)d->cfg.privkey_pem);
    free((void *)d->cfg.workspace);
    free((void *)d->cfg.db_path);
    free((void *)d->cfg.anchor_pem);
    free(d->path);
    free(d);
}
