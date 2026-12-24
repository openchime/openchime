/* The in-workspace apps' runtime (libs/openchimed/src/ocd/apprt.h): an app's
 * dispatch run on a worker, nothing ambient within reach, each limit
 * stopping it while the runtime goes on, quarantine after three overruns,
 * and the two switches. */
#include "check.h"
#include "ocd/activity.h"
#include "ocd/apprt.h"
#include "wk/wasmkit.h"
#include "ocd/config.h"
#include "ocd/dbwriter.h"
#include "oct/json.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wasm_mod.h"

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static int      g_calls, g_quarantined, g_quarantine_why, g_done, g_done_rc;
static uint64_t g_quarantine_app, g_done_ticket;
static char     g_last_method[64], g_last_args[200], g_done_answer[200];

/* A run's timer expiry, delivered from inside a host call: none; the run
 * before's, late; or this run's own. */
enum { EXPIRE_NONE, EXPIRE_LATE, EXPIRE_OWN };
static int g_expire, g_run_before;
static char *host_call(void *ctx, uint64_t install, const char *method, const char *args, char *err, size_t cap) {
    (void)ctx; (void)install;
    if (g_expire == EXPIRE_LATE) wk_expire(g_run_before);
    if (g_expire == EXPIRE_OWN) wk_expire(wk_run_now());
    g_run_before = wk_run_now();
    pthread_mutex_lock(&g_mu);
    g_calls++;
    snprintf(g_last_method, sizeof g_last_method, "%s", method);
    snprintf(g_last_args, sizeof g_last_args, "%s", args);
    pthread_mutex_unlock(&g_mu);
    if (!strcmp(method, "refused")) { snprintf(err, cap, "missing_scope"); return NULL; }
    char *a = malloc(64);
    snprintf(a, 64, "{\"ok\":true,\"method\":\"%s\"}", method);
    return a;
}
static void host_quarantined(void *ctx, uint64_t install, int why) {
    (void)ctx;
    pthread_mutex_lock(&g_mu);
    g_quarantined++; g_quarantine_app = install; g_quarantine_why = why;
    pthread_mutex_unlock(&g_mu);
}
static void host_done(void *ctx, uint64_t install, uint64_t ticket, int rc, const char *answer) {
    (void)ctx; (void)install;
    pthread_mutex_lock(&g_mu);
    g_done++; g_done_ticket = ticket; g_done_rc = rc;
    snprintf(g_done_answer, sizeof g_done_answer, "%s", answer ? answer : "");
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

static ocd_apprt *rt_new_for(size_t total, uint32_t deadline_ms, uint32_t budget_ms) {
    ocd_apprt_limits l;
    ocd_apprt_limits_default(&l, 1);
    l.deadline_ms = deadline_ms;
    l.budget_ms = budget_ms;
    l.heap_max = 4u << 20;
    if (total) l.total_heap = total;
    ocd_apprt_host h = { NULL, host_call, host_quarantined, host_done, NULL, NULL };
    return ocd_apprt_new(&l, &h);
}
/* What a run uses is the test's to say (ocd_apprt_cpu_harness): nothing, unless
 * it is of a limit on it. */
static ocd_apprt *rt_new(size_t total) { return rt_new_for(total, 30, 1000); }
static ocd_apprt *rt_new_unhurried(size_t total) { return rt_new_for(total, 60000, 600000); }

static int load(ocd_apprt *rt, uint64_t id, const char *src) {
    char err[200];
    return ocd_apprt_load(rt, id, "t.js", src, strlen(src), err, sizeof err);
}

static int run_is(ocd_apprt *rt, uint64_t id, const char *in, int want_rc, const char *want) {
    char *a = NULL;
    int rc = ocd_apprt_run(rt, id, in, &a);
    int ok = rc == want_rc && (!want || (a && !strcmp(a, want)));
    if (!ok) printf("    run %llu: rc %s answer %s\n", (unsigned long long)id, ocd_apprt_why(rc), a ? a : "(none)");
    free(a);
    return ok;
}

/* A run that uses more CPU than one may (rt_new's deadline), and never ends by itself. */
static int past_deadline(ocd_apprt *rt, uint64_t id, const char *in) {
    ocd_apprt_cpu_harness(31);
    int ok = run_is(rt, id, in, OCD_APPRT_DEADLINE, NULL);
    ocd_apprt_cpu_harness(0);
    return ok;
}

/* A job on a worker: what keeps the daemon busy while it runs (activity.h). */
static uint32_t g_task_app_jobs;
static int      g_task_idle = -1;
static void task_look(void *arg) {
    (void)arg;
    ocd_activity_snap a;
    ocd_activity_snapshot(&a);
    pthread_mutex_lock(&g_mu);
    g_task_app_jobs = a.busy[OCD_BUSY_APP_JOBS];
    g_task_idle = a.idle;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

/* Loaded, run on a worker: what it answers, as a string or a promise of
 * one; refused to load without a dispatch, or with code that does not
 * compile. A job keeps the daemon busy while it is queued or running, and
 * not once the runtime is done with it. */
static void test_runs(void) {
    ocd_activity_start(OCD_DEPLOY_MANAGED);
    ocd_apprt *rt = rt_new(0);
    CHECK(rt != NULL);
    if (!rt) return;
    CHECK(ocd_apprt_task(rt, task_look, NULL) == 0);
    pthread_mutex_lock(&g_mu);
    while (g_task_idle < 0) pthread_cond_wait(&g_cv, &g_mu);
    CHECK(g_task_idle == 0 && g_task_app_jobs >= 1);
    pthread_mutex_unlock(&g_mu);
    CHECK(load(rt, 1, "function dispatch(x) { const e = JSON.parse(x); return JSON.stringify({got: e.text}); }") == 0);
    CHECK(run_is(rt, 1, "{\"text\":\"hi\"}", OCD_APPRT_OK, "{\"got\":\"hi\"}"));
    CHECK(load(rt, 2, "async function dispatch(x) { const v = await Promise.resolve(x + '!'); return v; }") == 0);
    CHECK(run_is(rt, 2, "ok", OCD_APPRT_OK, "ok!"));
    /* A throw is an error, not an overrun; the next run goes on. */
    CHECK(load(rt, 3, "let n = 0; function dispatch(x) { if (n++ == 0) throw new Error('no'); return 'yes'; }") == 0);
    CHECK(run_is(rt, 3, "", OCD_APPRT_ERROR, NULL) && run_is(rt, 3, "", OCD_APPRT_OK, "yes"));
    CHECK(run_is(rt, 3, "", OCD_APPRT_OK, "yes") && !ocd_apprt_quarantined(rt, 3));
    /* Not a string: an error. Nothing loaded: unknown. */
    CHECK(load(rt, 4, "function dispatch() { return 42; }") == 0 && run_is(rt, 4, "", OCD_APPRT_ERROR, NULL));
    CHECK(run_is(rt, 99, "", OCD_APPRT_UNKNOWN, NULL));
    char err[200];
    CHECK(ocd_apprt_load(rt, 5, "t.js", "function (", 10, err, sizeof err) == -1 && strstr(err, "SyntaxError"));
    CHECK(ocd_apprt_load(rt, 5, "t.js", "var x = 1;", 10, err, sizeof err) == -1 && !strcmp(err, "the app defines no dispatch()"));
    CHECK(!ocd_apprt_loaded(rt, 5) && ocd_apprt_loaded(rt, 1));
    /* Loaded again: the new code. Unloaded: gone. */
    CHECK(load(rt, 1, "function dispatch() { return 'v2'; }") == 0 && run_is(rt, 1, "", OCD_APPRT_OK, "v2"));
    ocd_apprt_unload(rt, 1);
    CHECK(run_is(rt, 1, "", OCD_APPRT_UNKNOWN, NULL));
    /* Submitted: the end told with its ticket. */
    uint64_t t = 0;
    CHECK(ocd_apprt_submit(rt, 2, "q", &t) == OCD_APPRT_OK && t);
    pthread_mutex_lock(&g_mu);
    while (!g_done) pthread_cond_wait(&g_cv, &g_mu);   /* host_done, from the worker */
    CHECK(g_done == 1 && g_done_ticket == t && g_done_rc == OCD_APPRT_OK && !strcmp(g_done_answer, "q!"));
    pthread_mutex_unlock(&g_mu);
    ocd_apprt_free(rt);
    ocd_activity_snap a;
    ocd_activity_snapshot(&a);
    CHECK(a.idle && a.busy[OCD_BUSY_APP_JOBS] == 0);
    ocd_activity_start(OCD_DEPLOY_SELF_HOSTED);
}

/* Nothing ambient: no file, environment, socket, process or timer, and no
 * module loader; the one way out is __host, which the daemon answers or
 * refuses. */
static void test_nothing_ambient(void) {
    ocd_apprt *rt = rt_new(0);
    if (!rt) { CHECK(0); return; }
    CHECK(load(rt, 1,
        "function dispatch() {"
        "  const names = ['std','os','require','process','fetch','XMLHttpRequest','WebSocket','setTimeout',"
        "                 'setInterval','importScripts','Deno','Bun','scriptArgs','print','console','globalThis.os'];"
        "  const there = names.filter(n => { try { return typeof (0, eval)(n) !== 'undefined'; } catch (e) { return false; } });"
        "  let imported = 'no';"
        "  try { (0, eval)('import(\"os\")'); imported = 'tried'; } catch (e) { imported = 'no'; }"
        "  return JSON.stringify({there, imported});"
        "}") == 0);
    CHECK(run_is(rt, 1, "", OCD_APPRT_OK, "{\"there\":[],\"imported\":\"tried\"}"));
    /* import() gives a promise the runtime has no loader for: it never
     * resolves to a module. */
    CHECK(load(rt, 2, "async function dispatch() { try { await import('os'); return 'loaded'; } catch (e) { return 'refused'; } }") == 0);
    CHECK(run_is(rt, 2, "", OCD_APPRT_OK, "refused"));
    /* __host: to the daemon, and its refusal thrown. */
    CHECK(load(rt, 3, "function dispatch(m) { try { return __host(m, '{\"a\":1}'); } catch (e) { return 'thrown: ' + e.message; } }") == 0);
    CHECK(run_is(rt, 3, "chat.postMessage", OCD_APPRT_OK, "{\"ok\":true,\"method\":\"chat.postMessage\"}"));
    pthread_mutex_lock(&g_mu);
    CHECK(!strcmp(g_last_method, "chat.postMessage") && !strcmp(g_last_args, "{\"a\":1}"));
    pthread_mutex_unlock(&g_mu);
    CHECK(run_is(rt, 3, "refused", OCD_APPRT_OK, "thrown: missing_scope"));
    CHECK(load(rt, 4, "function dispatch() { try { __host(1); return 'called'; } catch (e) { return e.name; } }") == 0);
    CHECK(run_is(rt, 4, "", OCD_APPRT_OK, "TypeError"));
    ocd_apprt_free(rt);
}

/* Each limit stops the app, and the runtime and its other apps go on; three
 * overruns in the hour quarantine it, said once; switched on, it runs again. */
static void test_limits_and_quarantine(void) {
    ocd_apprt *rt = rt_new(0);
    if (!rt) { CHECK(0); return; }
    g_quarantined = 0;
    CHECK(load(rt, 1, "function dispatch(x) { if (x == 'spin') for (;;) {} return 'fine'; }") == 0);
    CHECK(load(rt, 2, "function dispatch() { return 'other'; }") == 0);
    CHECK(past_deadline(rt, 1, "spin"));
    CHECK(run_is(rt, 1, "", OCD_APPRT_OK, "fine") && run_is(rt, 2, "", OCD_APPRT_OK, "other"));
    /* Its heap. */
    CHECK(load(rt, 3, "function dispatch(x) { if (x == 'grow') { const a = []; for (;;) a.push('x'.repeat(65536) + a.length); } return 'small'; }") == 0);
    CHECK(run_is(rt, 3, "grow", OCD_APPRT_HEAP, NULL));
    CHECK(run_is(rt, 3, "", OCD_APPRT_OK, "small"));
    /* Its stack. */
    CHECK(load(rt, 4, "function deep(n) { return deep(n + 1) + 1; } function dispatch(x) { return x == 'deep' ? String(deep(0)) : 'shallow'; }") == 0);
    CHECK(run_is(rt, 4, "deep", OCD_APPRT_STACK, NULL));
    CHECK(run_is(rt, 4, "", OCD_APPRT_OK, "shallow"));
    /* The third overrun quarantines app 1, and says so once. */
    CHECK(past_deadline(rt, 1, "spin") && !ocd_apprt_quarantined(rt, 1));
    CHECK(past_deadline(rt, 1, "spin") && ocd_apprt_quarantined(rt, 1));
    CHECK(run_is(rt, 1, "", OCD_APPRT_QUARANTINED, NULL));
    uint64_t t = 0;
    CHECK(ocd_apprt_submit(rt, 1, "", &t) == OCD_APPRT_QUARANTINED);
    pthread_mutex_lock(&g_mu);
    CHECK(g_quarantined == 1 && g_quarantine_app == 1 && g_quarantine_why == OCD_APPRT_DEADLINE);
    pthread_mutex_unlock(&g_mu);
    CHECK(run_is(rt, 2, "", OCD_APPRT_OK, "other"));
    ocd_apprt_app_enable(rt, 1, 1);
    CHECK(!ocd_apprt_quarantined(rt, 1) && run_is(rt, 1, "", OCD_APPRT_OK, "fine"));
    /* Quarantined as it starts, from what was stored. */
    ocd_apprt_quarantine(rt, 2);
    CHECK(run_is(rt, 2, "", OCD_APPRT_QUARANTINED, NULL));
    ocd_apprt_free(rt);
}

/* CPU a minute: runs that each stay inside the deadline, together past the
 * budget, are stopped. */
static void test_budget(void) {
    ocd_apprt_limits l;
    ocd_apprt_limits_default(&l, 1);
    l.deadline_ms = 1000;
    l.budget_ms = 100;
    ocd_apprt_host h = { NULL, host_call, host_quarantined, host_done, NULL, NULL };
    ocd_apprt *rt = ocd_apprt_new(&l, &h);
    if (!rt) { CHECK(0); return; }
    /* A run that never ends, past the minute's budget under a longer deadline:
     * the budget is what stops it. The next run of that minute is refused
     * before it starts. */
    CHECK(load(rt, 1, "function dispatch() { for (;;) {} }") == 0);
    char *a = NULL;
    ocd_apprt_cpu_harness(101);
    int rc = ocd_apprt_run(rt, 1, "", &a);
    ocd_apprt_cpu_harness(0);
    free(a);
    if (rc != OCD_APPRT_BUDGET) printf("    budget: %s\n", ocd_apprt_why(rc));
    CHECK(rc == OCD_APPRT_BUDGET);
    a = NULL;
    CHECK(ocd_apprt_run(rt, 1, "", &a) == OCD_APPRT_BUDGET && a == NULL);
    free(a);
    ocd_apprt_free(rt);
}

/* One heap for every app: an app is stopped at it even under its own, and
 * what it held comes back when it goes. */
static void test_shared_heap(void) {
    ocd_apprt *rt = rt_new(6u << 20);
    if (!rt) { CHECK(0); return; }
    CHECK(load(rt, 1, "let keep = []; function dispatch(x) { for (let i = 0; i < 40; i++) keep.push(new Uint8Array(64 * 1024)); return 'held'; }") == 0);
    size_t before = ocd_apprt_heap_used(rt);
    CHECK(run_is(rt, 1, "", OCD_APPRT_OK, "held") && ocd_apprt_heap_used(rt) > before + (2u << 20));
    CHECK(load(rt, 2, "let keep = []; function dispatch(x) { for (;;) keep.push(new Uint8Array(64 * 1024)); }") == 0);
    CHECK(run_is(rt, 2, "", OCD_APPRT_HEAP, NULL));
    size_t mid = ocd_apprt_heap_used(rt);
    CHECK(mid <= (6u << 20));
    ocd_apprt_unload(rt, 1);
    ocd_apprt_unload(rt, 2);
    CHECK(ocd_apprt_heap_used(rt) < before / 2 + 1);
    ocd_apprt_free(rt);
}

/* The switches: the runtime's for every app, and one an app. */
static void test_switches(void) {
    ocd_apprt *rt = rt_new(0);
    if (!rt) { CHECK(0); return; }
    CHECK(load(rt, 1, "function dispatch() { return 'on'; }") == 0 && load(rt, 2, "function dispatch() { return 'on'; }") == 0);
    ocd_apprt_enable(rt, 0);
    CHECK(run_is(rt, 1, "", OCD_APPRT_OFF, NULL) && run_is(rt, 2, "", OCD_APPRT_OFF, NULL));
    ocd_apprt_enable(rt, 1);
    ocd_apprt_app_enable(rt, 1, 0);
    CHECK(run_is(rt, 1, "", OCD_APPRT_OFF, NULL) && run_is(rt, 2, "", OCD_APPRT_OK, "on"));
    /* Loaded again, it stays off. */
    CHECK(load(rt, 1, "function dispatch() { return 'v2'; }") == 0 && run_is(rt, 1, "", OCD_APPRT_OFF, NULL));
    ocd_apprt_app_enable(rt, 1, 1);
    CHECK(run_is(rt, 1, "", OCD_APPRT_OK, "v2"));
    ocd_apprt_free(rt);
}

/* ---- the bindings (apprt.bindings.c) ----------------------------------------- */

/* What the loop was asked, in order, and what it answers. */
static char  g_asked[32][700];
static int   g_nasked;
static char  g_tokens[400];          /* LINK_GET's tokens */
static int   g_stored;               /* LINK_STORE asked */
static char  g_stored_json[400];

static char *loop_stub(void *ctx, uint64_t install, const char *kind, const char *json, char *err, size_t cap) {
    (void)ctx; (void)err; (void)cap;
    pthread_mutex_lock(&g_mu);
    if (g_nasked < 32) snprintf(g_asked[g_nasked++], sizeof g_asked[0], "%llu %s %s", (unsigned long long)install, kind, json);
    pthread_mutex_unlock(&g_mu);
    char *a = malloc(800);
    if (!strcmp(kind, "api")) {
        if (strstr(json, "\"chat.delete\"")) snprintf(a, 800, "{\"ok\":false,\"error\":\"cant_delete_message\"}");
        else snprintf(a, 800, "{\"ok\":true,\"channel\":\"C1\",\"ts\":\"1.000002\"}");
    } else if (!strcmp(kind, "svc") && strstr(json, "\"op\":1,")) snprintf(a, 800, "{\"ok\":true,\"value\":\"{\\\"n\\\":7}\"}");
    else if (!strcmp(kind, "svc") && strstr(json, "\"op\":11,"))
        snprintf(a, 800, "{\"ok\":true,\"tokens\":%s,\"token_url\":\"https://pager.example/token\",\"client_id\":\"cid\","
                         "\"client_secret\":\"cs\"}", g_tokens);
    else if (!strcmp(kind, "svc") && strstr(json, "\"op\":12,")) {
        g_stored++;
        snprintf(g_stored_json, sizeof g_stored_json, "%s", json);
        snprintf(a, 800, "{\"ok\":true}");
    } else snprintf(a, 800, "{\"ok\":true}");
    return a;
}

/* The outbound request as it would be made: recorded, answered. */
static char g_sent[1200];
static int  g_nsent;
static int sender_stub(void *ctx, const char *method, const char *url, const char *ctype, const char *body, size_t len,
                       const char *headers, int timeout_ms, int *status, char **out_ctype, char **out, size_t *out_len) {
    (void)ctx;
    g_nsent++;
    snprintf(g_sent, sizeof g_sent, "%s %s|%s|%.*s|%s|%d", method, url, ctype ? ctype : "", (int)len, body ? body : "",
             headers ? headers : "", timeout_ms);
    *status = 200;
    *out_ctype = strdup("application/json");
    *out = strdup(strstr(url, "/token") ? "{\"access_token\":\"fresh\",\"expires_in\":3600}" : "{\"hello\":\"there\"}");
    *out_len = strlen(*out);
    return 0;
}

static const char MANIFEST[] =
    "{\"schema\":1,\"id\":\"pager\",\"name\":\"Pager\",\"description\":\"d\",\"version\":\"1.0.0\","
    "\"developer\":{\"name\":\"Ops\",\"email\":\"ops@example.org\"},\"type\":\"in-workspace\","
    "\"scopes\":[\"chat:write\"],\"entry\":\"main.js\",\"outbound_hosts\":[\"api.pager.example\",\"inside.pager.example\"],"
    "\"secrets\":[{\"name\":\"PAGER_KEY\",\"description\":\"k\"}],\"inbound_webhook\":true,"
    "\"auth_providers\":[{\"id\":\"pager\",\"name\":\"Pager\",\"authorize_url\":\"https://pager.example/auth\","
    "\"token_url\":\"https://pager.example/token\",\"scopes\":[\"read\"]}]}";

/* One an earlier version took, which would not be brought in now: an address
 * with no host name, an email ending at its dot, a comma after a list's last
 * entry. */
static const char TAKEN_BEFORE[] =
    "{\"schema\":1,\"id\":\"before\",\"name\":\"Before\",\"description\":\"d\",\"version\":\"1.0.0\","
    "\"developer\":{\"name\":\"Ops\",\"url\":\"https://:443/\",\"email\":\"ops@example.\"},\"type\":\"in-workspace\","
    "\"scopes\":[\"chat:write\",],\"entry\":\"main.js\",\"outbound_hosts\":[\"api.pager.example\",]}";

static const char APP[] =
    "app.message(/hello (\\w+)/, async ({ say, context }) => { await say('hi ' + context.matches[1]); });\n"
    "app.event('reaction_added', async ({ event, say }) => { await say('reacted ' + event.reaction); });\n"
    "app.command('/echo', async ({ command, ack }) => { await ack('got ' + command.text); });\n"
    "app.action({ action_id: 'b1' }, async ({ ack, action, client }) => {\n"
    "  await ack();\n"
    "  try { await client.chat.delete({ channel: 'C1', ts: '1' }); } catch (e) { await client.chat.postMessage({ channel: 'C1', text: e.message }); }\n"
    "  await client.chat.update({ channel: 'C1', ts: '1', text: action.value });\n"
    "});\n"
    "app.view('modal1', async ({ ack, view }) => { await ack({ response_action: 'errors', errors: { b: view.state.values.b.a.value } }); });\n"
    "app.options('fruit', async ({ ack, options }) => { await ack({ options: [{ text: { type: 'plain_text', text: options.value + '!' }, value: options.value }] }); });\n"
    "app.options({ action_id: 'veg', block_id: 'b2' }, async ({ ack }) => { await ack({ options: [] }); });\n"
    "app.webhook(async ({ request }) => ({ status: 201, body: { got: JSON.parse(request.body).x } }));\n"
    "app.schedule('daily', async ({ client }) => {\n"
    "  const v = await app.store.get('k');\n"
    "  await app.store.set('k', { n: v.n + 1 });\n"
    "  await client.chat.postMessage({ channel: 'C1', text: 'n=' + v.n });\n"
    "});\n";

/* The listener API: each kind of payload reaches its listener, which acks,
 * says, calls methods as the bot and uses the store, all through the host;
 * the bot's own message reaches nothing, and an API error rejects. */
static void test_listeners(void) {
    ocd_apphost *h = ocd_apphost_new(loop_stub, NULL);
    CHECK(h != NULL && ocd_apprt_prelude() != NULL);
    if (!h) return;
    ocd_apphost_set_sender(h, sender_stub, NULL);
    CHECK(ocd_apphost_set_app(h, 5, MANIFEST) == 0);
    ocd_apprt_limits l;
    ocd_apprt_limits_default(&l, 1);
    ocd_apprt_host hh = { h, ocd_apphost_call, host_quarantined, host_done, ocd_apprt_prelude(), ocd_apprt_prelude_python() };
    ocd_apprt *rt = ocd_apprt_new(&l, &hh);
    CHECK(rt != NULL);
    if (!rt) { ocd_apphost_free(h); return; }
    CHECK(load(rt, 5, APP) == 0);
    g_nasked = 0;
    /* A message that matches: said in its channel, the match in context. */
    CHECK(run_is(rt, 5, "{\"type\":\"event\",\"body\":{\"authorizations\":[{\"user_id\":\"U9\"}],"
                        "\"event\":{\"type\":\"message\",\"user\":\"U2\",\"channel\":\"C4\",\"text\":\"hello world\"}}}",
                 OCD_APPRT_OK, ""));
    CHECK(g_nasked == 1 && strstr(g_asked[0], "5 api {\"method\":\"chat.postMessage\",\"args\":{") &&
          strstr(g_asked[0], "\"channel\":\"C4\"") && strstr(g_asked[0], "\"text\":\"hi world\""));
    /* The bot's own: nothing. */
    CHECK(run_is(rt, 5, "{\"type\":\"event\",\"body\":{\"authorizations\":[{\"user_id\":\"U9\"}],"
                        "\"event\":{\"type\":\"message\",\"user\":\"U9\",\"channel\":\"C4\",\"text\":\"hello me\"}}}",
                 OCD_APPRT_OK, "") && g_nasked == 1);
    /* Another event, by its type. */
    CHECK(run_is(rt, 5, "{\"type\":\"event\",\"body\":{\"event\":{\"type\":\"reaction_added\",\"user\":\"U2\","
                        "\"reaction\":\"tada\",\"item\":{\"channel\":\"C6\"}}}}", OCD_APPRT_OK, ""));
    CHECK(g_nasked == 2 && strstr(g_asked[1], "\"channel\":\"C6\"") && strstr(g_asked[1], "reacted tada"));
    /* A command: its ack is the answer, a string as {text}. */
    CHECK(run_is(rt, 5, "{\"type\":\"slash_commands\",\"body\":{\"command\":\"/echo\",\"text\":\"ping\",\"channel_id\":\"C4\"}}",
                 OCD_APPRT_OK, "{\"text\":\"got ping\"}"));
    CHECK(run_is(rt, 5, "{\"type\":\"slash_commands\",\"body\":{\"command\":\"/other\",\"text\":\"\"}}", OCD_APPRT_OK, ""));
    /* An action: an API error rejects with its code, and the listener goes on. */
    g_nasked = 0;
    CHECK(run_is(rt, 5, "{\"type\":\"interactive\",\"body\":{\"type\":\"block_actions\",\"actions\":[{\"action_id\":\"b1\","
                        "\"block_id\":\"x\",\"value\":\"v1\"}],\"channel\":{\"id\":\"C1\"}}}", OCD_APPRT_OK, ""));
    CHECK(g_nasked == 3 && strstr(g_asked[0], "chat.delete") &&
          strstr(g_asked[1], "chat.postMessage") && strstr(g_asked[1], "An API error occurred: cant_delete_message") &&
          strstr(g_asked[2], "chat.update") && strstr(g_asked[2], "\"text\":\"v1\""));
    /* A view submitted: its ack's response_action. */
    CHECK(run_is(rt, 5, "{\"type\":\"interactive\",\"body\":{\"type\":\"view_submission\",\"view\":{\"callback_id\":\"modal1\","
                        "\"state\":{\"values\":{\"b\":{\"a\":{\"value\":\"too short\"}}}}}}}",
                 OCD_APPRT_OK, "{\"response_action\":\"errors\",\"errors\":{\"b\":\"too short\"}}"));
    /* An external select's options: its ack's body, by action_id, or by block_id too. */
    CHECK(run_is(rt, 5, "{\"type\":\"interactive\",\"body\":{\"type\":\"block_suggestion\",\"action_id\":\"fruit\","
                        "\"block_id\":\"b1\",\"value\":\"ap\"}}",
                 OCD_APPRT_OK, "{\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"ap!\"},\"value\":\"ap\"}]}"));
    CHECK(run_is(rt, 5, "{\"type\":\"interactive\",\"body\":{\"type\":\"block_suggestion\",\"action_id\":\"veg\","
                        "\"block_id\":\"b2\",\"value\":\"c\"}}", OCD_APPRT_OK, "{\"options\":[]}"));
    CHECK(run_is(rt, 5, "{\"type\":\"interactive\",\"body\":{\"type\":\"block_suggestion\",\"action_id\":\"veg\","
                        "\"block_id\":\"other\",\"value\":\"c\"}}", OCD_APPRT_OK, ""));
    /* An inbound webhook: what the listener returns. */
    CHECK(run_is(rt, 5, "{\"type\":\"webhook\",\"body\":{\"method\":\"POST\",\"body\":\"{\\\"x\\\":3}\"}}", OCD_APPRT_OK,
                 "{\"status\":201,\"content_type\":\"application/json\",\"body\":\"{\\\"got\\\":3}\"}"));
    /* A schedule: the store read and written through the service ops. */
    g_nasked = 0;
    CHECK(run_is(rt, 5, "{\"type\":\"schedule\",\"body\":{\"name\":\"daily\"}}", OCD_APPRT_OK, ""));
    CHECK(g_nasked == 3 && strstr(g_asked[0], "5 svc {\"op\":1,") && strstr(g_asked[0], "\"text\":\"k\"") &&
          strstr(g_asked[1], "{\"op\":2,") && strstr(g_asked[1], "\"value\":\"{\\\"n\\\":8}\"") &&
          strstr(g_asked[2], "\"text\":\"n=7\""));
    /* A method the table does not have never reaches the loop. */
    char err[96] = "";
    char *a = ocd_apphost_call(h, 5, "api", "{\"method\":\"admin.users.remove\",\"args\":{}}", err, sizeof err);
    CHECK(a && strstr(a, "unknown_method") && g_nasked == 3);
    free(a);
    a = ocd_apphost_call(h, 5, "exec", "{}", err, sizeof err);
    CHECK(!a && !strcmp(err, "unknown_method"));
    ocd_apprt_free(rt);
    ocd_apphost_free(h);
}

/* Outbound requests: only to a host the manifest names, never to a private
 * address, through the sender with the app's own headers and none of the
 * request's framing; a person's token refreshed when it has run out. */
static void test_fetch_and_tokens(void) {
    char cfgerr[160], mode_was[32];
    const char *was = getenv("OPENCHIME_MODE");
    snprintf(mode_was, sizeof mode_was, "%s", was ? was : "");
    setenv("OPENCHIME_MODE", "development", 1);
    setenv("OPENCHIME_DEV_HARNESS_RESOLVE", "api.pager.example=93.184.216.34,inside.pager.example=10.1.2.3,"
                                            "other.example=93.184.216.35,pager.example=93.184.216.36", 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    ocd_apphost *h = ocd_apphost_new(loop_stub, NULL);
    if (!h) { CHECK(0); return; }
    ocd_apphost_set_sender(h, sender_stub, NULL);
    CHECK(ocd_apphost_set_app(h, 5, MANIFEST) == 0);
    char err[96] = "";
    g_nsent = 0;
    char *a = ocd_apphost_call(h, 5, "fetch", "{\"url\":\"https://other.example/x\",\"method\":\"GET\",\"headers\":{},\"body\":\"\"}", err, sizeof err);
    CHECK(a && strstr(a, "host_not_allowed") && g_nsent == 0);
    free(a);
    a = ocd_apphost_call(h, 5, "fetch", "{\"url\":\"https://inside.pager.example/x\",\"method\":\"GET\",\"headers\":{},\"body\":\"\"}", err, sizeof err);
    CHECK(a && strstr(a, "host_not_public") && g_nsent == 0);
    free(a);
    a = ocd_apphost_call(h, 5, "fetch", "{\"url\":\"http://api.pager.example/x\",\"method\":\"GET\",\"headers\":{},\"body\":\"\"}", err, sizeof err);
    CHECK(a && strstr(a, "only https") && g_nsent == 0);
    free(a);
    a = ocd_apphost_call(h, 5, "fetch", "{\"url\":\"https://api.pager.example/x\",\"method\":\"GET\",\"headers\":{\"Host\":\"evil\"},\"body\":\"\"}",
                         err, sizeof err);
    CHECK(a && strstr(a, "invalid_header") && g_nsent == 0);
    free(a);
    a = ocd_apphost_call(h, 5, "fetch", "{\"url\":\"https://api.pager.example/x\",\"method\":\"GET\",\"headers\":{\"X-A\":\"1\\r\\nX-B: 2\"},\"body\":\"\"}",
                         err, sizeof err);
    CHECK(a && strstr(a, "invalid_header") && g_nsent == 0);
    free(a);
    a = ocd_apphost_call(h, 5, "fetch", "{\"url\":\"https://api.pager.example/v1/page\",\"method\":\"POST\","
                                         "\"headers\":{\"Authorization\":\"Bearer k\",\"Content-Type\":\"application/json\"},\"body\":\"{}\"}",
                         err, sizeof err);
    CHECK(a && g_nsent == 1 && !strcmp(g_sent, "POST https://api.pager.example/v1/page|application/json|{}|Authorization: Bearer k\r\n|10000"));
    CHECK(a && strstr(a, "\"status\":200") && strstr(a, "\"body\":\"{\\\"hello\\\":\\\"there\\\"}\""));
    free(a);
    /* An app unknown to the host has no hosts at all. */
    ocd_apphost_drop_app(h, 5);
    a = ocd_apphost_call(h, 5, "fetch", "{\"url\":\"https://api.pager.example/x\",\"method\":\"GET\",\"headers\":{},\"body\":\"\"}", err, sizeof err);
    CHECK(a && strstr(a, "host_not_allowed") && g_nsent == 1);
    free(a);
    /* A token still good: as stored. One run out: refreshed at the provider, stored again. */
    snprintf(g_tokens, sizeof g_tokens, "{\"access_token\":\"old\",\"refresh_token\":\"r1\",\"expires_at_ms\":0}");
    g_stored = 0;
    a = ocd_apphost_call(h, 5, "oauth.token", "{\"user\":\"U3\",\"provider\":\"pager\"}", err, sizeof err);
    CHECK(a && strstr(a, "\"access_token\":\"old\"") && g_stored == 0 && g_nsent == 1);
    free(a);
    snprintf(g_tokens, sizeof g_tokens, "{\"access_token\":\"old\",\"refresh_token\":\"r1\",\"expires_at_ms\":1000}");
    a = ocd_apphost_call(h, 5, "oauth.token", "{\"user\":\"U3\",\"provider\":\"pager\"}", err, sizeof err);
    CHECK(a && strstr(a, "\"access_token\":\"fresh\"") && strstr(a, "\"expires_in\":"));
    CHECK(g_nsent == 2 && strstr(g_sent, "POST https://pager.example/token|application/x-www-form-urlencoded|"
                                         "grant_type=refresh_token&refresh_token=r1&client_id=cid&client_secret=cs|"));
    CHECK(g_stored == 1 && strstr(g_stored_json, "\"user\":3,") && strstr(g_stored_json, "fresh") && strstr(g_stored_json, "r1"));
    free(a);
    /* A person named any other way is nobody. */
    a = ocd_apphost_call(h, 5, "oauth.token", "{\"user\":\"3\",\"provider\":\"pager\"}", err, sizeof err);
    CHECK(a && strstr(a, "user_not_found"));
    free(a);
    /* An app installed before its manifest would be refused: the hosts it
     * names, and no other. */
    CHECK(ocd_apphost_set_app(h, 6, TAKEN_BEFORE) == 0);
    a = ocd_apphost_call(h, 6, "fetch", "{\"url\":\"https://api.pager.example/x\",\"method\":\"GET\",\"headers\":{},\"body\":\"\"}", err, sizeof err);
    CHECK(a && strstr(a, "\"status\":200") && g_nsent == 3);
    free(a);
    a = ocd_apphost_call(h, 6, "fetch", "{\"url\":\"https://other.example/x\",\"method\":\"GET\",\"headers\":{},\"body\":\"\"}", err, sizeof err);
    CHECK(a && strstr(a, "host_not_allowed") && g_nsent == 3);
    free(a);
    ocd_apphost_free(h);
    unsetenv("OPENCHIME_DEV_HARNESS_RESOLVE");
    if (mode_was[0]) setenv("OPENCHIME_MODE", mode_was, 1); else unsetenv("OPENCHIME_MODE");
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
}

/* ---- WebAssembly apps ------------------------------------------------------------------- */

static uint8_t g_mod[16384];

/* The module `s`, loaded as app `id`'s app.wasm: 0, or -1 with why in `err`. */
static int load_wasm(ocd_apprt *rt, uint64_t id, const wm_spec *s, char *err, size_t cap) {
    size_t n = wm_build(s, g_mod, sizeof g_mod);
    if (!n) { snprintf(err, cap, "the test's module did not fit"); return -1; }
    err[0] = '\0';
    return ocd_apprt_load(rt, id, "app.wasm", (const char *)g_mod, n, err, cap);
}

/* A WebAssembly app runs as a JavaScript one does: its answer, the host's
 * answer or refusal through its two imports, and oc_init run as it loads.
 * Addresses it hands back outside its memory are an error, not a read. */
static void test_wasm_runs(void) {
    ocd_apprt *rt = rt_new(0);
    if (!rt) { CHECK(0); return; }
    char err[300];
    wm_spec echo = { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO) } };
    CHECK(load_wasm(rt, 1, &echo, err, sizeof err) == 0);
    CHECK(run_is(rt, 1, "{\"text\":\"hi\"}", OCD_APPRT_OK, "{\"text\":\"hi\"}") && run_is(rt, 1, "", OCD_APPRT_OK, ""));
    wm_spec ready = { .pages = 1, .global = 1, .data_at = 2048, .data = "ready", .nf = 3,
                      .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_READY), WM_F("oc_init", 2, WM_INIT) } };
    CHECK(load_wasm(rt, 2, &ready, err, sizeof err) == 0 && run_is(rt, 2, "", OCD_APPRT_OK, "ready"));
    wm_spec caller = { .imports = WM_CALL | WM_RESULT, .pages = 1, .nf = 2,
                       .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_CALLER) } };
    CHECK(load_wasm(rt, 3, &caller, err, sizeof err) == 0);
    CHECK(run_is(rt, 3, "chat.postMessage", OCD_APPRT_OK, "{\"ok\":true,\"method\":\"chat.postMessage\"}"));
    pthread_mutex_lock(&g_mu);
    CHECK(!strcmp(g_last_method, "chat.postMessage") && !strcmp(g_last_args, "chat.postMessage"));
    pthread_mutex_unlock(&g_mu);
    CHECK(run_is(rt, 3, "refused", OCD_APPRT_OK, "missing_scope"));
    /* Addresses outside its memory: for the input, and for the answer. */
    wm_spec wild_in = { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC_WILD), WM_F("oc_dispatch", 1, WM_ECHO) } };
    wm_spec wild_out = { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_WILD) } };
    CHECK(load_wasm(rt, 4, &wild_in, err, sizeof err) == 0 && run_is(rt, 4, "x", OCD_APPRT_ERROR, NULL));
    CHECK(load_wasm(rt, 5, &wild_out, err, sizeof err) == 0 && run_is(rt, 5, "x", OCD_APPRT_ERROR, NULL));
    CHECK(run_is(rt, 1, "still", OCD_APPRT_OK, "still"));
    /* Replaced by JavaScript, and back. */
    CHECK(load(rt, 1, "function dispatch() { return 'js'; }") == 0 && run_is(rt, 1, "", OCD_APPRT_OK, "js"));
    CHECK(load_wasm(rt, 1, &echo, err, sizeof err) == 0 && run_is(rt, 1, "wasm", OCD_APPRT_OK, "wasm"));
    /* Submitted: the end told with its ticket. */
    pthread_mutex_lock(&g_mu);
    g_done = 0;
    pthread_mutex_unlock(&g_mu);
    uint64_t t = 0;
    CHECK(ocd_apprt_submit(rt, 1, "queued", &t) == OCD_APPRT_OK && t);
    pthread_mutex_lock(&g_mu);
    while (!g_done) pthread_cond_wait(&g_cv, &g_mu);
    CHECK(g_done_ticket == t && g_done_rc == OCD_APPRT_OK && !strcmp(g_done_answer, "queued"));
    pthread_mutex_unlock(&g_mu);
    ocd_apprt_free(rt);
}

