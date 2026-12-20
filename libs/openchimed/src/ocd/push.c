/* Outbound mobile-push emitter (ARCH-85). See push.h. The outbound HTTP mirrors
 * the enrollment client (libs/openchimed/src/ocd/enroll.c) over the CA-verifying TLS wrapper; JSON
 * is emitted with snprintf and parsed with the vendored jsmn (declarations only —
 * the impl lives in libs/openchimed/src/ocd/jwt.c's TU). Recipient selection is plain SQLite on a
 * dedicated read-only connection. */

#include "ocs/clock.h"
#include "oct/json.h"
#include "ocd/activity.h"
#include "ocd/push.h"
#include "ocd/harness.h"
#include "ocw/central.h"
#include "oct/notify.h"
#include "ocd/config.h"   /* OPENCHIME_DEFAULT_QUIET_HOURS */
#include "ocn/tls.h"
#include "ocd/https_client.h"   /* the outgoing-request hook */

#include <mbedtls/base64.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>

#define JSMN_HEADER
#include "jsmn.h"
#include "ocn/sock.h"   /* ocn_connect_any */
#include "oct/url.h"    /* oct_url_authority, oct_url_hostheader */

#include <netdb.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define PUSH_MAX_TARGETS 256
#define PUSH_MAX_QUEUE   4096

/* --- RNG ------------------------------------------------------------------- */

typedef struct {
    mbedtls_entropy_context  entropy;
    mbedtls_ctr_drbg_context drbg;
} push_rng;

static int rng_init(push_rng *r) {
    mbedtls_entropy_init(&r->entropy);
    mbedtls_ctr_drbg_init(&r->drbg);
    const char *pers = "oc-push";
    return mbedtls_ctr_drbg_seed(&r->drbg, mbedtls_entropy_func, &r->entropy,
                                 (const unsigned char *)pers, strlen(pers));
}

static void rng_free(push_rng *r) {
    mbedtls_ctr_drbg_free(&r->drbg);
    mbedtls_entropy_free(&r->entropy);
}

static int b64_std(const uint8_t *in, size_t inlen, char *out, size_t outcap, size_t *outlen) {
    size_t ol = 0;
    if (mbedtls_base64_encode((unsigned char *)out, outcap, &ol, in, inlen) != 0) return -1;
    out[ol] = '\0';
    *outlen = ol;
    return 0;
}

/* --- minimal JSON reads (flat object + a string array), from libs/openchimed/src/ocd/enroll.c - */

#define PUSH_MAX_TOKENS 512

static int tok_eq(const char *js, const jsmntok_t *t, const char *s) {
    int len = t->end - t->start;
    return t->type == JSMN_STRING && len == (int)strlen(s) &&
           strncmp(js + t->start, s, (size_t)len) == 0;
}

static int skip_tok(const jsmntok_t *t, int i, int ntok) {
    if (i >= ntok) return i;
    if (t[i].type == JSMN_STRING || t[i].type == JSMN_PRIMITIVE) return i + 1;
    int j = i + 1;
    if (t[i].type == JSMN_OBJECT) {
        for (int c = 0; c < t[i].size; c++) { j = skip_tok(t, j, ntok); j = skip_tok(t, j, ntok); }
    } else if (t[i].type == JSMN_ARRAY) {
        for (int c = 0; c < t[i].size; c++) j = skip_tok(t, j, ntok);
    }
    return j;
}

static int find_value(const char *js, const jsmntok_t *t, int ntok, const char *key) {
    if (ntok < 1 || t[0].type != JSMN_OBJECT) return -1;
    int i = 1;
    for (int c = 0; c < t[0].size && i + 1 < ntok; c++) {
        int vidx = i + 1;
        if (tok_eq(js, &t[i], key)) return vidx;
        i = skip_tok(t, vidx, ntok);
    }
    return -1;
}

/* Iterate the string elements of the top-level "staleTokens" array, invoking cb
 * for each. Returns the number seen. */
static int json_stale_tokens(const char *js, size_t jlen, void (*cb)(void *, const char *), void *ud) {
    jsmntok_t toks[PUSH_MAX_TOKENS];
    jsmn_parser p;
    jsmn_init(&p);
    int n = jsmn_parse(&p, js, jlen, toks, PUSH_MAX_TOKENS);
    if (oct_json_well_formed(toks, n) != 0) return 0;
    int v = find_value(js, toks, n, "staleTokens");
    if (v < 0 || toks[v].type != JSMN_ARRAY) return 0;
    int count = toks[v].size;
    int idx = v + 1;
    int seen = 0;
    for (int i = 0; i < count && idx < n; i++) {
        if (toks[idx].type == JSMN_STRING) {
            size_t len = (size_t)(toks[idx].end - toks[idx].start);
            char tk[OCW_DEVICE_TOKEN_MAX];
            if (len < sizeof tk) {
                memcpy(tk, js + toks[idx].start, len);
                tk[len] = '\0';
                cb(ud, tk);
                seen++;
            }
        }
        idx = skip_tok(toks, idx, n);
    }
    return seen;
}

