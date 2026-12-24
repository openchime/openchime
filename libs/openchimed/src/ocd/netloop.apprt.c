/* The event loop (netloop.h): the in-workspace apps' runtime (apprt.h) as the
 * loop sees it (docs/details/APPS.md §10).
 *
 * - What runs: the writer's list of in-workspace installs (RT_LIST), asked at
 *   start and after any change to the apps; each loaded on a worker, again
 *   when its package changes, its switches and quarantine applied once it is.
 * - What an app is handed: its events (from the outgoing webhooks' queue,
 *   which keeps retrying them as an external app's), its commands, shortcuts
 *   and interactions (as Socket Mode carries them), its schedules when due,
 *   and its inbound webhooks (`/hooks/<token>`, §11).
 * - What an app asks of the daemon, from a worker that waits for it: a Web
 *   API method, run as its bot through the HTTP API's own path (the same
 *   scope, membership and content checks, the same budgets and audit); a
 *   response_url; a service, through the writer.
 * - A person connecting an account to a provider an app names: the daemon's
 *   own pages, `/apps/connect/<state>` and the provider's return.
 * - An app stopped after its overruns: quarantined by the writer, and each
 *   owner and admin told by the app's bot. */

#include "ocd/netloop.priv.h"
#include "ocd/harness.h"
#include "ocd/apprt.h"
#include "ocd/webapi.h"
#include "oct/json.h"

#include <ctype.h>
#include <mbedtls/base64.h>
#include <sys/eventfd.h>

#define CALL_BIT       (1ull << 62)       /* a conn_id that is an app's call, not a connection */
#define SCHED_EVERY_MS 30000u
#define HOOK_RATE_MAX  60u                /* an install's inbound webhooks, a minute */
#define HOOK_BODY_MAX  (256u << 10)

/* ---- set before a loop starts (main.c) -------------------------------------- */

static ocd_apprt   *g_rt;
static ocd_apphost *g_host;

void ocd_netloop_set_apprt(struct ocd_apprt *rt, struct ocd_apphost *host) {
    __atomic_store_n(&g_host, host, __ATOMIC_RELEASE);
    __atomic_store_n(&g_rt, rt, __ATOMIC_RELEASE);
}

/* ---- from the workers to the loop -------------------------------------------- */

typedef struct waiter {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int             done;
    char           *answer;
    char            err[96];
} waiter;

enum { Q_CALL = 1, Q_DONE, Q_QUARANTINED, Q_LINKED };

typedef struct qitem {
    struct qitem *next;
    int           kind;
    uint64_t      install, ticket, conn_id, user;
    int           rc;
    char         *what;         /* a call's kind; a link's provider */
    char         *json;         /* a call's arguments; a run's answer; a link's tokens */
    char         *text;         /* a link's page */
    waiter       *w;
} qitem;

static pthread_mutex_t g_qmu = PTHREAD_MUTEX_INITIALIZER;
static qitem          *g_qhead, *g_qtail;
static int             g_efd = -1;
static int             g_open;      /* a loop is taking calls */

static void q_push(qitem *q) {
    pthread_mutex_lock(&g_qmu);
    if (g_qtail) g_qtail->next = q; else g_qhead = q;
    g_qtail = q;
    int fd = g_efd;
    pthread_mutex_unlock(&g_qmu);
    uint64_t one = 1;
    if (fd >= 0) (void)!write(fd, &one, sizeof one);
}

static void q_free(qitem *q) {
    free(q->what);
    free(q->json);
    free(q->text);
    free(q);
}

static void wake(waiter *w, char *answer, const char *err) {
    pthread_mutex_lock(&w->mu);
    w->answer = answer;
    if (!answer) snprintf(w->err, sizeof w->err, "%s", err ? err : "unavailable");
    w->done = 1;
    pthread_cond_signal(&w->cv);
    pthread_mutex_unlock(&w->mu);
}

/* ocd_apphost's loop: on a worker, waited for. */
char *ocd_netloop_apprt_loop(void *ctx, uint64_t install, const char *kind, const char *json, char *err, size_t cap) {
    (void)ctx;
    waiter w;
    memset(&w, 0, sizeof w);
    pthread_mutex_init(&w.mu, NULL);
    pthread_cond_init(&w.cv, NULL);
    qitem *q = calloc(1, sizeof *q);
    int ok = q && (q->what = strdup(kind)) && (q->json = strdup(json));
    if (ok) {
        q->kind = Q_CALL;
        q->install = install;
        q->w = &w;
    }
    /* Queued only while a loop takes calls, checked and queued at once: a
     * loop that stops answers everything queued before it did. */
    pthread_mutex_lock(&g_qmu);
    ok = ok && g_open;
    int fd = g_efd;
    if (ok) {
        if (g_qtail) g_qtail->next = q; else g_qhead = q;
        g_qtail = q;
    }
    pthread_mutex_unlock(&g_qmu);
    if (!ok) {
        if (q) q_free(q);
        snprintf(err, cap, "unavailable");
        pthread_cond_destroy(&w.cv);
        pthread_mutex_destroy(&w.mu);
        return NULL;
    }
    uint64_t one = 1;
    if (fd >= 0) (void)!write(fd, &one, sizeof one);
    pthread_mutex_lock(&w.mu);
    while (!w.done) pthread_cond_wait(&w.cv, &w.mu);
    pthread_mutex_unlock(&w.mu);
    if (!w.answer) snprintf(err, cap, "%s", w.err);
    pthread_cond_destroy(&w.cv);
    pthread_mutex_destroy(&w.mu);
    return w.answer;
}

void ocd_netloop_apprt_done(void *ctx, uint64_t install, uint64_t ticket, int rc, const char *answer) {
    (void)ctx;
    qitem *q = calloc(1, sizeof *q);
    if (!q) return;
    q->kind = Q_DONE;
    q->install = install;
    q->ticket = ticket;
    q->rc = rc;
    q->json = answer ? strdup(answer) : NULL;
    q_push(q);
}

void ocd_netloop_apprt_quarantined(void *ctx, uint64_t install, int why) {
    (void)ctx;
    qitem *q = calloc(1, sizeof *q);
    if (!q) return;
    q->kind = Q_QUARANTINED;
    q->install = install;
    q->rc = why;
    q_push(q);
}