/* What a module may not be: each refused as it loads, saying why, and
 * nothing of it left loaded. */
static void test_wasm_refused(void) {
    ocd_apprt *rt = rt_new(0);
    if (!rt) { CHECK(0); return; }
    char err[300];
    wm_spec wasi = { .imports = WM_WASI, .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO) } };
    CHECK(load_wasm(rt, 1, &wasi, err, sizeof err) == -1 && strstr(err, "wasi_snapshot_preview1.proc_exit"));
    wm_spec own_malloc = { .pages = 1, .nf = 3, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO), WM_F("malloc", 0, WM_ALLOC) } };
    CHECK(load_wasm(rt, 1, &own_malloc, err, sizeof err) == -1 && strstr(err, "exports malloc"));
    wm_spec no_dispatch = { .pages = 1, .nf = 1, .f = { WM_F("oc_alloc", 0, WM_ALLOC) } };
    CHECK(load_wasm(rt, 1, &no_dispatch, err, sizeof err) == -1 && strstr(err, "no oc_dispatch"));
    wm_spec wrong_type = { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 0, WM_ALLOC) } };
    CHECK(load_wasm(rt, 1, &wrong_type, err, sizeof err) == -1 && strstr(err, "no oc_dispatch"));
    wm_spec no_memory = { .no_memory = 1, .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO) } };
    CHECK(load_wasm(rt, 1, &no_memory, err, sizeof err) == -1 && strstr(err, "no memory"));
    /* More memory than an app may have (4 MiB here), from the start. */
    wm_spec big = { .pages = 128, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO) } };
    CHECK(load_wasm(rt, 1, &big, err, sizeof err) == -1 && strstr(err, "more memory"));
    /* An oc_init that never ends: stopped at the deadline, and refused. */
    wm_spec init_spin = { .pages = 1, .nf = 3, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO), WM_F("oc_init", 2, WM_INIT_SPIN) } };
    ocd_apprt_cpu_harness(31);
    CHECK(load_wasm(rt, 1, &init_spin, err, sizeof err) == -1 && strstr(err, "terminated"));
    ocd_apprt_cpu_harness(0);
    /* What the runtime is built without, refused at load, never run: SIMD, reference
     * types, a tail call, memory shared between threads, and 64-bit memory. */
    {
        static const struct { const char *why; wm_spec s; } NO[] = {
            { "unsupported opcode fd", { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_SIMD) } } },
            { "unsupported opcode d0", { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_REFTYPE) } } },
            { "unsupported opcode 12", { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_TAILCALL) } } },
            { "invalid limits flags", { .pages = 1, .max_pages = 2, .mem_flags = 3, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO) } } },
            { "invalid limits flags", { .pages = 1, .mem_flags = 4, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO) } } },
        };
        for (size_t i = 0; i < sizeof NO / sizeof NO[0]; i++) {
            err[0] = '\0';
            CHECK(load_wasm(rt, 1, &NO[i].s, err, sizeof err) == -1 && strstr(err, NO[i].why) && !ocd_apprt_loaded(rt, 1));
        }
    }
    /* Not a module past its first bytes, and a module cut short. */
    static const char junk[] = "\0asm\1\0\0\0this is not a module";
    CHECK(ocd_apprt_load(rt, 1, "app.wasm", junk, sizeof junk - 1, err, sizeof err) == -1 && err[0]);
    wm_spec echo = { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO) } };
    size_t n = wm_build(&echo, g_mod, sizeof g_mod);
    CHECK(n > 20 && ocd_apprt_load(rt, 1, "app.wasm", (const char *)g_mod, n - 7, err, sizeof err) == -1 && err[0]);
    CHECK(!ocd_apprt_loaded(rt, 1));
    /* A module's bytes under another name are JavaScript, and not good JavaScript. */
    CHECK(ocd_apprt_load(rt, 1, "app.js", (const char *)g_mod, n, err, sizeof err) == -1);
    ocd_apprt_free(rt);
}