/* --- outbound HTTP over CA-verified TLS (adapted from libs/openchimed/src/ocd/enroll.c) ------ */

typedef struct {
    char host[256];
    char endpoint[300];   /* host[:port]; sized above host+port so "%s:%s" can't truncate */
    char port[16];
    int  use_tls;
    ocn_tls_client tls;
} push_ctx;

typedef struct {
    int         fd;
    int         tls;
    ocn_tls_conn conn;
} push_conn;

static int parse_url(const char *url, push_ctx *ctx) {
    memset(ctx, 0, sizeof *ctx);
    if (!oct_url_transport_ok(url)) return -1;   /* never in the clear but to loopback */
    const char *p = url;
    if (strncmp(p, "https://", 8) == 0) { p += 8; ctx->use_tls = 1; snprintf(ctx->port, sizeof ctx->port, "443"); }
    else if (strncmp(p, "http://", 7) == 0) { p += 7; ctx->use_tls = 0; snprintf(ctx->port, sizeof ctx->port, "80"); }
    else return -1;

    /* host, host:port, [v6] or [v6]:port (url.h); the Host header brackets v6. */
    size_t i = strcspn(p, "/");
    if (oct_url_authority(p, i, ctx->host, sizeof ctx->host, ctx->port, sizeof ctx->port) != 0) return -1;

    int is_default = (ctx->use_tls && strcmp(ctx->port, "443") == 0) ||
                     (!ctx->use_tls && strcmp(ctx->port, "80") == 0);
    if (oct_url_hostheader(ctx->host, is_default ? NULL : ctx->port,
                          ctx->endpoint, sizeof ctx->endpoint) != 0) return -1;
    return 0;
}