/* ---- the loop's own state ----------------------------------------------------- */

typedef struct lapp {
    uint64_t install, bot, token_id;
    char     digest[65];
    char    *scopes;
    uint8_t  runtime_on, quarantined, loaded, seen;
} lapp;

enum { T_LOAD = 1, T_EVENT, T_RUN, T_HOOK, T_SCHED };
typedef struct { uint64_t ticket; int what; uint64_t a; } ticket_t;
typedef struct pcall { struct pcall *next; uint64_t id; waiter *w; } pcall;

static __thread lapp     *g_apps;
static __thread size_t    g_napps;
static __thread ticket_t *g_tks;
static __thread size_t    g_ntks, g_captks;
static __thread pcall    *g_calls;
static __thread uint64_t  g_call_seq, g_last_sched;
static __thread ocd_ratelimit *g_hook_rl;
__thread int ocd_nl_apprt_fd = -1;

int ocd_nl_apprt_is_call(uint64_t conn_id) { return (conn_id & CALL_BIT) != 0; }
int ocd_nl_apprt_on(void) { return __atomic_load_n(&g_rt, __ATOMIC_ACQUIRE) != NULL && ocd_nl_apprt_fd >= 0; }

static lapp *app_of(uint64_t install) {
    for (size_t i = 0; i < g_napps; i++) if (g_apps[i].install == install) return &g_apps[i];
    return NULL;
}

/* A run handed to the runtime, remembered until its end is taken: counted as
 * the harness's work for as long (harness.h), so a SYNC is answered only once
 * the app has answered and what it said is stored and sent. */
static void tk_add(uint64_t ticket, int what, uint64_t a) {
    if (g_ntks == g_captks) {
        size_t cap = g_captks ? g_captks * 2 : 32;
        ticket_t *t = realloc(g_tks, cap * sizeof *t);
        if (!t) return;
        g_tks = t;
        g_captks = cap;
    }
    g_tks[g_ntks++] = (ticket_t){ ticket, what, a };
    OCD_HARNESS_WORK_BEGIN();
}

static int tk_take(uint64_t ticket, ticket_t *out) {
    for (size_t i = 0; i < g_ntks; i++)
        if (g_tks[i].ticket == ticket) { *out = g_tks[i]; g_tks[i] = g_tks[--g_ntks]; return 1; }
    return 0;
}

void ocd_nl_apprt_answer(uint64_t id, const char *body, size_t len) {
    for (pcall **pp = &g_calls; *pp; pp = &(*pp)->next)
        if ((*pp)->id == id) {
            pcall *p = *pp;
            *pp = p->next;
            char *a = body ? strndup(body, len) : NULL;
            wake(p->w, a, a ? NULL : "internal_error");
            free(p);
            return;
        }
}

static void base_of(char *out, size_t cap) {
    const char *host = ocd_nl_workspace_address_now(ocd_config_get());
    snprintf(out, cap, "https://%s", host && host[0] ? host : "localhost");
}

/* ---- a run ------------------------------------------------------------------------ */

/* Run `type` with `body` (JSON) in `install`: 0 and remembered as `what`, or the
 * OCD_APPRT_* that refused it. */
static int submit_run(uint64_t install, const char *type, const char *body, int what, uint64_t a) {
    ocd_apprt *rt = __atomic_load_n(&g_rt, __ATOMIC_ACQUIRE);
    if (!rt) return OCD_APPRT_OFF;
#ifdef OC_TEST_SEAMS
    ocd_webapi_seam_sent(type, body && body[0] ? body : "{}");
#endif
    ocd_mcp_buf b = { 0 };
    ocd_mcp_put(&b, "{\"type\":");
    ocd_mcp_put_str(&b, type, strlen(type));
    ocd_mcp_put(&b, ",\"body\":");
    ocd_mcp_put(&b, body && body[0] ? body : "{}");
    ocd_mcp_put(&b, "}");
    if (b.failed) { ocd_mcp_buf_free(&b); return OCD_APPRT_HEAP; }
    uint64_t t = 0;
    int rc = ocd_apprt_submit(rt, install, b.p, &t);
    ocd_mcp_buf_free(&b);
    if (rc == OCD_APPRT_OK) tk_add(t, what, a);
    return rc;
}

/* An app's answer to a command or interaction, as an external app's is taken. */
static void run_answered(int ep, conn **conns, ocd_dbwriter *dbw, uint64_t tag, int rc, const char *answer) {
    const char *reason = rc == OCD_APPRT_OK ? "" : rc == OCD_APPRT_DEADLINE || rc == OCD_APPRT_BUDGET ? "timeout"
                       : rc == OCD_APPRT_ERROR ? "http_error" : "unreachable";
    ocd_nl_app_run_answered(ep, conns, dbw, tag, rc == OCD_APPRT_OK, reason,
                            rc == OCD_APPRT_OK && answer && answer[0] ? strdup(answer) : NULL);
}

int ocd_nl_apprt_run(int ep, conn **conns, ocd_dbwriter *dbw, uint64_t tag, uint64_t install, const char *type, const char *body) {
    (void)ep; (void)conns; (void)dbw;
    return submit_run(install, type, body, T_RUN, tag) == OCD_APPRT_OK ? 0 : -1;
}

/* An event from the outgoing webhooks' queue: its outcome goes back as a
 * delivery's does. An app that threw has had it; one that could not run it
 * is tried again later. */
static void event_done(ocd_dbwriter *dbw, uint64_t delivery, int rc) {
    ocd_job *j = ocd_job_new(OCD_JOB_OUTWH_DONE, 0);
    if (!j) return;
    j->owh_delivery = delivery;
    j->owh_app = 1;
    j->owh_ok = rc == OCD_APPRT_OK || rc == OCD_APPRT_ERROR;
    j->owh_reason = strdup(j->owh_ok ? "" : ocd_apprt_why(rc));
    ocd_dbwriter_submit(dbw, j);
}

void ocd_nl_apprt_event(ocd_dbwriter *dbw, const ocd_outwh_due *d) {
    int rc = submit_run(d->webhook_id, "event", d->payload, T_EVENT, d->id);
    if (rc != OCD_APPRT_OK) event_done(dbw, d->id, rc);
}