/* Each limit stops a WebAssembly app as it does a JavaScript one: a loop that
 * calls nothing at its CPU deadline, memory grown past its share, a stack
 * past its own. The app runs again after each; three in the hour quarantine it. */
static void test_wasm_limits(void) {
    ocd_apprt *rt = rt_new(0);
    if (!rt) { CHECK(0); return; }
    g_quarantined = 0;
    char err[300];
    wm_spec spin = { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_SPIN) } };
    wm_spec grow = { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_GROW) } };
    wm_spec deep = { .pages = 1, .nf = 3, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_DEEP), WM_F(NULL, 0, WM_DOWN) } };
    CHECK(load_wasm(rt, 1, &spin, err, sizeof err) == 0);
    CHECK(load_wasm(rt, 2, &grow, err, sizeof err) == 0);
    CHECK(load_wasm(rt, 3, &deep, err, sizeof err) == 0);
    CHECK(past_deadline(rt, 1, "spin"));
    CHECK(run_is(rt, 1, "", OCD_APPRT_OK, ""));
    CHECK(run_is(rt, 2, "grow", OCD_APPRT_HEAP, NULL));
    CHECK(run_is(rt, 2, "", OCD_APPRT_OK, ""));
    CHECK(run_is(rt, 3, "deep", OCD_APPRT_STACK, NULL));
    CHECK(run_is(rt, 3, "", OCD_APPRT_OK, ""));
    CHECK(past_deadline(rt, 1, "spin") && !ocd_apprt_quarantined(rt, 1));
    CHECK(past_deadline(rt, 1, "spin") && ocd_apprt_quarantined(rt, 1));
    pthread_mutex_lock(&g_mu);
    CHECK(g_quarantined == 1 && g_quarantine_app == 1 && g_quarantine_why == OCD_APPRT_DEADLINE);
    pthread_mutex_unlock(&g_mu);
    ocd_apprt_app_enable(rt, 1, 1);
    CHECK(run_is(rt, 1, "", OCD_APPRT_OK, ""));
    ocd_apprt_free(rt);
}