static int tcp_connect(const push_ctx *ctx) {
    /* Each address bounded (sock.h): a dead IPv6 route costs seconds, not minutes. */
    int fd = ocn_connect_any(ctx->host, atoi(ctx->port), OCN_CONNECT_PER_ADDR_MS);
    if (fd >= 0) {
        struct timeval tv = { 30, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    }
    return fd;
}

static int conn_open(push_conn *c, push_ctx *ctx) {
    memset(c, 0, sizeof *c);
    c->fd = tcp_connect(ctx);
    if (c->fd < 0) return -1;
    if (!ctx->use_tls) return 0;
    if (ocn_tls_conn_init(&c->conn, &ctx->tls.conf, c->fd) != 0) { close(c->fd); return -1; }
    if (ocn_tls_conn_set_hostname(&c->conn, ctx->host) != 0) { ocn_tls_conn_free(&c->conn); close(c->fd); return -1; }
    for (;;) {
        ocn_tls_status st = ocn_tls_handshake(&c->conn);
        if (st == OCN_TLS_OK) break;
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
        ocn_tls_conn_free(&c->conn); close(c->fd);
        return -1;
    }
    c->tls = 1;
    return 0;
}

static void conn_close(push_conn *c) {
    if (!c) return;
    if (c->tls) ocn_tls_conn_free(&c->conn);
    if (c->fd >= 0) close(c->fd);
    c->fd = -1; c->tls = 0;
}

static int conn_write(push_conn *c, const void *buf, size_t len) {
    const char *p = buf; size_t sent = 0;
    while (sent < len) {
        if (c->tls) {
            size_t n = 0;
            ocn_tls_status st = ocn_tls_write(&c->conn, p + sent, len - sent, &n);
            if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
            if (st != OCN_TLS_OK || n == 0) return -1;
            sent += n;
        } else {
            ssize_t n = write(c->fd, p + sent, len - sent);
            if (n <= 0) return -1;
            sent += (size_t)n;
        }
    }
    return 0;
}

static long conn_read(push_conn *c, void *buf, size_t cap) {
    if (c->tls) {
        for (;;) {
            size_t n = 0;
            ocn_tls_status st = ocn_tls_read(&c->conn, buf, cap, &n);
            if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
            if (st == OCN_TLS_CLOSED) return 0;
            if (st != OCN_TLS_OK) return -1;
            return (long)n;
        }
    }
    ssize_t n = read(c->fd, buf, cap);
    return (n < 0) ? -1 : (long)n;
}

/* A signed request to `path` (e.g. OCW_CENTRAL_PUSH_NOTIFY): POST with a JSON
 * body, or GET with none. Adds the three ARCH-85 signature headers. Reads the whole response (Connection: close) and de-chunks a
 * Transfer-Encoding: chunked reply (servers commonly use it for dynamic JSON). */
static int read_answer(char *raw, size_t total, int *status, char *resp, size_t resp_cap, size_t *resp_len);

static int request_signed(push_ctx *ctx, const char *method, const char *path, const char *audience,
                          long ts, const char *sig, const char *body, int *status,
                          char *resp, size_t resp_cap, size_t *resp_len) {
    char head[1024];
    size_t blen = strlen(body);
    int get = strcmp(method, "GET") == 0;
    int n = snprintf(head, sizeof head,
        "%s %s HTTP/1.1\r\nHost: %s\r\n"
        "%s"
        "X-OpenChime-Audience: %s\r\nX-OpenChime-Timestamp: %ld\r\nX-OpenChime-Signature: %s\r\n"
        OCD_MACHINE_SIG_VERSION_HEADER
        "Content-Length: %zu\r\nConnection: close\r\n\r\n",
        method, path, ctx->endpoint, get ? "" : "Content-Type: application/json\r\n", audience, ts, sig, blen);
    if (n < 0 || n >= (int)sizeof head) return -1;
    {
        char url[700];
        snprintf(url, sizeof url, "%s://%s%s", ctx->use_tls ? "https" : "http", ctx->endpoint, path);
        ocd_https_req rq = { method, url, head, body, blen };
        ocd_https_resp hr;
        int h = ocd_https_seam_ask(&rq, &hr, NULL, 0);
        if (h == -1) return -1;
        if (h == 0) {
            size_t bl = hr.body_len < resp_cap - 1 ? hr.body_len : resp_cap - 1;
            memcpy(resp, hr.body, bl);
            resp[bl] = '\0';
            *resp_len = bl;
            *status = hr.status;
            ocd_https_resp_free(&hr);
            return 0;
        }
    }
    push_conn c;
    if (conn_open(&c, ctx) != 0) return -1;
    if (conn_write(&c, head, (size_t)n) != 0 || (blen && conn_write(&c, body, blen) != 0)) {
        conn_close(&c);
        return -1;
    }

    /* Room for the answer's head and as much body as the caller takes. */
    size_t rawcap = resp_cap + 8192;
    char *raw = malloc(rawcap);
    if (!raw) { conn_close(&c); return -1; }
    size_t total = 0;
    for (;;) {
        if (total >= rawcap - 1) break;
        long r = conn_read(&c, raw + total, rawcap - 1 - total);
        if (r < 0) { conn_close(&c); free(raw); return -1; }
        if (r == 0) break;
        total += (size_t)r;
    }
    conn_close(&c);
    raw[total] = '\0';
    int rc = read_answer(raw, total, status, resp, resp_cap, resp_len);
    free(raw);
    return rc;
}

/* An HTTP answer read whole into `raw`: its status, and its body de-chunked. */
static int read_answer(char *raw, size_t total, int *status, char *resp, size_t resp_cap, size_t *resp_len) {
    char *term = strstr(raw, "\r\n\r\n");
    if (!term || strncmp(raw, "HTTP/1.", 7) != 0) return -1;
    *status = atoi(raw + 9);

    int chunked = 0;
    for (char *p = raw; p < term; ) {
        char *eol = strstr(p, "\r\n");
        if (!eol || eol > term) break;
        if (strncasecmp(p, "Transfer-Encoding:", 18) == 0 && strcasestr(p, "chunked")) chunked = 1;
        p = eol + 2;
    }

    char *rbody = term + 4;
    char *end = raw + total;
    size_t out = 0;
    if (chunked) {
        char *p = rbody;
        while (p < end) {
            char *nl = memchr(p, '\n', (size_t)(end - p));
            if (!nl) break;
            long sz = strtol(p, NULL, 16);
            p = nl + 1;
            if (sz <= 0) break;
            if (p + sz > end) sz = (long)(end - p);
            if (out + (size_t)sz < resp_cap - 1) { memcpy(resp + out, p, (size_t)sz); out += (size_t)sz; }
            p += sz;
            if (p < end && *p == '\r') p++;
            if (p < end && *p == '\n') p++;
        }
    } else {
        size_t bl = (size_t)(end - rbody);
        if (bl > resp_cap - 1) bl = resp_cap - 1;
        memcpy(resp, rbody, bl);
        out = bl;
    }
    resp[out] = '\0';
    *resp_len = out;
    return 0;
}

/* --- a signed request, for the other emitters ------------------------------ */

struct ocd_machine_http { push_ctx ctx; };

ocd_machine_http *ocd_machine_http_open(const char *url) {
    if (!url || !*url) return NULL;
    ocd_machine_http *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    if (parse_url(url, &h->ctx) != 0 ||
        (h->ctx.use_tls && ocn_tls_client_init_ca(&h->ctx.tls) != 0)) {
        free(h);
        return NULL;
    }
    return h;
}

int ocd_machine_http_post_read(ocd_machine_http *h, const char *path, const char *audience,
                              const char *privkey_pem, const char *body, int *status,
                              char *resp, size_t resp_cap) {
    if (!h || !path || !audience || !privkey_pem || !body || !status || !resp || resp_cap == 0) return -1;
    resp[0] = '\0';
    long ts = (long)ocs_clock_wall_s();
    char sig[512];
    if (ocd_push_sign(privkey_pem, "POST", path, audience, body, ts, sig, sizeof sig) != 0) return -1;
    size_t rlen = 0;
    return request_signed(&h->ctx, "POST", path, audience, ts, sig, body, status, resp, resp_cap, &rlen);
}

int ocd_machine_http_get_read(ocd_machine_http *h, const char *path, const char *audience,
                             const char *privkey_pem, int *status, char *resp, size_t resp_cap,
                             size_t *resp_len) {
    if (!h || !path || !audience || !privkey_pem || !status || !resp || resp_cap == 0 || !resp_len) return -1;
    resp[0] = '\0';
    *resp_len = 0;
    long ts = (long)ocs_clock_wall_s();
    char sig[512];
    if (ocd_push_sign(privkey_pem, "GET", path, audience, "", ts, sig, sizeof sig) != 0) return -1;
    return request_signed(&h->ctx, "GET", path, audience, ts, sig, "", status, resp, resp_cap, resp_len);
}

int ocd_machine_http_post(ocd_machine_http *h, const char *path, const char *audience,
                         const char *privkey_pem, const char *body, int *status) {
    char resp[1024];
    return ocd_machine_http_post_read(h, path, audience, privkey_pem, body, status, resp, sizeof resp);
}

void ocd_machine_http_close(ocd_machine_http *h) {
    if (!h) return;
    if (h->ctx.use_tls) ocn_tls_client_free(&h->ctx.tls);
    free(h);
}

/* --- exposed helpers ------------------------------------------------------- */

/* REQ-131's helper, kept because REQ-136 subsumed the WINDOW, not the arithmetic:
 * it is still what "inside a daily range" means, and the tests that pin the
 * midnight-wrap behaviour are pinning this. */
/* REQ-131's helper, kept because REQ-136 subsumed the WINDOW, not the
 * arithmetic: the tests that pin the midnight-wrap behaviour pin this. */
int ocd_push_dnd_active(int enabled, int start_min, int end_min, int now_min) {
    if (!enabled) return 0;
    return oct_notify_in_window(start_min, end_min, now_min);
}

static int collect(sqlite3 *db, uint64_t channel_id, uint64_t author_id,
                   uint64_t message_id, uint64_t root_id, uint64_t invitee, int now_min,
                   uint64_t now_ms, ocd_push_target *out, int max) {
    sqlite3_stmt *st = NULL;
    /* ONE evaluator, asked once per recipient. This query FETCHES the nine
     * inputs the notify decision takes and decides none of them; the order they
     * compose in is oct_notify_decide()'s, in libs/octext/, which the clients call
     * too (ARCH-89, ARCH-103, REQ-134/135/136/137/061/278).
     *
     * It used to state that order here, in the WHERE clause, while each client
     * stated it again in its own toast gate — nine inputs feeding one boolean
     * in three places. They had drifted: keywords, priority people and mute
     * were honoured by push and ignored by the desktop toast, and the SQL read
     * one recipient's keyword row as an audience for the whole channel. A rule
     * written once cannot disagree with itself. */
    if (sqlite3_prepare_v2(db,
            /* The schedule resolved (REQ-136): a member who never set their
             * own follows the workspace's default (?7, -1 for none, then its
             * window ?8-?9), as their clients are told it is. */
            "SELECT dt.platform, dt.token, "
            "       CASE WHEN u.dnd_own = 0 AND ?7 >= 0 THEN ?7 ELSE u.dnd_mode END, "
            "       CASE WHEN u.dnd_own = 0 AND ?7 >= 0 THEN ?8 ELSE u.allow_start_min END, "
            "       CASE WHEN u.dnd_own = 0 AND ?7 >= 0 THEN ?9 ELSE u.allow_end_min END, "
            "       u.dnd_until_ms, u.tz_offset_min, "
            "       ns.weekday IS NOT NULL, COALESCE(ns.enabled,0), "
            "       COALESCE(ns.start_min,0), COALESCE(ns.end_min,0), "
            /* Is the AUTHOR one of this recipient's priority people (REQ-135)?
             * A statement about who, evaluated against the sender — which is why
             * it cannot be a level. */
            "       EXISTS(SELECT 1 FROM priority_people pp "
            "               WHERE pp.user_id = cm.user_id AND pp.person_id = ?2), "
            /* Mute (REQ-137) and the resolved level (REQ-134): the fallback is
             * the user's GLOBAL default, not a hardcoded ALL — "notify me only
             * when mentioned, everywhere" has to hold for the channels the user
             * never opened a preference on, which is most of them. */
            /* A timed mute whose instant (?4 is now) has passed is over,
             * even before the sweep has cleared it: a push lost in those
             * seconds would be the one the person was waiting for. */
            "       CASE WHEN COALESCE(np.muted_until_ms, 0) > 0 AND np.muted_until_ms <= ?4 "
            "            THEN 0 ELSE COALESCE(np.muted, 0) END, "
            "       COALESCE(np.level, u.notify_default), "
            /* MENTIONED: this message names this recipient, personally or by a
             * broadcast audience. @here means "people around right now", but
             * presence lives in the net thread's memory, not the database, and
             * the push worker holds its own read-only connection (ARCH-66) — so
             * for the PUSH decision all three broadcasts are treated alike.
             * Recorded rather than silently approximated: the cost is that
             * @here may push someone who was already looking.
             *
             * The broadcast kinds are NAMED (1,2,3) rather than tested as
             * `kind <> 0`. A keyword hit is kind 4 in this same table (ARCH-103,
             * SCHEMA §3q), so `<> 0` made one recipient\'s private keyword row
             * read as an audience: every MENTIONS-level member of the channel
             * was pushed because somebody else\'s word appeared. A kind this
             * predicate does not know is not a broadcast. */
            /* A call invitation (REQ-302) is addressed to its invitee
             * alone and counts as mentioning them (?6 names them, 0 for a
             * message): muted, quiet and paused still silence it. */
            "       ( ?6 <> 0 OR "
            "       EXISTS(SELECT 1 FROM mentions mn WHERE mn.message_id = ?3 "
            "               AND (  (mn.user_id = cm.user_id AND mn.kind IN (0,5)) "
            "                   OR mn.kind IN (1,2,3) )) ), "
            /* KEYWORD_HIT, separately: REQ-135 makes it part of the MENTIONS
             * level rather than a switch of its own, and it is always personal
             * — the row carries the user whose term matched. */
            "       EXISTS(SELECT 1 FROM mentions mn WHERE mn.message_id = ?3 "
            "               AND mn.user_id = cm.user_id AND mn.kind = 4), "
            /* THREAD_REPLY: a reply in a thread you are IN (REQ-061), which
             * satisfies MENTIONS the same way an @-mention does — another way
             * to pass the level, not a bypass of it. The rule itself is
             * OCD_THREAD_PARTICIPANT_SQL, which the thread list and the
             * per-recipient byte on THREAD_REPLY also ask, so the view, the
             * toast and the push cannot disagree about who is in a thread.
             *
             * 0 for an ordinary send: the ?5 <> 0 test makes this false, so a
             * channel message keeps exactly the audience it had. */
            "       ( ?5 <> 0 AND "
                    OCD_THREAD_PARTICIPANT_SQL("cm.user_id", "?5") " ), "
            /* MUTED_AUTHOR: has this recipient muted the author? Nothing from a
             * muted person reaches them, a call's starter included (?2 is the
             * starter for an invitation). */
            "       EXISTS(SELECT 1 FROM muted_users mu "
            "               WHERE mu.user_id = cm.user_id AND mu.muted_id = ?2) "
            "FROM channel_members cm "
            "JOIN device_tokens dt ON dt.user_id = cm.user_id "
            "JOIN users u ON u.id = cm.user_id "
            "LEFT JOIN notification_prefs np "
            "  ON np.user_id = cm.user_id AND np.channel_id = cm.channel_id "
            /* The recipient's LOCAL weekday, from the instant and their stored
             * offset: 1970-01-01 was a Thursday, hence the +4. */
            "LEFT JOIN notify_schedule ns "
            "  ON ns.user_id = cm.user_id "
            " AND ns.weekday = ((((?4/60000) + u.tz_offset_min)/1440) + 4) % 7 "
            /* Everything left in WHERE is ADDRESSING, not policy: who is in the
             * room, who can be reached, and whose account is live. Every rule
             * about whether a reachable member wants this message is a column
             * above and is decided by oct_notify_decide below. That split is the
             * point of this query (ARCH-89, ARCH-103): the precedence order used
             * to be stated twice, once in SQL and once in each client, and the
             * two had already drifted. */
            "WHERE cm.channel_id = ?1 AND cm.user_id <> ?2 AND u.disabled = 0 "
            "  AND (?6 = 0 OR cm.user_id = ?6) "
            /* Addressing too: a message a block withheld from this member was
             * never delivered to them, so there is nothing to tell their phone. */
            "  AND NOT EXISTS(SELECT 1 FROM withheld_messages wm "
            "                  WHERE wm.user_id = cm.user_id AND wm.message_id = ?3)"
            /* Nor one below their history floor: added after it, from then on.
             * An invitation has no message (?3 is 0) and is not held back. */
            "  AND (?3 = 0 OR" OCD_SQL_ABOVE_FLOOR("cm.user_id", "?3") ");",
            -1, &st, NULL) != SQLITE_OK) {
        return 0;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)author_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)message_id);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)now_ms);
    /* 0 for an ordinary send: the branch above is then dead by its own ?5 <> 0
     * test, so a channel message keeps exactly the audience it had. */
    sqlite3_bind_int64(st, 5, (sqlite3_int64)root_id);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)invitee);
    {
        int dm = -1, ds = 0, de = 0;
        if (!ocd_config_quiet_hours(ocd_config_get()->default_quiet_hours, &dm, &ds, &de)) dm = -1;
        sqlite3_bind_int(st, 7, dm);
        sqlite3_bind_int(st, 8, ds);
        sqlite3_bind_int(st, 9, de);
    }

    int n = 0;
    while (n < max && sqlite3_step(st) == SQLITE_ROW) {
        int mode        = sqlite3_column_int(st, 2);
        int base_start  = sqlite3_column_int(st, 3);
        int base_end    = sqlite3_column_int(st, 4);
        uint64_t until  = (uint64_t)sqlite3_column_int64(st, 5);
        int tz_off      = sqlite3_column_int(st, 6);
        int day_present = sqlite3_column_int(st, 7);
        int day_enabled = sqlite3_column_int(st, 8);
        int day_start   = sqlite3_column_int(st, 9);
        int day_end     = sqlite3_column_int(st, 10);
        int vip         = sqlite3_column_int(st, 11);
        int muted       = sqlite3_column_int(st, 12);
        unsigned level  = (unsigned)sqlite3_column_int(st, 13);
        int mentioned   = sqlite3_column_int(st, 14);
        int keyword_hit = sqlite3_column_int(st, 15);
        int thread_reply= sqlite3_column_int(st, 16);
        int muted_author= sqlite3_column_int(st, 17);
        /* The recipient's own clock, not the server's (REQ-136). */
        long long lmin  = (long long)(now_ms / 60000) + tz_off;
        int local_min   = (int)(((lmin % 1440) + 1440) % 1440);
        int weekday     = (int)(((lmin / 1440) + 4) % 7);
        if (weekday < 0) weekday += 7;
        (void)now_min;

        int quiet  = oct_notify_quiet(mode, base_start, base_end,
                                     day_present, day_enabled,
                                     day_start, day_end, local_min, weekday);
        /* A PAUSE (REQ-278), the other half of do-not-disturb: an absolute
         * instant, compared to now rather than swept anywhere. */
        int paused = until && until > (uint64_t)now_ms;

        /* `own` is 0, not because the author never matches but because the
         * query already excluded them (cm.user_id <> ?2) — that is addressing,
         * not policy: an author has no device row to push to in this audience
         * at all. The argument stays in the call so the shape of the decision
         * is the same one the clients make, where the author IS in the model. */
        if (!oct_notify_decide(0, muted, muted_author, vip, level,
                              mentioned, keyword_hit, thread_reply,
                              quiet, paused)) continue;

        const char *platform = (const char *)sqlite3_column_text(st, 0);
        const char *token    = (const char *)sqlite3_column_text(st, 1);
        if (!token || !*token) continue;
        out[n].platform = (platform && strcmp(platform, "fcm") == 0) ? OCW_PUSH_FCM : OCW_PUSH_APNS;
        snprintf(out[n].token, sizeof out[n].token, "%s", token);
        n++;
    }
    sqlite3_finalize(st);
    return n;
}