/* ---- the apps the runtime holds ------------------------------------------------- */

static void apply_switches(const lapp *a) {
    ocd_apprt *rt = __atomic_load_n(&g_rt, __ATOMIC_ACQUIRE);
    if (!rt || !a->loaded) return;
    ocd_apprt_app_enable(rt, a->install, a->runtime_on && !a->quarantined);
    if (a->quarantined) ocd_apprt_quarantine(rt, a->install);
}

void ocd_nl_apprt_refresh(ocd_dbwriter *dbw) {
    if (!__atomic_load_n(&g_rt, __ATOMIC_ACQUIRE)) return;
    ocd_job *j = ocd_job_new(OCD_JOB_APP_SVC, 0);
    if (!j) return;
    j->app_on = OCD_APPSVC_RT_LIST;
    ocd_dbwriter_submit(dbw, j);
}

static void rt_list(const ocd_dbres *r) {
    ocd_apprt *rt = __atomic_load_n(&g_rt, __ATOMIC_ACQUIRE);
    ocd_apphost *h = __atomic_load_n(&g_host, __ATOMIC_ACQUIRE);
    if (!rt) return;
    for (size_t i = 0; i < g_napps; i++) g_apps[i].seen = 0;
    for (size_t i = 0; i < r->n_rt_rows; i++) {
        const ocd_apprt_row *row = &r->rt_rows[i];
        lapp *a = app_of(row->install);
        if (!a) {
            lapp *g = realloc(g_apps, (g_napps + 1) * sizeof *g);
            if (!g) continue;
            g_apps = g;
            a = &g_apps[g_napps++];
            memset(a, 0, sizeof *a);
            a->install = row->install;
        }
        a->seen = 1;
        a->bot = row->bot_user_id;
        a->token_id = row->token_id;
        a->runtime_on = row->runtime_on;
        a->quarantined = row->quarantined;
        free(a->scopes);
        a->scopes = strdup(row->scopes ? row->scopes : "");
        if (h) ocd_apphost_set_app(h, row->install, row->manifest);
        if (strcmp(a->digest, row->digest) != 0 && row->source) {
            uint64_t t = 0;
            snprintf(a->digest, sizeof a->digest, "%s", row->digest);
            if (ocd_apprt_submit_load(rt, row->install, row->entry, row->source, row->source_len, &t) == OCD_APPRT_OK)
                tk_add(t, T_LOAD, row->install);
        } else apply_switches(a);
    }
    for (size_t i = 0; i < g_napps;) {
        if (g_apps[i].seen) { i++; continue; }
        ocd_apprt_unload(rt, g_apps[i].install);
        if (h) ocd_apphost_drop_app(h, g_apps[i].install);
        free(g_apps[i].scopes);
        g_apps[i] = g_apps[--g_napps];
    }
}

/* ---- an app's calls ------------------------------------------------------------- */

/* A service op from the bindings: one an app may ask for, of its own install. */
static void call_svc(ocd_dbwriter *dbw, uint64_t id, uint64_t install, const char *json) {
    oct_json d;
    if (oct_json_parse(&d, json, strlen(json)) != 0 || d.n < 1) { ocd_nl_apprt_answer(id, NULL, 0); return; }
    uint64_t op = 0, user = 0;
    int oi = oct_json_get(&d, 0, "op"), ui = oct_json_get(&d, 0, "user");
    if (oi >= 0) (void)oct_json_u64(&d, oi, &op);
    if (ui >= 0) (void)oct_json_u64(&d, ui, &user);
    int allowed = op == OCD_APPSVC_KV_GET || op == OCD_APPSVC_KV_SET || op == OCD_APPSVC_KV_DELETE || op == OCD_APPSVC_KV_LIST ||
                  op == OCD_APPSVC_FILE_PUT || op == OCD_APPSVC_FILE_GET || op == OCD_APPSVC_FILE_DELETE ||
                  op == OCD_APPSVC_FILE_LIST || op == OCD_APPSVC_SECRET_GET || op == OCD_APPSVC_LINK_URL ||
                  op == OCD_APPSVC_LINK_GET || op == OCD_APPSVC_LINK_STORE;
    ocd_job *j = allowed ? ocd_job_new(OCD_JOB_APP_SVC, id) : NULL;
    if (!j) { oct_json_free(&d); static const char NO[] = "{\"ok\":false,\"error\":\"not_allowed\"}"; ocd_nl_apprt_answer(id, NO, sizeof NO - 1); return; }
    j->app_on = (uint8_t)op;
    j->app_install_id = install;
    j->target_user_id = user;
    int ti = oct_json_get(&d, 0, "text"), vi = oct_json_get(&d, 0, "value"), bi = oct_json_get(&d, 0, "value_b64");
    if (ti >= 0 && d.t[ti].type == JSMN_STRING) {
        size_t n = (size_t)(d.t[ti].end - d.t[ti].start);
        if ((j->app_text = malloc(n + 1))) {
            long m = oct_json_unescape(d.js + d.t[ti].start, n, j->app_text, n + 1);
            if (m < 0) j->app_text[0] = '\0'; else j->app_text[m] = '\0';
        }
    }
    int vk = vi >= 0 ? vi : bi;
    if (vk >= 0 && d.t[vk].type == JSMN_STRING) {
        size_t n = (size_t)(d.t[vk].end - d.t[vk].start);
        uint8_t *buf = malloc(n + 1);
        long m = -1;
        if (buf && vk == vi) m = oct_json_unescape(d.js + d.t[vk].start, n, (char *)buf, n + 1);
        else if (buf) {
            char *esc = malloc(n + 1);
            long en = esc ? oct_json_unescape(d.js + d.t[vk].start, n, esc, n + 1) : -1;
            size_t olen = 0;
            if (en >= 0 && mbedtls_base64_decode(buf, n + 1, &olen, (const unsigned char *)esc, (size_t)en) == 0) m = (long)olen;
            free(esc);
        }
        if (m < 0) { free(buf); buf = NULL; m = 0; }
        j->app_pkg = buf;
        j->app_pkg_len = (size_t)m;
    }
    char base[300];
    base_of(base, sizeof base);
    j->wa_base = strdup(base);
    oct_json_free(&d);
    ocd_dbwriter_submit(dbw, j);
}