/* CPU a minute: WebAssembly runs that each stay inside the deadline, together
 * past the budget, are stopped. */
static void test_wasm_budget(void) {
    ocd_apprt_limits l;
    ocd_apprt_limits_default(&l, 1);
    l.deadline_ms = 60;
    l.budget_ms = 100;
    ocd_apprt_host h = { NULL, host_call, host_quarantined, host_done, NULL, NULL };
    ocd_apprt *rt = ocd_apprt_new(&l, &h);
    if (!rt) { CHECK(0); return; }
    char err[300];
    wm_spec spin = { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_SPIN) } };
    CHECK(load_wasm(rt, 1, &spin, err, sizeof err) == 0);
    ocd_apprt_cpu_harness(59);
    CHECK(run_is(rt, 1, "", OCD_APPRT_OK, ""));                 /* inside the deadline, 41 ms of the minute left */
    CHECK(run_is(rt, 1, "spin", OCD_APPRT_BUDGET, NULL));       /* stopped at what was left */
    CHECK(run_is(rt, 1, "", OCD_APPRT_BUDGET, NULL));           /* and the next not started */
    ocd_apprt_cpu_harness(0);
    ocd_apprt_free(rt);
}

/* One heap budget for every app, each app's memory counted as its own: an app
 * stopped at the budget under its own cap, and what another held given back. */