int ocd_push_collect(sqlite3 *db, uint64_t channel_id, uint64_t author_id,
                    uint64_t message_id, uint64_t root_id, int now_min,
                    uint64_t now_ms, ocd_push_target *out, int max) {
    return collect(db, channel_id, author_id, message_id, root_id, 0, now_min, now_ms, out, max);
}

int ocd_push_collect_call(sqlite3 *db, uint64_t channel_id, uint64_t inviter, uint64_t invitee,
                         uint64_t now_ms, ocd_push_target *out, int max) {
    if (!invitee) return 0;
    return collect(db, channel_id, inviter, 0, 0, invitee, 0, now_ms, out, max);
}

int ocd_push_sign(const char *privkey_pem, const char *method, const char *path, const char *audience,
                 const char *body, long ts, char *sig_b64, size_t sig_cap) {
    push_rng rng;
    if (rng_init(&rng) != 0) { rng_free(&rng); return -1; }

    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    int rc = -1;
    if (mbedtls_pk_parse_key(&pk, (const unsigned char *)privkey_pem, strlen(privkey_pem) + 1,
                             NULL, 0, mbedtls_ctr_drbg_random, &rng.drbg) != 0) goto done;

    uint8_t bh[32];
    if (mbedtls_sha256((const unsigned char *)body, strlen(body), bh, 0) != 0) goto done;
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", bh[i]);

    char canon[1024];
    int cn = snprintf(canon, sizeof canon, "openchime-machine-v2|%s|%s|%s|%ld|%s", method, path, audience, ts, hex);
    if (cn < 0 || cn >= (int)sizeof canon) goto done;

    uint8_t h[32];
    if (mbedtls_sha256((const unsigned char *)canon, (size_t)cn, h, 0) != 0) goto done;

    uint8_t der[MBEDTLS_PK_SIGNATURE_MAX_SIZE];
    size_t der_len = 0;
    if (mbedtls_pk_sign(&pk, MBEDTLS_MD_SHA256, h, sizeof h, der, sizeof der, &der_len,
                        mbedtls_ctr_drbg_random, &rng.drbg) != 0) goto done;

    size_t sl = 0;
    if (b64_std(der, der_len, sig_b64, sig_cap, &sl) != 0) goto done;
    rc = 0;

done:
    mbedtls_pk_free(&pk);
    rng_free(&rng);
    return rc;
}