/* respond(): the response_url, as an external app's POST to it is taken. */
static void call_respond(ocd_dbwriter *dbw, uint64_t id, const char *json) {
    oct_json d;
    char url[600];
    static const char BAD[] = "{\"ok\":false,\"error\":\"expired_url\"}";
    if (oct_json_parse(&d, json, strlen(json)) != 0 || d.n < 1) { ocd_nl_apprt_answer(id, BAD, sizeof BAD - 1); return; }
    int mi = oct_json_get(&d, 0, "message");
    const char *tok = oct_json_get_str(&d, 0, "url", url, sizeof url) == 0 ? strstr(url, OCD_APP_RESPONSE_PREFIX) : NULL;
    ocd_job *j = tok && mi >= 0 ? ocd_job_new(OCD_JOB_APP_RESPOND, id) : NULL;
    if (!j) { oct_json_free(&d); ocd_nl_apprt_answer(id, BAD, sizeof BAD - 1); return; }
    tok += sizeof OCD_APP_RESPONSE_PREFIX - 1;
    j->app_text = strndup(tok, strcspn(tok, "?#"));
    size_t n = (size_t)(d.t[mi].end - d.t[mi].start);
    if ((j->app_pkg = malloc(n))) { memcpy(j->app_pkg, d.js + d.t[mi].start, n); j->app_pkg_len = n; }
    oct_json_free(&d);
    ocd_dbwriter_submit(dbw, j);
}

static void take_call(int ep, conn **conns, ocd_dbwriter *dbw, qitem *q) {
    lapp *a = app_of(q->install);
    pcall *p = calloc(1, sizeof *p);
    if (!p || !a) { free(p); wake(q->w, NULL, "unavailable"); return; }
    p->id = CALL_BIT | ++g_call_seq;
    p->w = q->w;
    p->next = g_calls;
    g_calls = p;
    q->w = NULL;
    if (!strcmp(q->what, "api")) {
        oct_json d;
        char method[64];
        char *args = NULL;
        if (oct_json_parse(&d, q->json, strlen(q->json)) == 0) {
            int ai = d.n > 0 ? oct_json_get(&d, 0, "args") : -1;
            if (ai >= 0 && oct_json_get_str(&d, 0, "method", method, sizeof method) == 0)
                args = strndup(d.js + d.t[ai].start, (size_t)(d.t[ai].end - d.t[ai].start));
            oct_json_free(&d);
        }
        char base[300];
        base_of(base, sizeof base);
        if (!args || ocd_nl_webapi_app_call(ep, conns, dbw, p->id, a->bot, a->token_id, a->scopes, base, method, args) != 0)
            ocd_nl_apprt_answer(p->id, NULL, 0);
        free(args);
    } else if (!strcmp(q->what, "svc")) call_svc(dbw, p->id, q->install, q->json);
    else if (!strcmp(q->what, "respond")) call_respond(dbw, p->id, q->json);
    else ocd_nl_apprt_answer(p->id, NULL, 0);
}

/* ---- telling the admins of a quarantine ----------------------------------------- */

static void post_as_bot(int ep, conn **conns, ocd_dbwriter *dbw, uint64_t bot, uint64_t to, const char *text) {
    ocd_mcp_buf b = { 0 };
    ocd_mcp_putf(&b, "{\"channel\":\"U%llu\",\"text\":", (unsigned long long)to);
    ocd_mcp_put_str(&b, text, strlen(text));
    ocd_mcp_put(&b, "}");
    ocd_webapi_args *args = calloc(1, sizeof *args);
    ocd_job *j = b.p && !b.failed && args ? ocd_job_new(OCD_JOB_WEBAPI_WRITE, 0) : NULL;
    if (!j || ocd_webapi_args_read(NULL, 0, b.p, b.len, 1, 0, args) != 0) {
        if (args) { ocd_webapi_args_free(args); free(args); }
        ocd_job_free(j);
        ocd_mcp_buf_free(&b);
        return;
    }
    ocd_mcp_buf_free(&b);
    j->wa_args = args;
    j->wa_method = (uint16_t)OCD_WA_CHAT_POST;
    j->user_id = bot;
    j->wa_bot = 1;
    j->wa_scopes = strdup("chat:write");
    if (ocd_job_set_body(j, text, strlen(text)) != 0) { ocd_job_free(j); return; }
    ocd_nl_submit_content(ep, conns, dbw, j, "send", 0);
}

static void quarantined_tell(int ep, conn **conns, ocd_dbwriter *dbw, const char *json) {
    oct_json d;
    if (!json || oct_json_parse(&d, json, strlen(json)) != 0 || d.n < 1) return;
    uint64_t bot = 0;
    char name[96] = "The app";
    int bi = oct_json_get(&d, 0, "bot"), ai = oct_json_get(&d, 0, "admins");
    if (bi >= 0) (void)oct_json_u64(&d, bi, &bot);
    (void)oct_json_get_str(&d, 0, "name", name, sizeof name);
    if (bot && ai >= 0 && d.t[ai].type == JSMN_ARRAY) {
        char text[300];
        snprintf(text, sizeof text, "%s was stopped: it ran over its limits three times in an hour. An owner or admin can turn it "
                 "on again in Apps.", name);
        int k = ai + 1;
        for (int i = 0; i < d.t[ai].size; i++, k = oct_json_skip(&d, k)) {
            uint64_t uid = 0;
            if (oct_json_u64(&d, k, &uid) == 0 && uid) post_as_bot(ep, conns, dbw, bot, uid, text);
        }
    }
    oct_json_free(&d);
}

/* ---- inbound webhooks (§11) ----------------------------------------------------- */

/* Replied; closed here once a result answered it, by the caller (ep < 0) as
 * the request came in. */
static void http_done(int ep, conn **conns, conn *c, int status, const char *ctype, const char *body, size_t len) {
    ocd_nl_http_reply(c, status, ctype, body, len);
    if (ep < 0) return;
    ocd_nl_flush_out(c);
    ocd_nl_conn_close(ep, conns, c->fd);
}