static void test_wasm_heaps(void) {
    ocd_apprt *rt = rt_new(5u << 20);
    if (!rt) { CHECK(0); return; }
    char err[300], pages[40];
    wm_spec grow = { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_GROW_BY) } };
    CHECK(load_wasm(rt, 1, &grow, err, sizeof err) == 0 && load_wasm(rt, 2, &grow, err, sizeof err) == 0);
    memset(pages, 'p', sizeof pages - 1);
    pages[32] = '\0';                                              /* 2 MiB */
    size_t base = ocd_apprt_heap_used(rt);
    CHECK(run_is(rt, 1, pages, OCD_APPRT_OK, ""));
    size_t one = ocd_apprt_heap_used(rt);
    CHECK(run_is(rt, 2, pages, OCD_APPRT_OK, ""));
    size_t two = ocd_apprt_heap_used(rt);
    CHECK(one >= base + (2u << 20) && two >= one + (2u << 20));
    /* 1 MiB more for the second: 3 MiB, under its own 4, but past the 5 of both. */
    pages[16] = '\0';
    CHECK(run_is(rt, 2, pages, OCD_APPRT_HEAP, NULL) && ocd_apprt_heap_used(rt) <= (5u << 20));
    /* The first gone, its memory comes back, and the second may have it. */
    ocd_apprt_unload(rt, 1);
    CHECK(ocd_apprt_heap_used(rt) + (2u << 20) <= two);
    CHECK(run_is(rt, 2, pages, OCD_APPRT_OK, ""));
    ocd_apprt_free(rt);
}

/* A CPU timer's expiry belongs to its run: one delivered after its run ended
 * stops nothing, not the run after it; a run's own stops it. */
static void test_wasm_late_expiry(void) {
    ocd_apprt *rt = rt_new(0);
    if (!rt) { CHECK(0); return; }
    char err[300];
    wm_spec caller = { .imports = WM_CALL | WM_RESULT, .pages = 1, .nf = 2,
                       .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_CALLER) } };
    CHECK(load_wasm(rt, 1, &caller, err, sizeof err) == 0 && load_wasm(rt, 2, &caller, err, sizeof err) == 0);
    g_expire = EXPIRE_NONE;
    CHECK(run_is(rt, 1, "users.list", OCD_APPRT_OK, "{\"ok\":true,\"method\":\"users.list\"}"));
    int before = g_run_before;
    g_expire = EXPIRE_LATE;
    CHECK(before > 0 && run_is(rt, 2, "users.list", OCD_APPRT_OK, "{\"ok\":true,\"method\":\"users.list\"}"));
    CHECK(g_run_before != before);
    g_expire = EXPIRE_OWN;
    CHECK(run_is(rt, 2, "users.list", OCD_APPRT_DEADLINE, NULL));
    g_expire = EXPIRE_NONE;
    CHECK(run_is(rt, 2, "users.list", OCD_APPRT_OK, "{\"ok\":true,\"method\":\"users.list\"}"));
    ocd_apprt_free(rt);
}

/* ---- Python apps ------------------------------------------------------------------------ */

static int load_py(ocd_apprt *rt, uint64_t id, const char *src) {
    char err[300];
    int rc = ocd_apprt_load(rt, id, "main.py", src, strlen(src), err, sizeof err);
    if (rc != 0) printf("    load %llu: %s\n", (unsigned long long)id, err);
    return rc;
}

/* A Python app runs as the others do: its answer, the host's answer or
 * refusal, a load refused with its line; replaced by JavaScript and back; each
 * limit stops it, and three overruns in the hour quarantine it. */