int ocd_push_build_body(uint64_t channel_id, const ocd_push_target *targets, int n,
                       char *out, size_t cap) {
    return ocd_push_build_body_kind(channel_id, 0, targets, n, out, cap);
}

int ocd_push_build_body_kind(uint64_t channel_id, int call, const ocd_push_target *targets, int n,
                            char *out, size_t cap) {
    char chbuf[24];
    snprintf(chbuf, sizeof chbuf, "%llu", (unsigned long long)channel_id);

    int w = snprintf(out, cap, "{\"notifications\":[");
    if (w < 0 || (size_t)w >= cap) return -1;
    size_t off = (size_t)w;

    int sent = 0;
    for (int i = 0; i < n; i++) {
        /* Checked when registered; a row from before that check, or one that is
         * not a token, is left out rather than written raw into the JSON. */
        if (!ocw_device_token_ok((const uint8_t *)targets[i].token, strlen(targets[i].token))) continue;
        const char *plat = targets[i].platform == OCW_PUSH_FCM ? "fcm" : "apns";
        w = snprintf(out + off, cap - off,
                     "%s{\"platform\":\"%s\",\"token\":\"%s\",\"channelId\":\"%s\"%s}",
                     sent++ ? "," : "", plat, targets[i].token, chbuf,
                     call == OCD_PUSH_KIND_REMINDER ? ",\"kind\":\"reminder\""
                     : call ? ",\"kind\":\"call\"" : "");
        if (w < 0 || (size_t)w >= cap - off) return -1;
        off += (size_t)w;
    }
    if (!sent) return -1;   /* nobody to wake: nothing to send */
    w = snprintf(out + off, cap - off, "]}");
    if (w < 0 || (size_t)w >= cap - off) return -1;
    return 0;
}