int ocd_nl_on_app_hook(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw) {
    static const char NF[] = "not found\n";
    const char *tok = req->path + sizeof OCD_APP_HOOK_PREFIX - 1;
    size_t tl = req->path_len - (sizeof OCD_APP_HOOK_PREFIX - 1);
    const char *q = memchr(tok, '?', tl);      /* the path has a length, and no NUL */
    if (q) tl = (size_t)(q - tok);
    int hex = tl == 48;
    for (size_t i = 0; hex && i < tl; i++) hex = isxdigit((unsigned char)tok[i]) != 0;
    if (!__atomic_load_n(&g_rt, __ATOMIC_ACQUIRE) || !hex) { ocd_nl_http_reply(c, 404, "text/plain", NF, sizeof NF - 1); return -1; }
    /* Paced per address: a wrong token is no install's, and is paced as one. */
    char key[64];
    snprintf(key, sizeof key, "hook:%.48s", tok);
    uint64_t now = ocd_nl_now_ms();
    if (!g_hook_rl) g_hook_rl = ocd_ratelimit_new(HOOK_RATE_MAX, 60000, 1024);
    if (g_hook_rl && ocd_ratelimit_blocked(g_hook_rl, key, now)) {
        static const char RL[] = "too many requests\n";
        ocd_nl_http_reply(c, 429, "text/plain", RL, sizeof RL - 1);
        return -1;
    }
    if (g_hook_rl) ocd_ratelimit_record(g_hook_rl, key, now);
    if (req->body_len > HOOK_BODY_MAX) { static const char TL[] = "too large\n"; ocd_nl_http_reply(c, 413, "text/plain", TL, sizeof TL - 1); return -1; }
    /* The request as the app is handed it. */
    ocd_mcp_buf b = { 0 };
    ocd_mcp_put(&b, "{\"method\":");
    ocd_mcp_put_str(&b, req->method, req->method_len);
    ocd_mcp_put(&b, ",\"query\":");
    ocd_mcp_put_str(&b, q ? q + 1 : "", q ? req->path_len - (size_t)(q + 1 - req->path) : 0);
    ocd_mcp_put(&b, ",\"content_type\":");
    const char *ct = req->is_json ? "application/json" : req->is_form ? "application/x-www-form-urlencoded" : "";
    ocd_mcp_put_str(&b, ct, strlen(ct));
    ocd_mcp_put(&b, ",\"body\":");
    ocd_mcp_put_str(&b, req->body ? req->body : "", req->body_len);
    ocd_mcp_put(&b, "}");
    ocd_job *j = !b.failed ? ocd_job_new(OCD_JOB_APP_SVC, c->conn_id) : NULL;
    if (!j) { ocd_mcp_buf_free(&b); ocd_nl_http_reply(c, 500, "text/plain", "", 0); return -1; }
    j->app_on = OCD_APPSVC_HOOK_FIND;
    j->app_text = strndup(tok, tl);
    free(c->apphook);
    c->apphook = b.p;
    c->http_pending = 1;
    ocd_dbwriter_submit(dbw, j);
    return 0;
}

static void hook_found(int ep, conn **conns, const ocd_dbres *r) {
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    static const char NF[] = "not found\n";
    if (!r->app_install_id || !c->apphook) { http_done(ep, conns, c, 404, "text/plain", NF, sizeof NF - 1); return; }
    int rc = submit_run(r->app_install_id, "webhook", c->apphook, T_HOOK, c->conn_id);
    if (rc != OCD_APPRT_OK) { static const char UN[] = "unavailable\n"; http_done(ep, conns, c, 503, "text/plain", UN, sizeof UN - 1); }
}

static void hook_answered(int ep, conn **conns, uint64_t conn_id, int rc, const char *answer) {
    conn *c = ocd_nl_find_by_id(conns, conn_id);
    if (!c) return;
    oct_json d;
    if (rc != OCD_APPRT_OK || !answer || oct_json_parse(&d, answer, strlen(answer)) != 0 || d.n < 1) {
        static const char ER[] = "the app failed\n";
        http_done(ep, conns, c, rc == OCD_APPRT_OK || rc == OCD_APPRT_ERROR ? 500 : 503, "text/plain", ER, sizeof ER - 1);
        return;
    }
    uint64_t status = 200;
    char ctype[128] = "text/plain";
    int si = oct_json_get(&d, 0, "status"), bi = oct_json_get(&d, 0, "body");
    if (si >= 0) (void)oct_json_u64(&d, si, &status);
    if (status < 200 || status > 599) status = 200;
    (void)oct_json_get_str(&d, 0, "content_type", ctype, sizeof ctype);
    for (char *p = ctype; *p; p++) if (*p == '\r' || *p == '\n') *p = ' ';
    char *body = NULL;
    long n = 0;
    if (bi >= 0 && d.t[bi].type == JSMN_STRING) {
        size_t raw = (size_t)(d.t[bi].end - d.t[bi].start);
        if ((body = malloc(raw + 1)) && (n = oct_json_unescape(d.js + d.t[bi].start, raw, body, raw + 1)) < 0) n = 0;
    }
    oct_json_free(&d);
    http_done(ep, conns, c, (int)status, ctype, body ? body : "", (size_t)n);
    free(body);
}

/* ---- a person connecting an account (§10.4) ------------------------------------ */

static void html_put(ocd_mcp_buf *b, const char *s) {
    for (; *s; s++) {
        if (*s == '<') ocd_mcp_put(b, "&lt;");
        else if (*s == '>') ocd_mcp_put(b, "&gt;");
        else if (*s == '&') ocd_mcp_put(b, "&amp;");
        else if (*s == '"') ocd_mcp_put(b, "&quot;");
        else ocd_mcp_putn(b, s, 1);
    }
}

static void page(int ep, conn **conns, conn *c, int status, const char *title, const char *text) {
    ocd_mcp_buf b = { 0 };
    ocd_mcp_put(&b, "<!doctype html><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width\"><title>");
    html_put(&b, title);
    ocd_mcp_put(&b, "</title><body style=\"font-family:sans-serif;max-width:32em;margin:3em auto\"><h1>");
    html_put(&b, title);
    ocd_mcp_put(&b, "</h1><p>");
    html_put(&b, text);
    ocd_mcp_put(&b, "</p></body>");
    if (b.failed) http_done(ep, conns, c, 500, "text/plain", "", 0);
    else http_done(ep, conns, c, status, "text/html; charset=utf-8", b.p, b.len);
    ocd_mcp_buf_free(&b);
}