static void test_python_runs(void) {
    ocd_apprt *rt = rt_new_unhurried(0);
    if (!rt) { CHECK(0); return; }
    static const char SRC[] =
        "def down(n):\n"
        "    return down(n + 1) + 1\n"
        "def dispatch(s):\n"
        "    if s == 'spin':\n"
        "        while True:\n"
        "            pass\n"
        "    if s == 'grow':\n"
        "        a = []\n"
        "        while True:\n"
        "            a.append(bytearray(65536))\n"
        "    if s == 'deep':\n"
        "        down(0)\n"
        "    if s == 'raise':\n"
        "        raise ValueError('no')\n"
        "    if s:\n"
        "        try:\n"
        "            return __host(s, '{}')\n"
        "        except TypeError as e:\n"
        "            return str(e)\n"
        "    return 'py'\n";
    CHECK(load_py(rt, 1, SRC) == 0 && load_py(rt, 2, SRC) == 0 && load_py(rt, 3, SRC) == 0);
    CHECK(run_is(rt, 1, "", OCD_APPRT_OK, "py") && run_is(rt, 1, "raise", OCD_APPRT_ERROR, NULL));
    CHECK(run_is(rt, 1, "chat.postMessage", OCD_APPRT_OK, "{\"ok\":true,\"method\":\"chat.postMessage\"}"));
    CHECK(run_is(rt, 1, "refused", OCD_APPRT_OK, "missing_scope"));
    char err[300];
    static const char BAD[] = "x = 1\ndef dispatch(s)\n    return s\n";
    CHECK(ocd_apprt_load(rt, 1, "main.py", BAD, sizeof BAD - 1, err, sizeof err) == -1 && strstr(err, "(main.py, line 2)"));
    CHECK(run_is(rt, 1, "", OCD_APPRT_OK, "py"));                  /* the one it had goes on */
    CHECK(load(rt, 1, "function dispatch() { return 'js'; }") == 0 && run_is(rt, 1, "", OCD_APPRT_OK, "js"));
    CHECK(load_py(rt, 1, SRC) == 0 && run_is(rt, 1, "", OCD_APPRT_OK, "py"));
    CHECK(run_is(rt, 2, "grow", OCD_APPRT_HEAP, NULL) && run_is(rt, 2, "", OCD_APPRT_OK, "py"));
    CHECK(run_is(rt, 3, "deep", OCD_APPRT_STACK, NULL) && run_is(rt, 3, "", OCD_APPRT_OK, "py"));
    ocd_apprt_free(rt);
    rt = rt_new(0);
    CHECK(rt && load_py(rt, 1, SRC) == 0);
    if (!rt) return;
    pthread_mutex_lock(&g_mu);
    g_quarantined = 0;
    pthread_mutex_unlock(&g_mu);
    CHECK(past_deadline(rt, 1, "spin") && run_is(rt, 1, "", OCD_APPRT_OK, "py"));
    CHECK(past_deadline(rt, 1, "spin") && !ocd_apprt_quarantined(rt, 1));
    CHECK(past_deadline(rt, 1, "spin") && ocd_apprt_quarantined(rt, 1));
    pthread_mutex_lock(&g_mu);
    CHECK(g_quarantined == 1 && g_quarantine_app == 1 && g_quarantine_why == OCD_APPRT_DEADLINE);
    pthread_mutex_unlock(&g_mu);
    CHECK(run_is(rt, 1, "", OCD_APPRT_QUARANTINED, NULL));
    ocd_apprt_app_enable(rt, 1, 0);
    CHECK(run_is(rt, 1, "", OCD_APPRT_OFF, NULL));
    ocd_apprt_app_enable(rt, 1, 1);
    CHECK(run_is(rt, 1, "", OCD_APPRT_OK, "py"));
    ocd_apprt_free(rt);
}

/* The host's `meet`: answered once both apps are in it, so both are mid-run. */
static int g_met;
static char *meet_call(void *ctx, uint64_t install, const char *method, const char *args, char *err, size_t cap) {
    (void)ctx; (void)install; (void)method; (void)args; (void)err; (void)cap;
    pthread_mutex_lock(&g_mu);
    int round = g_met++ / 2;
    pthread_cond_broadcast(&g_cv);
    while (g_met / 2 <= round) pthread_cond_wait(&g_cv, &g_mu);
    pthread_mutex_unlock(&g_mu);
    return strdup("met");
}

/* Two Python apps running at the same time, on the runtime's two threads:
 * neither sees a name, a module or an object of the other's. */
static void test_python_two_at_once(void) {
    ocd_apprt_limits l;
    ocd_apprt_limits_default(&l, 1);
    l.deadline_ms = l.budget_ms = 60000;               /* not a test of the limits */
    ocd_apprt_host h = { NULL, meet_call, host_quarantined, host_done, NULL, NULL };
    ocd_apprt *rt = ocd_apprt_new(&l, &h);
    if (!rt) { CHECK(0); return; }
    static const char SRC[] =
        "import json, __main__\n"
        "who = '%s'\n"
        "json.mark = who\n"
        "kept = {}\n"
        "def dispatch(s):\n"
        "    for turn in range(20):\n"
        "        __host('meet', '')\n"
        "        for i in range(50):\n"
        "            kept[i] = [who * 20 for n in range(20)]\n"
        "        if not all(v == [who * 20] * 20 for v in kept.values()) or __main__.who != who or json.mark != who:\n"
        "            raise ValueError('mixed')\n"
        "    return who\n";
    char one[1000], two[1000];
    snprintf(one, sizeof one, SRC, "one");
    snprintf(two, sizeof two, SRC, "two");
    CHECK(load_py(rt, 1, one) == 0 && load_py(rt, 2, two) == 0);
    pthread_mutex_lock(&g_mu);
    g_met = g_done = 0;
    pthread_mutex_unlock(&g_mu);
    uint64_t t = 0;
    CHECK(ocd_apprt_submit(rt, 1, "", &t) == OCD_APPRT_OK);
    CHECK(run_is(rt, 2, "", OCD_APPRT_OK, "two"));
    pthread_mutex_lock(&g_mu);
    while (!g_done) pthread_cond_wait(&g_cv, &g_mu);
    CHECK(g_done_ticket == t && g_done_rc == OCD_APPRT_OK && !strcmp(g_done_answer, "one") && g_met == 40);
    pthread_mutex_unlock(&g_mu);
    ocd_apprt_free(rt);
}

/* CPU a minute stops a Python app under a longer deadline, and the next run of
 * that minute is refused before it starts. */
static void test_python_budget(void) {
    ocd_apprt_limits l;
    ocd_apprt_limits_default(&l, 1);
    l.deadline_ms = 60000;
    l.budget_ms = 100;
    ocd_apprt_host h = { NULL, host_call, host_quarantined, host_done, NULL, NULL };
    ocd_apprt *rt = ocd_apprt_new(&l, &h);
    if (!rt) { CHECK(0); return; }
    CHECK(load_py(rt, 1, "def dispatch(s):\n    while True:\n        pass\n") == 0);
    ocd_apprt_cpu_harness(100);
    CHECK(run_is(rt, 1, "", OCD_APPRT_BUDGET, NULL) && run_is(rt, 1, "", OCD_APPRT_BUDGET, NULL));
    ocd_apprt_cpu_harness(0);
    ocd_apprt_free(rt);
}

/* One heap for every app of the three kinds: a Python app is stopped at it
 * under its own cap while the others hold theirs, and all of it comes back. */
static void test_python_shared_heap(void) {
    ocd_apprt *rt = rt_new_unhurried(6u << 20);
    if (!rt) { CHECK(0); return; }
    char err[300];
    wm_spec grow = { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_GROW_BY) } };
    CHECK(load_wasm(rt, 1, &grow, err, sizeof err) == 0 && run_is(rt, 1, "pppppppppppppppppppppppppppppppp", OCD_APPRT_OK, ""));   /* 2 MiB */
    CHECK(load(rt, 2, "let keep = []; function dispatch() { for (let i = 0; i < 24; i++) keep.push(new Uint8Array(64 * 1024)); return 'held'; }") == 0);
    CHECK(run_is(rt, 2, "", OCD_APPRT_OK, "held"));
    size_t others = ocd_apprt_heap_used(rt);
    CHECK(others > (7u << 19));
    CHECK(load_py(rt, 3, "keep = []\ndef dispatch(s):\n    while s:\n        keep.append(bytearray(65536))\n    del keep[:]\n    return 'ok'\n") == 0);
    CHECK(run_is(rt, 3, "go", OCD_APPRT_HEAP, NULL) && ocd_apprt_heap_used(rt) <= (6u << 20));
    CHECK(run_is(rt, 3, "", OCD_APPRT_OK, "ok"));
    ocd_apprt_unload(rt, 3);
    CHECK(ocd_apprt_heap_used(rt) == others);
    ocd_apprt_unload(rt, 2);
    ocd_apprt_unload(rt, 1);
    CHECK(ocd_apprt_heap_used(rt) == 0);
    ocd_apprt_free(rt);
}

/* Whether token `i` of `a` and `j` of `b` are the same JSON value, an object's keys in any order. */
static int same_value(const oct_json *a, int i, const oct_json *b, int j) {
    if (a->t[i].type != b->t[j].type || a->t[i].size != b->t[j].size) return 0;
    if (a->t[i].type == JSMN_PRIMITIVE) {
        size_t n = (size_t)(a->t[i].end - a->t[i].start);
        return n == (size_t)(b->t[j].end - b->t[j].start) && !memcmp(a->js + a->t[i].start, b->js + b->t[j].start, n);
    }
    if (a->t[i].type == JSMN_STRING) {
        char x[1200], y[1200];
        return oct_json_str(a, i, x, sizeof x) == 0 && oct_json_str(b, j, y, sizeof y) == 0 && !strcmp(x, y);
    }
    int n = a->t[i].size, p = i + 1, q = j + 1;
    for (int k = 0; k < n; k++) {
        if (a->t[i].type == JSMN_OBJECT) {
            char key[200];
            int at;
            if (oct_json_str(a, p, key, sizeof key) != 0 || (at = oct_json_get(b, j, key)) < 0 || !same_value(a, p + 1, b, at)) return 0;
            p = oct_json_skip(a, p + 1);
        } else {
            if (!same_value(a, p, b, q)) return 0;
            p = oct_json_skip(a, p);
            q = oct_json_skip(b, q);
        }
    }
    return 1;
}

static int same_json(const char *x, const char *y) {
    if (!strcmp(x, y)) return 1;
    oct_json a, b;
    if (oct_json_parse(&a, x, strlen(x)) != 0) return 0;
    if (oct_json_parse(&b, y, strlen(y)) != 0) { oct_json_free(&a); return 0; }
    int same = same_value(&a, 0, &b, 0);
    oct_json_free(&a);
    oct_json_free(&b);
    return same;
}

/* What each app asked its host for, in order: "<method> <json>". */
typedef struct { int n; char call[64][1100]; } asked;
static asked g_heard[3];