/* --- worker ---------------------------------------------------------------- */

typedef struct pnode {
    uint64_t channel_id;
    uint64_t author_id;
    uint64_t message_id;   /* what makes the MENTIONS level answerable */
    uint64_t root_id;      /* thread root for a reply, 0 for a channel send */
    uint64_t invitee;      /* a call invitation's invitee, or a reminder's owner; 0 for a message */
    int      kind;         /* with invitee: OCD_PUSH_KIND_CALL or OCD_PUSH_KIND_REMINDER */
    struct pnode *next;
} pnode;

struct ocd_push {
    ocd_dbwriter    *dbw;         /* borrowed; for pruning stale tokens */
    push_ctx        ctx;
    char           *audience;
    char           *privkey;
    sqlite3        *rdb;         /* own read-only connection */

    pthread_t       thread;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    pnode          *head, *tail;
    int             qlen;
    int             stopping;
    int             started;
};

static void prune_cb(void *ud, const char *token) {
    ocd_push *p = ud;
    ocd_dbwriter_prune_device_token(p->dbw, token);
}

static void do_notify(ocd_push *p, uint64_t now_ms, uint64_t channel_id, uint64_t author_id,
                      uint64_t message_id, uint64_t root_id, uint64_t invitee, int kind) {
    time_t nowsec = (time_t)(now_ms / 1000);
    int now_min = (int)((nowsec / 60) % 1440);      /* minutes-of-day UTC */

    ocd_push_target targets[PUSH_MAX_TARGETS];
    int n = invitee
          ? ocd_push_collect_call(p->rdb, channel_id, author_id, invitee, (uint64_t)nowsec * 1000ull,
                                 targets, PUSH_MAX_TARGETS)
          : ocd_push_collect(p->rdb, channel_id, author_id, message_id, root_id,
                            now_min, (uint64_t)nowsec * 1000ull, targets,
                            PUSH_MAX_TARGETS);
    if (n <= 0) return;

    size_t cap = (size_t)n * (OCW_DEVICE_TOKEN_MAX + 112) + 64;
    char *body = malloc(cap);
    if (!body) return;
    if (ocd_push_build_body_kind(channel_id, invitee ? kind : 0, targets, n, body, cap) != 0) { free(body); return; }

    long ts = (long)nowsec;
    char sig[512];
    if (ocd_push_sign(p->privkey, "POST", OCW_CENTRAL_PUSH_NOTIFY, p->audience, body, ts, sig, sizeof sig) != 0) {
        free(body);
        return;
    }

    int status = 0;
    char resp[8192];
    size_t rlen = 0;
    if (request_signed(&p->ctx, "POST", OCW_CENTRAL_PUSH_NOTIFY, p->audience, ts, sig, body,
                    &status, resp, sizeof resp, &rlen) == 0 &&
        status == 200) {
        json_stale_tokens(resp, rlen, prune_cb, p);
    }
    free(body);
}