/* Query parameter `name`, percent-decoded, into `out`. 1 if present. */
static int query_param(const char *path, size_t len, const char *name, char *out, size_t cap) {
    const char *q = memchr(path, '?', len);
    if (!q || !cap) return 0;
    size_t nl = strlen(name);
    for (const char *p = q + 1, *end = path + len; p < end;) {
        const char *amp = memchr(p, '&', (size_t)(end - p));
        const char *e = amp ? amp : end;
        if ((size_t)(e - p) > nl && !memcmp(p, name, nl) && p[nl] == '=') {
            size_t o = 0;
            for (const char *s = p + nl + 1; s < e && o + 1 < cap; s++) {
                if (*s == '+') out[o++] = ' ';
                else if (*s == '%' && e - s > 2 && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
                    char hx[3] = { s[1], s[2], 0 };
                    out[o++] = (char)strtol(hx, NULL, 16);
                    s += 2;
                } else out[o++] = *s;
            }
            out[o] = '\0';
            return 1;
        }
        p = e + 1;
    }
    return 0;
}

static void form_put(ocd_mcp_buf *b, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') ocd_mcp_putn(b, (const char *)p, 1);
        else ocd_mcp_putf(b, "%%%02X", *p);
    }
}

int ocd_nl_on_app_connect(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw) {
    static const char RET[] = OCD_APP_CONNECT_RETURN;
    int ret = req->path_len >= sizeof RET - 1 && !memcmp(req->path, RET, sizeof RET - 1) &&
              (req->path_len == sizeof RET - 1 || req->path[sizeof RET - 1] == '?');
    char state[64] = "";
    if (ret) {
        char perr[64];
        if (query_param(req->path, req->path_len, "error", perr, sizeof perr)) {
            page(-1, NULL, c, 400, "Not connected", "The provider did not connect your account. You can close this page.");
            return -1;
        }
        (void)query_param(req->path, req->path_len, "state", state, sizeof state);
    } else {
        const char *s = req->path + sizeof OCD_APP_CONNECT_PREFIX - 1;
        size_t n = req->path_len - (sizeof OCD_APP_CONNECT_PREFIX - 1);
        const char *q = memchr(s, '?', n);
        if (q) n = (size_t)(q - s);
        if (n < sizeof state) { memcpy(state, s, n); state[n] = '\0'; }
    }
    if (!__atomic_load_n(&g_rt, __ATOMIC_ACQUIRE) || strlen(state) != 48) {
        page(-1, NULL, c, 404, "This link has expired", "Ask the app for a new one.");
        return -1;
    }
    ocd_mcp_buf b = { 0 };
    ocd_mcp_put(&b, state);
    if (ret) {
        char code[1024];
        if (!query_param(req->path, req->path_len, "code", code, sizeof code)) {
            ocd_mcp_buf_free(&b);
            page(-1, NULL, c, 400, "Not connected", "The provider sent no code. You can close this page.");
            return -1;
        }
        ocd_mcp_put(&b, "\n");
        ocd_mcp_put(&b, code);
    }
    ocd_job *j = !b.failed ? ocd_job_new(OCD_JOB_APP_SVC, c->conn_id) : NULL;
    if (!j) { ocd_mcp_buf_free(&b); ocd_nl_http_reply(c, 500, "text/plain", "", 0); return -1; }
    j->app_on = ret ? OCD_APPSVC_STATE_TAKE : OCD_APPSVC_STATE_PEEK;
    j->app_text = strdup(state);
    free(c->apphook);
    c->apphook = b.p;              /* the state, and on the return the code */
    c->http_pending = 1;
    ocd_dbwriter_submit(dbw, j);
    return 0;
}

/* The provider's answer to the code, asked on a worker. */
typedef struct {
    uint64_t conn_id, install, user;
    char     provider[64], provider_name[96], app_name[96];
    char    *token_url, *form;
} exch;

static void exchange(void *arg) {
    exch *x = arg;
    ocd_apphost *h = __atomic_load_n(&g_host, __ATOMIC_ACQUIRE);
    char err[96] = "";
    char *tokens = h ? ocd_apphost_token_exchange(h, x->token_url, x->form, NULL, err, sizeof err) : NULL;
    qitem *q = calloc(1, sizeof *q);
    if (q) {
        q->kind = Q_LINKED;
        q->conn_id = x->conn_id;
        q->install = x->install;
        q->user = x->user;
        q->what = strdup(x->provider);
        q->json = tokens;
        char t[300];
        if (tokens) snprintf(t, sizeof t, "Your %s account is connected to %s. You can close this page.", x->provider_name, x->app_name);
        else snprintf(t, sizeof t, "%s did not connect your account (%s). You can close this page.", x->provider_name, err);
        q->text = strdup(t);
        q_push(q);
    } else free(tokens);
    memset(x->form, 0, strlen(x->form));
    free(x->form);
    free(x->token_url);
    free(x);
}

/* The codes being exchanged now, by this loop: each counted as work until what
 * the provider said is taken (harness.h). */
static __thread size_t g_exchanges;
static void exchange_over(void) {
    if (!g_exchanges) return;
    g_exchanges--;
    OCD_HARNESS_WORK_END();
}