/* The host both apps have: a call kept, and answered as the daemon answers. */
static char *twin_call(void *ctx, uint64_t install, const char *method, const char *args, char *err, size_t cap) {
    (void)ctx;
    asked *h = &g_heard[install];
    pthread_mutex_lock(&g_mu);
    if (h->n < 64) snprintf(h->call[h->n++], sizeof h->call[0], "%s %s", method, args);
    pthread_mutex_unlock(&g_mu);
    if (!strcmp(method, "files.put") && strstr(args, "\"huge\"")) { snprintf(err, cap, "too_large"); return NULL; }
    const char *a = "{\"ok\":true}";
    if (!strcmp(method, "api")) a = strstr(args, "chat.delete") ? "{\"ok\":false,\"error\":\"cant_delete_message\"}" : "{\"ok\":true,\"channel\":\"C1\",\"ts\":\"1.000002\"}";
    else if (!strcmp(method, "kv.get")) a = strstr(args, "none") ? "{\"ok\":true,\"value\":null}" : "{\"ok\":true,\"value\":\"{\\\"n\\\":7}\"}";
    else if (!strcmp(method, "kv.list")) a = "{\"ok\":true,\"keys\":[\"a1\",\"a2\"]}";
    else if (!strcmp(method, "files.get")) a = strstr(args, "true") ? "{\"ok\":true,\"base64\":\"AAEC/w==\"}" : "{\"ok\":true,\"text\":\"caf\\u00e9 \\ud83d\\ude00\"}";
    else if (!strcmp(method, "files.list")) a = "{\"ok\":true,\"files\":[{\"name\":\"f\",\"size\":3}]}";
    else if (!strcmp(method, "secrets.get")) a = strstr(args, "NONE") ? "{\"ok\":false,\"error\":\"not_found\"}" : "{\"ok\":true,\"value\":\"s3\"}";
    else if (!strcmp(method, "oauth.url")) a = "{\"ok\":true,\"url\":\"https://o.example/go\"}";
    else if (!strcmp(method, "oauth.token")) a = "{\"ok\":true,\"access_token\":\"tok\",\"expires_in\":60}";
    else if (!strcmp(method, "fetch")) a = "{\"ok\":true,\"status\":404,\"content_type\":\"application/json\",\"body\":\"{\\\"why\\\":\\\"gone\\\"}\"}";
    return strdup(a);
}

/* One app twice: every kind of listener and every service. */
static const char TWIN_JS[] =
    "app.message(/deploy (\\w+) (\\d+)/, async ({ say, context }) => { await say(context.matches[1] + ':' + context.matches[2]); });\n"
    "app.message('hello', async ({ message, say, context }) => { await say({ text: 'hi ' + message.user + ' ' + context.botUserId + ' ' + context.teamId, thread_ts: message.ts }); });\n"
    "app.message(async ({ event, client }) => { if (event.text === 'all') await client.reactions.add({ channel: event.channel, name: 'eyes', timestamp: event.ts }); });\n"
    "app.event(/^reaction_/, async ({ event, say }) => { await say(event.type); });\n"
    "app.event('app_home_opened', async ({ client, event }) => { await client.views.publish({ user_id: event.user, view: { type: 'home', blocks: [] } }); });\n"
    "app.command('/echo', async ({ next }) => { await next(); }, async ({ command, ack, respond }) => { await ack('got ' + command.text); await ack('late'); await respond({ text: 'more', replace_original: false }); });\n"
    "app.command('/stop', async ({ ack }) => { await ack('kept'); }, async ({ say }) => { await say('never'); });\n"
    "app.command('/svc', async ({ ack, command }) => {\n"
    "  const out = [];\n"
    "  out.push((await app.store.get('k')).n, (await app.store.get('none')) === undefined, await app.store.list('a'));\n"
    "  await app.store.set('k', { l: [1, 2.5, null, true, 'x'] });\n"
    "  await app.store.delete('k');\n"
    "  await app.files.put('f', 'text');\n"
    "  await app.files.put('b', new Uint8Array([0, 1, 2, 255]));\n"
    "  out.push(await app.files.get('f'), Array.from(await app.files.get('b', { binary: true })), await app.files.list());\n"
    "  await app.files.delete('f');\n"
    "  out.push(await app.secrets.get('KEY'));\n"
    "  try { await app.secrets.get('NONE'); } catch (e) { out.push(e.message, e.data.error); }\n"
    "  out.push(await app.oauth.connectUrl({ user: 'U1', provider: 'p' }), (await app.oauth.token({ user: 'U1', provider: 'p' })).accessToken);\n"
    "  const r = await app.fetch('https://api.example/x', { method: 'POST', headers: { 'X-A': '1' }, body: '{}' });\n"
    "  out.push(r.status, r.ok, r.headers['content-type'], (await r.json()).why);\n"
    "  await ack({ text: JSON.stringify(out), response_type: 'in_channel' });\n"
    "});\n"
    "app.command('/fail', async () => { throw new Error('no'); });\n"
    "app.command('/refused', async () => { await app.files.put('huge', 'x'); });\n"
    "app.action({ action_id: 'b1', block_id: 'x' }, async ({ ack, action, client, say, respond }) => {\n"
    "  await ack();\n"
    "  try { await client.chat.delete({ channel: 'C1', ts: '1' }); } catch (e) { await say(e.message + ' ' + e.data.error); }\n"
    "  const r = await client.apiCall('chat.update', { channel: 'C1', ts: '1', text: action.value });\n"
    "  await respond(r.ts);\n"
    "});\n"
    "app.action(/^b/, async ({ say, action }) => { await say(action.action_id); });\n"
    "app.view('modal1', async ({ ack, view }) => { await ack({ response_action: 'errors', errors: { b: view.state.values.b.a.value } }); });\n"
    "app.view({ callback_id: 'modal1', type: 'view_closed' }, async ({ client, body }) => { await client.chat.postMessage({ channel: 'C1', text: 'closed by ' + body.user.id }); });\n"
    "app.options('fruit', async ({ ack, options }) => { await ack({ options: [{ text: { type: 'plain_text', text: options.value + '!' }, value: options.value }] }); });\n"
    "app.options({ action_id: 'veg', block_id: 'b2' }, async ({ ack }) => { await ack({ options: [] }); });\n"
    "app.shortcut('sc', async ({ ack, shortcut, client }) => { await ack(); await client.views.open({ trigger_id: shortcut.trigger_id, view: { type: 'modal' } }); });\n"
    "app.shortcut({ callback_id: 'msg', type: 'message_action' }, async ({ ack, say }) => { await ack(); await say('on it'); });\n"
    "app.schedule('daily', async ({ schedule, client }) => { await client.chat.postMessage({ channel: 'C1', text: schedule.name }); });\n"
    "app.webhook(async ({ request }) => { if (request.method === 'GET') return undefined; if (request.body === 't') return 'text'; return { status: 201, body: { got: JSON.parse(request.body).x } }; });\n";

static const char TWIN_PY[] =
    "import re, json\n"
    "@app.message(re.compile('deploy (\\w+) (\\d+)'))\n"
    "def deploy(say, context):\n"
    "    say(context['matches'][0] + ':' + context['matches'][1])\n"
    "@app.message('hello')\n"
    "async def hello(message, say, context):\n"
    "    await say(text='hi ' + message['user'] + ' ' + context['bot_user_id'] + ' ' + context['team_id'], thread_ts=message['ts'])\n"
    "@app.message\n"
    "def every(event, client):\n"
    "    if event['text'] == 'all':\n"
    "        client.reactions_add(channel=event['channel'], name='eyes', timestamp=event['ts'])\n"
    "@app.event(re.compile('^reaction_'))\n"
    "def reacted(event, say):\n"
    "    say(event['type'])\n"
    "@app.event('app_home_opened')\n"
    "def home(client, event):\n"
    "    client.views_publish(user_id=event['user'], view={'type': 'home', 'blocks': []}, external_id=None)\n"
    "async def through(next):\n"
    "    await next()\n"
    "@app.command('/echo', middleware=[through])\n"
    "def echo(command, ack, respond):\n"
    "    ack('got ' + command['text'])\n"
    "    ack('late')\n"
    "    respond(text='more', replace_original=False)\n"
    "def halt(ack):\n"
    "    ack('kept')\n"
    "app.command('/stop', middleware=[halt])(lambda say: say('never'))\n"
    "@app.command('/svc')\n"
    "async def services(ack, command):\n"
    "    out = [(await app.store.get('k'))['n'], (await app.store.get('none')) is None, await app.store.list('a')]\n"
    "    await app.store.set('k', {'l': [1, 2.5, None, True, 'x']})\n"
    "    await app.store.delete('k')\n"
    "    await app.files.put('f', 'text')\n"
    "    await app.files.put('b', bytes([0, 1, 2, 255]))\n"
    "    out += [await app.files.get('f'), list(await app.files.get('b', binary=True)), await app.files.list()]\n"
    "    await app.files.delete('f')\n"
    "    out.append(await app.secrets.get('KEY'))\n"
    "    try:\n"
    "        await app.secrets.get('NONE')\n"
    "    except ApiError as e:\n"
    "        out += [str(e), e.response['error']]\n"
    "    out += [await app.oauth.connect_url(user='U1', provider='p'), (await app.oauth.token(user='U1', provider='p'))['access_token']]\n"
    "    r = await app.fetch('https://api.example/x', method='POST', headers={'X-A': '1'}, body='{}')\n"
    "    out += [r.status, r.ok, r.headers['content-type'], r.json()['why']]\n"
    "    await ack(text=json.dumps(out, separators=(',', ':')), response_type='in_channel')\n"
    "@app.command('/fail')\n"
    "def fail():\n"
    "    raise ValueError('no')\n"
    "@app.command('/refused')\n"
    "def refused():\n"
    "    app.files.put('huge', 'x')\n"
    "@app.action({'action_id': 'b1', 'block_id': 'x'})\n"
    "def pressed(ack, action, client, say, respond):\n"
    "    ack()\n"
    "    try:\n"
    "        client.chat_delete(channel='C1', ts='1')\n"
    "    except ApiError as e:\n"
    "        say(str(e) + ' ' + e.response['error'])\n"
    "    r = client.api_call('chat.update', json={'channel': 'C1', 'ts': '1', 'text': action['value']})\n"
    "    respond(r['ts'])\n"
    "@app.action(re.compile('^b'))\n"
    "def any_b(say, action):\n"
    "    say(action['action_id'])\n"
    "@app.view('modal1')\n"
    "def modal(ack, view):\n"
    "    ack(response_action='errors', errors={'b': view['state']['values']['b']['a']['value']})\n"
    "@app.view({'callback_id': 'modal1', 'type': 'view_closed'})\n"
    "def closed(client, body):\n"
    "    client.chat_postMessage(channel='C1', text='closed by ' + body['user']['id'])\n"
    "@app.options('fruit')\n"
    "def fruit(ack, payload):\n"
    "    ack(options=[{'text': {'type': 'plain_text', 'text': payload['value'] + '!'}, 'value': payload['value']}])\n"
    "@app.options({'action_id': 'veg', 'block_id': 'b2'})\n"
    "def veg(ack):\n"
    "    ack({'options': []})\n"
    "@app.shortcut('sc')\n"
    "def shortcut(ack, shortcut, client):\n"
    "    ack()\n"
    "    client.views_open(trigger_id=shortcut['trigger_id'], view={'type': 'modal'})\n"
    "@app.shortcut({'callback_id': 'msg', 'type': 'message_action'})\n"
    "def message_shortcut(ack, say):\n"
    "    ack()\n"
    "    say('on it')\n"
    "@app.schedule('daily')\n"
    "def daily(schedule, client):\n"
    "    client.chat_postMessage(channel='C1', text=schedule['name'])\n"
    "@app.webhook\n"
    "def hook(request):\n"
    "    if request['method'] == 'GET':\n"
    "        return None\n"
    "    if request['body'] == 't':\n"
    "        return 'text'\n"
    "    return {'status': 201, 'body': {'got': json.loads(request['body'])['x']}}\n";