int ocd_push_step(ocd_push *p, uint64_t now_ms) {
    if (!p) return 0;
    int done = 0;
    for (;;) {
        pthread_mutex_lock(&p->mu);
        pnode *node = p->head;
        if (node) {
            p->head = node->next;
            if (!p->head) p->tail = NULL;
            p->qlen--;
        }
        pthread_mutex_unlock(&p->mu);
        if (!node) break;
        do_notify(p, now_ms, node->channel_id, node->author_id, node->message_id, node->root_id,
                  node->invitee, node->kind);
        free(node);
        OCD_HARNESS_WORK_END(); ocd_activity_end(OCD_BUSY_OUTGOING);
        done++;
    }
    return done;
}

/* The thread: asleep until something is queued, then a step; on stop, what is
 * queued is sent first. */
static void *worker(void *arg) {
    ocd_push *p = arg;
    pthread_mutex_lock(&p->mu);
    for (;;) {
        while (!p->stopping && !p->head) pthread_cond_wait(&p->cv, &p->mu);
        if (p->stopping && !p->head) break;
        pthread_mutex_unlock(&p->mu);
        ocd_push_step(p, ocs_clock_wall_ms());
        pthread_mutex_lock(&p->mu);
    }
    pthread_mutex_unlock(&p->mu);
    return NULL;
}