static void connect_step(int ep, conn **conns, const ocd_dbres *r) {
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c || !c->apphook) return;
    oct_json d;
    if (!r->app_json || oct_json_parse(&d, r->app_json, strlen(r->app_json)) != 0 || d.n < 1) {
        page(ep, conns, c, 500, "Not connected", "Something went wrong. You can close this page.");
        return;
    }
    int ok = oct_json_get(&d, 0, "ok");
    if (ok < 0 || !oct_json_true(&d, ok)) {
        char why[64] = "";
        (void)oct_json_get_str(&d, 0, "error", why, sizeof why);
        oct_json_free(&d);
        page(ep, conns, c, strcmp(why, "expired") ? 503 : 404, strcmp(why, "expired") ? "Not set up" : "This link has expired",
             strcmp(why, "expired") ? "The app's connection to that service is not set up yet: ask an owner or admin." : "Ask the app for a new one.");
        return;
    }
    char authorize[1024] = "", token_url[1024] = "", scopes[512] = "", cid[512] = "", csec[512] = "", pid[64] = "", pname[96] = "",
         aname[96] = "";
    (void)oct_json_get_str(&d, 0, "authorize_url", authorize, sizeof authorize);
    (void)oct_json_get_str(&d, 0, "token_url", token_url, sizeof token_url);
    (void)oct_json_get_str(&d, 0, "scopes", scopes, sizeof scopes);
    (void)oct_json_get_str(&d, 0, "client_id", cid, sizeof cid);
    (void)oct_json_get_str(&d, 0, "client_secret", csec, sizeof csec);
    (void)oct_json_get_str(&d, 0, "provider", pid, sizeof pid);
    (void)oct_json_get_str(&d, 0, "provider_name", pname, sizeof pname);
    (void)oct_json_get_str(&d, 0, "app_name", aname, sizeof aname);
    oct_json_free(&d);
    char base[300], redirect[400];
    base_of(base, sizeof base);
    snprintf(redirect, sizeof redirect, "%s%s", base, OCD_APP_CONNECT_RETURN);
    const char *nl = strchr(c->apphook, '\n');
    if (r->app_on == OCD_APPSVC_STATE_PEEK) {
        ocd_mcp_buf u = { 0 };
        ocd_mcp_put(&u, authorize);
        ocd_mcp_put(&u, strchr(authorize, '?') ? "&" : "?");
        ocd_mcp_put(&u, "response_type=code&client_id=");
        form_put(&u, cid);
        ocd_mcp_put(&u, "&redirect_uri=");
        form_put(&u, redirect);
        ocd_mcp_put(&u, "&state=");
        form_put(&u, c->apphook);
        if (scopes[0]) { ocd_mcp_put(&u, "&scope="); form_put(&u, scopes); }
        char extra[1600], head[OCD_HTTP_HEAD_MAX];
        int ok2 = !u.failed && u.len < 1400;
        if (ok2) snprintf(extra, sizeof extra, "Location: %s\r\nCache-Control: no-store\r\n", u.p);
        size_t hn = ok2 ? ocd_http_head_ex(head, sizeof head, 302, "text/plain", 0, extra) : 0;
        ocd_mcp_buf_free(&u);
        memset(csec, 0, sizeof csec);
        if (!hn) { page(ep, conns, c, 500, "Not connected", "Something went wrong. You can close this page."); return; }
        ocd_nl_out_append(c, (const uint8_t *)head, hn);
        ocd_nl_flush_out(c);
        ocd_nl_conn_close(ep, conns, c->fd);
        return;
    }
    /* The return: the code exchanged off the loop. */
    exch *x = calloc(1, sizeof *x);
    ocd_mcp_buf f = { 0 };
    ocd_mcp_put(&f, "grant_type=authorization_code&code=");
    form_put(&f, nl ? nl + 1 : "");
    ocd_mcp_put(&f, "&redirect_uri=");
    form_put(&f, redirect);
    ocd_mcp_put(&f, "&client_id=");
    form_put(&f, cid);
    ocd_mcp_put(&f, "&client_secret=");
    form_put(&f, csec);
    memset(csec, 0, sizeof csec);
    ocd_apprt *rt = __atomic_load_n(&g_rt, __ATOMIC_ACQUIRE);
    if (!x || f.failed || !rt) { free(x); ocd_mcp_buf_free(&f); page(ep, conns, c, 500, "Not connected", "Something went wrong."); return; }
    x->conn_id = c->conn_id;
    x->install = r->app_install_id;
    x->user = r->user_id;
    snprintf(x->provider, sizeof x->provider, "%s", pid);
    snprintf(x->provider_name, sizeof x->provider_name, "%s", pname[0] ? pname : pid);
    snprintf(x->app_name, sizeof x->app_name, "%s", aname);
    x->token_url = strdup(token_url);
    x->form = f.p;
    g_exchanges++;
    OCD_HARNESS_WORK_BEGIN();
    if (!x->token_url || ocd_apprt_task(rt, exchange, x) != 0) {
        exchange_over();
        free(x->token_url); free(x->form); free(x);
        page(ep, conns, c, 500, "Not connected", "Something went wrong.");
    }
}

static void linked(int ep, conn **conns, ocd_dbwriter *dbw, qitem *q) {
    exchange_over();
    if (q->json) {
        ocd_job *j = ocd_job_new(OCD_JOB_APP_SVC, 0);
        if (j) {
            j->app_on = OCD_APPSVC_LINK_STORE;
            j->app_install_id = q->install;
            j->target_user_id = q->user;
            j->app_text = strdup(q->what);
            j->app_pkg = (uint8_t *)q->json;
            j->app_pkg_len = strlen(q->json);
            q->json = NULL;
            ocd_dbwriter_submit(dbw, j);
        }
    }
    conn *c = ocd_nl_find_by_id(conns, q->conn_id);
    if (c) page(ep, conns, c, q->text && !strstr(q->text, "did not") ? 200 : 502,
                q->text && !strstr(q->text, "did not") ? "Connected" : "Not connected", q->text ? q->text : "");
}

/* ---- results and the queue ---------------------------------------------------- */

void ocd_nl_result_app_svc(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    if (ocd_nl_apprt_is_call(r->conn_id)) {
        ocd_nl_apprt_answer(r->conn_id, r->app_json, r->app_json ? strlen(r->app_json) : 0);
        return;
    }
    switch (r->app_on) {
    case OCD_APPSVC_RT_LIST: rt_list(r); break;
    case OCD_APPSVC_HOOK_FIND: hook_found(ep, conns, r); break;
    case OCD_APPSVC_STATE_PEEK:
    case OCD_APPSVC_STATE_TAKE: connect_step(ep, conns, r); break;
    case OCD_APPSVC_QUARANTINE:
        quarantined_tell(ep, conns, dbw, r->app_json);
        ocd_nl_apprt_refresh(dbw);
        break;
    case OCD_APPSVC_SCHED_DUE: {
        oct_json d;
        if (!r->app_json || oct_json_parse(&d, r->app_json, strlen(r->app_json)) != 0 || d.n < 1) break;
        int k = 1;
        for (int i = 0; d.t[0].type == JSMN_ARRAY && i < d.t[0].size; i++, k = oct_json_skip(&d, k)) {
            uint64_t install = 0;
            char name[128];
            int ii = oct_json_get(&d, k, "install");
            if (ii < 0 || oct_json_u64(&d, ii, &install) != 0 || oct_json_get_str(&d, k, "name", name, sizeof name) != 0) continue;
            ocd_mcp_buf b = { 0 };
            ocd_mcp_put(&b, "{\"name\":");
            ocd_mcp_put_str(&b, name, strlen(name));
            ocd_mcp_put(&b, "}");
            if (!b.failed) (void)submit_run(install, "schedule", b.p, T_SCHED, 0);
            ocd_mcp_buf_free(&b);
        }
        oct_json_free(&d);
        break;
    }
    default: break;
    }
}