#define EV(e) "{\"type\":\"event\",\"body\":{\"team_id\":\"T1\",\"authorizations\":[{\"user_id\":\"U9\"}],\"event\":" e "}}"
#define CMD(c, t) "{\"type\":\"slash_commands\",\"body\":{\"command\":\"" c "\",\"text\":\"" t "\",\"channel_id\":\"C4\",\"response_url\":\"https://r.example/1\"}}"
#define ACT(b) "{\"type\":\"interactive\",\"body\":" b "}"
/* What reaches the listeners, how many calls each makes, and how its run ends. */
static const struct { const char *in; int calls, rc; const char *want; } TWIN_IN[] = {
    { EV("{\"type\":\"message\",\"user\":\"U2\",\"channel\":\"C4\",\"ts\":\"1.2\",\"text\":\"please deploy web 42\"}"), 1, OCD_APPRT_OK, "" },
    { EV("{\"type\":\"message\",\"user\":\"U2\",\"channel\":\"C4\",\"ts\":\"1.2\",\"text\":\"oh hello you\"}"), 1, OCD_APPRT_OK, "" },
    { EV("{\"type\":\"message\",\"user\":\"U2\",\"channel\":\"C4\",\"ts\":\"1.2\",\"text\":\"all\"}"), 1, OCD_APPRT_OK, "" },
    { EV("{\"type\":\"message\",\"user\":\"U9\",\"channel\":\"C4\",\"ts\":\"1.2\",\"text\":\"hello me\"}"), 0, OCD_APPRT_OK, "" },
    { EV("{\"type\":\"reaction_added\",\"user\":\"U2\",\"item\":{\"channel\":\"C6\"}}"), 1, OCD_APPRT_OK, "" },
    { EV("{\"type\":\"reaction_added\",\"user\":\"U2\"}"), 0, OCD_APPRT_ERROR, NULL },       /* nowhere to say it */
    { EV("{\"type\":\"app_home_opened\",\"user\":\"U2\"}"), 1, OCD_APPRT_OK, "" },
    { CMD("/echo", "caf\\u00e9 \\ud83d\\ude00"), 1, OCD_APPRT_OK, "{\"text\":\"got caf\xc3\xa9 \xf0\x9f\x98\x80\"}" },
    { CMD("/stop", ""), 0, OCD_APPRT_OK, "{\"text\":\"kept\"}" },
    { CMD("/svc", ""), 16, OCD_APPRT_OK, NULL },
    { CMD("/fail", ""), 0, OCD_APPRT_ERROR, NULL },
    { CMD("/refused", ""), 1, OCD_APPRT_ERROR, NULL },
    { CMD("/other", ""), 0, OCD_APPRT_OK, "" },
    { ACT("{\"type\":\"block_actions\",\"channel\":{\"id\":\"C1\"},\"container\":{\"thread_ts\":\"9.1\"},\"response_url\":\"https://r.example/2\","
          "\"actions\":[{\"action_id\":\"b1\",\"block_id\":\"x\",\"type\":\"button\",\"value\":\"v1\"},{\"action_id\":\"b2\",\"block_id\":\"y\"}]}"), 6, OCD_APPRT_OK, "" },
    { ACT("{\"type\":\"view_submission\",\"view\":{\"callback_id\":\"modal1\",\"state\":{\"values\":{\"b\":{\"a\":{\"value\":\"too short\"}}}}}}"), 0, OCD_APPRT_OK,
      "{\"response_action\":\"errors\",\"errors\":{\"b\":\"too short\"}}" },
    { ACT("{\"type\":\"view_closed\",\"user\":{\"id\":\"U2\"},\"view\":{\"callback_id\":\"modal1\"}}"), 1, OCD_APPRT_OK, "" },
    { ACT("{\"type\":\"block_suggestion\",\"action_id\":\"fruit\",\"block_id\":\"b1\",\"value\":\"ap\"}"), 0, OCD_APPRT_OK,
      "{\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"ap!\"},\"value\":\"ap\"}]}" },
    { ACT("{\"type\":\"block_suggestion\",\"action_id\":\"veg\",\"block_id\":\"b2\",\"value\":\"c\"}"), 0, OCD_APPRT_OK, "{\"options\":[]}" },
    { ACT("{\"type\":\"block_suggestion\",\"action_id\":\"veg\",\"block_id\":\"no\",\"value\":\"c\"}"), 0, OCD_APPRT_OK, "" },
    { ACT("{\"type\":\"shortcut\",\"callback_id\":\"sc\",\"trigger_id\":\"t1\"}"), 1, OCD_APPRT_OK, "" },
    { ACT("{\"type\":\"message_action\",\"callback_id\":\"msg\",\"channel\":{\"id\":\"C1\"}}"), 1, OCD_APPRT_OK, "" },
    { ACT("{\"type\":\"shortcut\",\"callback_id\":\"msg\"}"), 0, OCD_APPRT_OK, "" },
    { "{\"type\":\"schedule\",\"body\":{\"name\":\"daily\"}}", 1, OCD_APPRT_OK, "" },
    { "{\"type\":\"schedule\",\"body\":{\"name\":\"weekly\"}}", 0, OCD_APPRT_OK, "" },
    { "{\"type\":\"webhook\",\"body\":{\"method\":\"POST\",\"body\":\"{\\\"x\\\":3}\"}}", 0, OCD_APPRT_OK,
      "{\"status\":201,\"content_type\":\"application/json\",\"body\":\"{\\\"got\\\":3}\"}" },
    { "{\"type\":\"webhook\",\"body\":{\"method\":\"POST\",\"body\":\"t\"}}", 0, OCD_APPRT_OK, "{\"status\":200,\"content_type\":\"text/plain\",\"body\":\"text\"}" },
    { "{\"type\":\"webhook\",\"body\":{\"method\":\"GET\",\"body\":\"\"}}", 0, OCD_APPRT_OK, "{\"status\":404,\"content_type\":\"text/plain\",\"body\":\"\"}" },
};

/* Every listener and service, in Python as in JavaScript: given the same
 * input, both make the same calls of their host, and answer the same. */
static void test_python_as_javascript(void) {
    ocd_apprt_limits l;
    ocd_apprt_limits_default(&l, 1);
    l.deadline_ms = l.budget_ms = 60000;               /* not a test of the limits */
    ocd_apprt_host h = { NULL, twin_call, host_quarantined, host_done, ocd_apprt_prelude(), ocd_apprt_prelude_python() };
    CHECK(h.prelude && h.prelude_python);
    ocd_apprt *rt = ocd_apprt_new(&l, &h);
    if (!rt) { CHECK(0); return; }
    CHECK(load(rt, 1, TWIN_JS) == 0 && load_py(rt, 2, TWIN_PY) == 0);
    for (size_t i = 0; i < sizeof TWIN_IN / sizeof *TWIN_IN; i++) {
        char *a[3] = { NULL, NULL, NULL };
        int rc[3];
        for (int k = 1; k <= 2; k++) { g_heard[k].n = 0; rc[k] = ocd_apprt_run(rt, (uint64_t)k, TWIN_IN[i].in, &a[k]); }
        int ok = rc[1] == TWIN_IN[i].rc && rc[2] == rc[1] && g_heard[1].n == TWIN_IN[i].calls && g_heard[2].n == g_heard[1].n &&
                 !a[1] == !a[2] && (!a[1] || same_json(a[1], a[2])) && (!TWIN_IN[i].want || (a[1] && same_json(a[1], TWIN_IN[i].want)));
        for (int c = 0; ok && c < g_heard[1].n; c++) {
            const char *x = strchr(g_heard[1].call[c], ' '), *y = strchr(g_heard[2].call[c], ' ');
            ok = x && y && x - g_heard[1].call[c] == y - g_heard[2].call[c] && !memcmp(g_heard[1].call[c], g_heard[2].call[c], (size_t)(x - g_heard[1].call[c])) &&
                 same_json(x + 1, y + 1);
        }
        CHECK(ok);
        if (!ok) {
            printf("    %s\n", TWIN_IN[i].in);
            for (int k = 1; k <= 2; k++) {
                printf("    %s: rc %s, answer %s\n", k == 1 ? "js" : "py", ocd_apprt_why(rc[k]), a[k] ? a[k] : "(none)");
                for (int c = 0; c < g_heard[k].n; c++) printf("      %s\n", g_heard[k].call[c]);
            }
        }
        free(a[1]);
        free(a[2]);
    }
    /* A method the API lacks is an AttributeError, before any call; a listener
     * asking for an argument there is none of is told which. */
    CHECK(load_py(rt, 2, "@app.command('/x')\ndef x(ack):\n    try:\n        app.client.admin_nothing(a=1)\n    except AttributeError as e:\n        ack(str(e))\n"
                         "@app.command('/y')\ndef y(ack, wrong):\n    ack('no')\n") == 0);
    g_heard[2].n = 0;
    CHECK(run_is(rt, 2, CMD("/x", ""), OCD_APPRT_OK, "{\"text\":\"client has no method admin_nothing\"}") && g_heard[2].n == 0);
    CHECK(run_is(rt, 2, CMD("/y", ""), OCD_APPRT_ERROR, NULL));
    ocd_apprt_free(rt);
}

int run_apprt_tests(void) {
    test_runs();
    test_nothing_ambient();
    test_limits_and_quarantine();
    test_budget();
    test_shared_heap();
    test_switches();
    test_listeners();
    test_fetch_and_tokens();
    /* A module's CPU timer runs on a thread the C library starts, which
     * ThreadSanitizer does not know and stops the process at. */
    if (!OC_UNDER_TSAN) {
        test_wasm_runs();
        test_wasm_refused();
        test_wasm_limits();
        test_wasm_budget();
        test_wasm_heaps();
        test_wasm_late_expiry();
        test_python_shared_heap();
    }
    test_python_runs();
    test_python_two_at_once();
    test_python_budget();
    test_python_as_javascript();
    return failures;
}