ocd_push *ocd_push_new(const char *db_path, ocd_dbwriter *dbw,
                     const char *push_url, const char *audience,
                     const char *privkey_pem) {
    if (!db_path || !dbw || !push_url || !*push_url || !audience || !privkey_pem) return NULL;

    ocd_push *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->dbw = dbw;
    p->audience = strdup(audience);
    p->privkey = strdup(privkey_pem);
    if (!p->audience || !p->privkey) goto fail;

    if (parse_url(push_url, &p->ctx) != 0) goto fail;
    if (p->ctx.use_tls && ocn_tls_client_init_ca(&p->ctx.tls) != 0) goto fail;

    if (sqlite3_open_v2(db_path, &p->rdb, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) goto fail_db;
    /* A replicator's checkpoint holds the database for a moment (ARCH-3): a
     * read waits for it rather than failing. */
    sqlite3_busy_timeout(p->rdb, 5000);

    if (pthread_mutex_init(&p->mu, NULL) != 0) goto fail_db;
    if (pthread_cond_init(&p->cv, NULL) != 0) { pthread_mutex_destroy(&p->mu); goto fail_db; }
    return p;

fail_db:
    sqlite3_close(p->rdb);
    if (p->ctx.use_tls) ocn_tls_client_free(&p->ctx.tls);
fail:
    free(p->audience);
    free(p->privkey);
    free(p);
    return NULL;
}

ocd_push *ocd_push_start(const char *db_path, ocd_dbwriter *dbw,
                       const char *push_url, const char *audience,
                       const char *privkey_pem) {
    ocd_push *p = ocd_push_new(db_path, dbw, push_url, audience, privkey_pem);
    if (!p) return NULL;
    if (pthread_create(&p->thread, NULL, worker, p) != 0) {
        ocd_push_stop(p);
        return NULL;
    }
    p->started = 1;
    return p;
}

static void enqueue(ocd_push *p, uint64_t channel_id, uint64_t author_id,
                    uint64_t message_id, uint64_t root_id, uint64_t invitee, int kind) {
    if (!p) return;
    pthread_mutex_lock(&p->mu);
    if (p->stopping || p->qlen >= PUSH_MAX_QUEUE) { pthread_mutex_unlock(&p->mu); return; }
    pnode *node = calloc(1, sizeof *node);
    if (!node) { pthread_mutex_unlock(&p->mu); return; }
    node->channel_id = channel_id;
    node->author_id = author_id;
    node->message_id = message_id;
    node->root_id = root_id;
    node->invitee = invitee;
    node->kind = kind;
    if (p->tail) p->tail->next = node; else p->head = node;
    p->tail = node;
    p->qlen++;
    OCD_HARNESS_WORK_BEGIN(); ocd_activity_begin(OCD_BUSY_OUTGOING);   /* until it is sent (harness.h) */
    pthread_cond_signal(&p->cv);
    pthread_mutex_unlock(&p->mu);
}

void ocd_push_notify(ocd_push *p, uint64_t channel_id, uint64_t author_id,
                    uint64_t message_id, uint64_t root_id) {
    enqueue(p, channel_id, author_id, message_id, root_id, 0, 0);
}

void ocd_push_notify_call(ocd_push *p, uint64_t channel_id, uint64_t inviter, uint64_t invitee) {
    if (invitee) enqueue(p, channel_id, inviter, 0, 0, invitee, OCD_PUSH_KIND_CALL);
}

void ocd_push_notify_reminder(ocd_push *p, uint64_t channel_id, uint64_t user_id) {
    if (user_id) enqueue(p, channel_id, 0, 0, 0, user_id, OCD_PUSH_KIND_REMINDER);
}

void ocd_push_stop(ocd_push *p) {
    if (!p) return;
    if (p->started) {
        pthread_mutex_lock(&p->mu);
        p->stopping = 1;
        pthread_cond_broadcast(&p->cv);
        pthread_mutex_unlock(&p->mu);
        pthread_join(p->thread, NULL);
    }
    pthread_cond_destroy(&p->cv);
    pthread_mutex_destroy(&p->mu);
    for (pnode *n = p->head; n; ) { pnode *nx = n->next; free(n); n = nx; OCD_HARNESS_WORK_END(); ocd_activity_end(OCD_BUSY_OUTGOING); }
    if (p->rdb) sqlite3_close(p->rdb);
    if (p->ctx.use_tls) ocn_tls_client_free(&p->ctx.tls);
    free(p->audience);
    free(p->privkey);
    free(p);
}