static void take_done(int ep, conn **conns, ocd_dbwriter *dbw, qitem *q) {
    ticket_t t;
    if (!tk_take(q->ticket, &t)) return;
    switch (t.what) {
    case T_LOAD: {
        lapp *a = app_of(t.a);
        if (q->rc != OCD_APPRT_OK) fprintf(stderr, "openchimed: app %llu did not load: %s\n", (unsigned long long)t.a, q->json ? q->json : "");
        else if (a) { a->loaded = 1; apply_switches(a); }
        break;
    }
    case T_EVENT: event_done(dbw, t.a, q->rc); break;
    case T_RUN:   if (t.a) run_answered(ep, conns, dbw, t.a, q->rc, q->json); break;
    case T_HOOK:  hook_answered(ep, conns, t.a, q->rc, q->json); break;
    default: break;
    }
    OCD_HARNESS_WORK_END();                  /* its end taken, what it said handed on (harness.h) */
}

void ocd_nl_apprt_drain(int ep, conn **conns, ocd_dbwriter *dbw) {
    uint64_t cnt;
    if (ocd_nl_apprt_fd >= 0) while (read(ocd_nl_apprt_fd, &cnt, sizeof cnt) > 0) { /* drain the counter */ }
    pthread_mutex_lock(&g_qmu);
    qitem *q = g_qhead;
    g_qhead = g_qtail = NULL;
    pthread_mutex_unlock(&g_qmu);
    while (q) {
        qitem *next = q->next;
        switch (q->kind) {
        case Q_CALL: take_call(ep, conns, dbw, q); break;
        case Q_DONE: take_done(ep, conns, dbw, q); break;
        case Q_QUARANTINED: {
            ocd_job *j = ocd_job_new(OCD_JOB_APP_SVC, 0);
            if (j) {
                j->app_on = OCD_APPSVC_QUARANTINE;
                j->app_install_id = q->install;
                j->app_text = strdup(ocd_apprt_why(q->rc));
                ocd_dbwriter_submit(dbw, j);
            }
            break;
        }
        case Q_LINKED: linked(ep, conns, dbw, q); break;
        default: break;
        }
        if (q->w) wake(q->w, NULL, "unavailable");
        q_free(q);
        q = next;
    }
}

void ocd_nl_apprt_tick(int ep, conn **conns, ocd_dbwriter *dbw) {
    (void)ep; (void)conns;
    ocd_apprt *rt = __atomic_load_n(&g_rt, __ATOMIC_ACQUIRE);
    if (!rt) return;
    ocd_apprt_enable(rt, ocd_config_get()->apps.runtime);   /* the workspace's switch, as it is now */
    uint64_t now = ocd_nl_now_ms();
    if (g_last_sched && now - g_last_sched < SCHED_EVERY_MS) return;
    g_last_sched = now;
    ocd_job *j = ocd_job_new(OCD_JOB_APP_SVC, 0);
    if (!j) return;
    j->app_on = OCD_APPSVC_SCHED_DUE;
    ocd_dbwriter_submit(dbw, j);
}

void ocd_nl_apprt_start(int ep, ocd_dbwriter *dbw) {
    if (!__atomic_load_n(&g_rt, __ATOMIC_ACQUIRE)) return;
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) return;
    pthread_mutex_lock(&g_qmu);
    g_efd = fd;
    g_open = 1;
    pthread_mutex_unlock(&g_qmu);
    ocd_nl_apprt_fd = fd;
    struct epoll_event ev;
    memset(&ev, 0, sizeof ev);
    ev.events = EPOLLIN;
    ev.data.fd = fd;
    epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
    g_last_sched = 0;
    ocd_nl_apprt_refresh(dbw);
}

void ocd_nl_apprt_stop(int ep) {
    pthread_mutex_lock(&g_qmu);
    g_open = 0;
    qitem *q = g_qhead;
    g_qhead = g_qtail = NULL;
    g_efd = -1;
    pthread_mutex_unlock(&g_qmu);
    /* Every worker waiting on this loop is let go. */
    for (; q; ) { qitem *n = q->next; if (q->w) wake(q->w, NULL, "unavailable"); q_free(q); q = n; }
    for (pcall *p = g_calls, *n; p; p = n) { n = p->next; wake(p->w, NULL, "unavailable"); free(p); }
    g_calls = NULL;
    if (ocd_nl_apprt_fd >= 0) {
        epoll_ctl(ep, EPOLL_CTL_DEL, ocd_nl_apprt_fd, NULL);
        close(ocd_nl_apprt_fd);
    }
    ocd_nl_apprt_fd = -1;
    ocd_apprt *rt = __atomic_load_n(&g_rt, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < g_napps; i++) {
        if (rt) ocd_apprt_unload(rt, g_apps[i].install);
        free(g_apps[i].scopes);
    }
    free(g_apps);
    g_apps = NULL;
    g_napps = 0;
    for (size_t i = 0; i < g_ntks; i++) OCD_HARNESS_WORK_END();   /* runs whose end will not come */
    while (g_exchanges) exchange_over();
    free(g_tks);
    g_tks = NULL;
    g_ntks = g_captks = 0;
    ocd_ratelimit_free(g_hook_rl);
    g_hook_rl = NULL;
}

#ifdef OC_TEST_SEAMS
size_t ocd_nl_apprt_pending(void) { return g_ntks + g_exchanges; }
void ocd_nl_apprt_quiet(void) { ocd_apprt_quiet_harness(__atomic_load_n(&g_rt, __ATOMIC_ACQUIRE)); }
#endif
