/* The in-workspace apps' bindings (apprt.h): the prelude every app in
 * JavaScript runs first (Python's is apprt.python.c), the listener API and
 * services over the one host function, and on the C side each call an app
 * makes, its arguments checked at the boundary, then answered here (an outbound
 * request) or by the net loop (a Web API method as the app's bot, a service),
 * which applies the same scope and membership checks as the Web API
 * (docs/details/APPS.md §10.2). Written by hand (ARCH-133). */

#include "ocd/apprt.h"
#include "ocd/dbwriter.h"       /* OCD_APPSVC_* */
#include "ocd/mcp.h"            /* ocd_mcp_buf */
#include "ocd/unfurl.h"         /* ocd_unfurl_url_public, ocd_unfurl_url_target, ocd_public_request */
#include "ocd/webapi.h"         /* ocd_webapi_method_at */
#include "ocn/tls.h"
#include "ocs/clock.h"
#include "ocw/manifest.h"
#include "oct/json.h"

#include <ctype.h>
#include <mbedtls/base64.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---- the prelude ------------------------------------------------------------- */

/* `__METHODS__` is replaced by the Web API's method names, once. */
static const char PRELUDE[] =
"(function (g) {\n"
"  'use strict';\n"
"  const host = g.__host;\n"
"  delete g.__host;\n"
"  const call = (m, a) => JSON.parse(host(m, JSON.stringify(a === undefined ? {} : a)));\n"
"  const done = (v) => Promise.resolve(v);\n"
"  const fail = (e) => Promise.reject(e);\n"
"  const svc = (op, a) => { const r = call(op, a); if (r && r.ok) return r; const e = new Error(op + ': ' + (r && r.error || 'failed')); e.data = r; throw e; };\n"
"  function api(method, args) {\n"
"    let r;\n"
"    try { r = call('api', { method, args: args || {} }); } catch (e) { return fail(e); }\n"
"    if (r && r.ok) return done(r);\n"
"    const e = new Error('An API error occurred: ' + (r && r.error));\n"
"    e.code = 'slack_webapi_platform_error'; e.data = r;\n"
"    return fail(e);\n"
"  }\n"
"  const client = { apiCall: (m, a) => api(m, a) };\n"
"  for (const m of __METHODS__) {\n"
"    const p = m.split('.');\n"
"    let o = client;\n"
"    for (let i = 0; i < p.length - 1; i++) o = o[p[i]] || (o[p[i]] = {});\n"
"    o[p[p.length - 1]] = (a) => api(m, a);\n"
"  }\n"
"  const noop = () => {};\n"
"  const logger = { debug: noop, info: noop, warn: noop, error: noop, setLevel: noop, getLevel: () => 'info' };\n"
"  const L = { message: [], event: [], command: [], action: [], options: [], view: [], shortcut: [], schedule: [], webhook: [] };\n"
"  const fns = (a) => { const f = a.filter((x) => typeof x === 'function'); if (!f.length) throw new TypeError('a listener is a function'); return f; };\n"
"  const is = (c, v) => c === undefined || c === null || (typeof c === 'string' ? c === v : c instanceof RegExp ? c.test(v || '') : false);\n"
"  const app = {\n"
"    client, logger,\n"
"    message(...a) { const pat = typeof a[0] === 'function' ? undefined : a[0]; L.message.push({ c: pat, f: fns(a) }); },\n"
"    event(t, ...a) { L.event.push({ c: t, f: fns(a) }); },\n"
"    command(n, ...a) { L.command.push({ c: n, f: fns(a) }); },\n"
"    action(c, ...a) { L.action.push({ c, f: fns(a) }); },\n"
"    options(c, ...a) { L.options.push({ c, f: fns(a) }); },\n"
"    view(c, ...a) { L.view.push({ c, f: fns(a) }); },\n"
"    shortcut(c, ...a) { L.shortcut.push({ c, f: fns(a) }); },\n"
"    schedule(n, ...a) { L.schedule.push({ c: n, f: fns(a) }); },\n"
"    webhook(...a) { L.webhook.push({ c: undefined, f: fns(a) }); },\n"
"    store: {\n"
"      get: (key) => { try { const r = svc('kv.get', { key }); return done(r.value === null ? undefined : JSON.parse(r.value)); } catch (e) { return fail(e); } },\n"
"      set: (key, value) => { try { svc('kv.set', { key, value: JSON.stringify(value) }); return done(); } catch (e) { return fail(e); } },\n"
"      delete: (key) => { try { svc('kv.delete', { key }); return done(); } catch (e) { return fail(e); } },\n"
"      list: (prefix) => { try { return done(svc('kv.list', { prefix: prefix || '' }).keys); } catch (e) { return fail(e); } },\n"
"    },\n"
"    files: {\n"
"      put: (name, data) => {\n"
"        try {\n"
"          if (data instanceof Uint8Array) { let s = ''; for (let i = 0; i < data.length; i++) s += String.fromCharCode(data[i]); svc('files.put', { name, base64: btoa(s) }); }\n"
"          else svc('files.put', { name, text: String(data) });\n"
"          return done();\n"
"        } catch (e) { return fail(e); }\n"
"      },\n"
"      get: (name, o) => {\n"
"        try {\n"
"          const bin = !!(o && o.binary);\n"
"          const r = svc('files.get', { name, binary: bin });\n"
"          if (!bin) return done(r.text);\n"
"          const s = atob(r.base64), u = new Uint8Array(s.length);\n"
"          for (let i = 0; i < s.length; i++) u[i] = s.charCodeAt(i);\n"
"          return done(u);\n"
"        } catch (e) { return fail(e); }\n"
"      },\n"
"      delete: (name) => { try { svc('files.delete', { name }); return done(); } catch (e) { return fail(e); } },\n"
"      list: () => { try { return done(svc('files.list', {}).files); } catch (e) { return fail(e); } },\n"
"    },\n"
"    secrets: { get: (name) => { try { return done(svc('secrets.get', { name }).value); } catch (e) { return fail(e); } } },\n"
"    oauth: {\n"
"      connectUrl: (o) => { try { return done(svc('oauth.url', { user: o && o.user, provider: o && o.provider }).url); } catch (e) { return fail(e); } },\n"
"      token: (o) => { try { const r = svc('oauth.token', { user: o && o.user, provider: o && o.provider }); return done({ accessToken: r.access_token, expiresIn: r.expires_in }); } catch (e) { return fail(e); } },\n"
"    },\n"
"    fetch(url, o) {\n"
"      try {\n"
"        o = o || {};\n"
"        const r = svc('fetch', { url, method: o.method || 'GET', headers: o.headers || {}, body: o.body === undefined ? '' : String(o.body) });\n"
"        return done({ status: r.status, ok: r.status >= 200 && r.status < 300, headers: { 'content-type': r.content_type },\n"
"                      text: () => done(r.body), json: () => { try { return done(JSON.parse(r.body)); } catch (e) { return fail(e); } } });\n"
"      } catch (e) { return fail(e); }\n"
"    },\n"
"  };\n"
"  const asText = (m) => typeof m === 'string' ? { text: m } : (m || {});\n"
"  const sayIn = (ch, ts) => (m) => ch ? client.chat.postMessage(Object.assign({ channel: ch }, ts ? { thread_ts: ts } : {}, asText(m))) : fail(new Error('nowhere to say it'));\n"
"  const respondTo = (url) => (m) => { if (!url) return fail(new Error('no response_url')); try { return done(svc('respond', { url, message: asText(m) })); } catch (e) { return fail(e); } };\n"
"  async function chain(f, args) {\n"
"    let i = 0;\n"
"    const next = async () => { const fn = f[i++]; if (fn) await fn(Object.assign({}, args, { next })); };\n"
"    await next();\n"
"  }\n"
"  async function each(list, test, args) { for (const l of list) if (test(l.c)) await chain(l.f, args); }\n"
"  g.app = app;\n"
"  g.dispatch = async function (input) {\n"
"    const env = JSON.parse(input), body = env.body || {};\n"
"    let acked;\n"
"    const ack = async (r) => { if (acked === undefined) acked = r === undefined ? null : r; };\n"
"    const a0 = (body.authorizations && body.authorizations[0]) || {};\n"
"    const context = { botUserId: a0.user_id, teamId: body.team_id || (body.team && body.team.id), isEnterpriseInstall: false };\n"
"    const base = { body, client, context, logger, ack };\n"
"    if (env.type === 'event') {\n"
"      const ev = body.event || {};\n"
"      if (ev.user && ev.user === context.botUserId) return '';\n"
"      const ch = ev.channel || (ev.item && ev.item.channel) || ev.channel_id;\n"
"      const args = Object.assign(base, { event: ev, payload: ev, say: sayIn(typeof ch === 'object' ? ch.id : ch) });\n"
"      if (ev.type === 'message') {\n"
"        args.message = ev;\n"
"        for (const l of L.message) {\n"
"          let ok = true;\n"
"          if (typeof l.c === 'string') ok = (ev.text || '').includes(l.c);\n"
"          else if (l.c instanceof RegExp) { const m = l.c.exec(ev.text || ''); ok = !!m; if (m) context.matches = m; }\n"
"          if (ok) await chain(l.f, args);\n"
"        }\n"
"      }\n"
"      await each(L.event, (c) => is(c, ev.type), args);\n"
"      return '';\n"
"    }\n"
"    if (env.type === 'slash_commands') {\n"
"      const args = Object.assign(base, { command: body, payload: body, say: sayIn(body.channel_id), respond: respondTo(body.response_url) });\n"
"      await each(L.command, (c) => is(c, body.command), args);\n"
"    } else if (env.type === 'interactive') {\n"
"      const t = body.type;\n"
"      if (t === 'block_actions') {\n"
"        const ch = body.channel && body.channel.id, ts = body.container && body.container.thread_ts;\n"
"        for (const action of body.actions || []) {\n"
"          const args = Object.assign({}, base, { action, payload: action, say: sayIn(ch, ts), respond: respondTo(body.response_url) });\n"
"          await each(L.action, (c) => typeof c === 'object' && c && !(c instanceof RegExp)\n"
"            ? is(c.action_id, action.action_id) && is(c.block_id, action.block_id) && (!c.type || c.type === action.type)\n"
"            : is(c, action.action_id), args);\n"
"        }\n"
"      } else if (t === 'block_suggestion') {\n"
"        const args = Object.assign(base, { options: body, payload: body });\n"
"        await each(L.options, (c) => typeof c === 'object' && c && !(c instanceof RegExp)\n"
"          ? is(c.action_id, body.action_id) && is(c.block_id, body.block_id)\n"
"          : is(c, body.action_id), args);\n"
"      } else if (t === 'view_submission' || t === 'view_closed') {\n"
"        const view = body.view || {};\n"
"        const args = Object.assign(base, { view, payload: view });\n"
"        await each(L.view, (c) => typeof c === 'object' && c && !(c instanceof RegExp)\n"
"          ? is(c.callback_id, view.callback_id) && (c.type || 'view_submission') === t\n"
"          : t === 'view_submission' && is(c, view.callback_id), args);\n"
"      } else if (t === 'shortcut' || t === 'message_action') {\n"
"        const ch = body.channel && body.channel.id;\n"
"        const args = Object.assign(base, { shortcut: body, payload: body, say: sayIn(ch), respond: respondTo(body.response_url) });\n"
"        await each(L.shortcut, (c) => typeof c === 'object' && c && !(c instanceof RegExp)\n"
"          ? is(c.callback_id, body.callback_id) && (!c.type || c.type === t)\n"
"          : is(c, body.callback_id), args);\n"
"      }\n"
"    } else if (env.type === 'schedule') {\n"
"      await each(L.schedule, (c) => is(c, body.name), Object.assign(base, { schedule: body, payload: body }));\n"
"      return '';\n"
"    } else if (env.type === 'webhook') {\n"
"      let out;\n"
"      for (const l of L.webhook) { out = await l.f[0](Object.assign({}, base, { request: body, payload: body })); if (out !== undefined) break; }\n"
"      if (out === undefined) return JSON.stringify({ status: 404, content_type: 'text/plain', body: '' });\n"
"      if (typeof out === 'string') return JSON.stringify({ status: 200, content_type: 'text/plain', body: out });\n"
"      const b = out.body === undefined ? '' : out.body;\n"
"      return JSON.stringify({ status: out.status || 200, content_type: out.contentType || (typeof b === 'string' ? 'text/plain' : 'application/json'),\n"
"                              body: typeof b === 'string' ? b : JSON.stringify(b) });\n"
"    }\n"
"    if (acked === undefined || acked === null) return '';\n"
"    return JSON.stringify(typeof acked === 'string' ? { text: acked } : acked);\n"
"  };\n"
"})(globalThis);\n";

static pthread_once_t g_prelude_once = PTHREAD_ONCE_INIT;
static char *g_prelude;

char *ocd_apprt_with_methods(const char *text) {
    ocd_mcp_buf names = { 0 };
    ocd_mcp_put(&names, "[");
    for (size_t i = 0; ocd_webapi_method_at(i); i++) {
        const char *n = ocd_webapi_method_at(i)->name;
        if (i) ocd_mcp_put(&names, ",");
        ocd_mcp_put_str(&names, n, strlen(n));
    }
    ocd_mcp_put(&names, "]");
    const char *at = strstr(text, "__METHODS__");
    if (names.failed || !names.p || !at) { ocd_mcp_buf_free(&names); return NULL; }
    size_t head = (size_t)(at - text), tail = strlen(at + 11);
    char *out = malloc(head + names.len + tail + 1);
    if (out) {
        memcpy(out, text, head);
        memcpy(out + head, names.p, names.len);
        memcpy(out + head + names.len, at + 11, tail + 1);
    }
    ocd_mcp_buf_free(&names);
    return out;
}

static void prelude_make(void) { g_prelude = ocd_apprt_with_methods(PRELUDE); }

const char *ocd_apprt_prelude(void) {
    pthread_once(&g_prelude_once, prelude_make);
    return g_prelude;
}

/* ---- the host ------------------------------------------------------------------ */

typedef struct happ {
    struct happ *next;
    uint64_t     install;
    char        *hosts[OCW_APP_MAX_HOSTS];
    int          n_hosts;
} happ;

struct ocd_apphost {
    ocd_apphost_loop_fn loop;
    void               *loop_ctx;
    ocd_apphost_send_fn send;
    void               *send_ctx;
    pthread_mutex_t     mu;
    happ               *apps;
};

ocd_apphost *ocd_apphost_new(ocd_apphost_loop_fn loop, void *loop_ctx) {
    ocd_apphost *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    h->loop = loop;
    h->loop_ctx = loop_ctx;
    pthread_mutex_init(&h->mu, NULL);
    return h;
}

static void happ_free(happ *a) {
    for (int i = 0; i < a->n_hosts; i++) free(a->hosts[i]);
    free(a);
}

void ocd_apphost_free(ocd_apphost *h) {
    if (!h) return;
    while (h->apps) { happ *a = h->apps; h->apps = a->next; happ_free(a); }
    pthread_mutex_destroy(&h->mu);
    free(h);
}

void ocd_apphost_set_sender(ocd_apphost *h, ocd_apphost_send_fn fn, void *ctx) {
    if (!h) return;
    h->send = fn;
    h->send_ctx = ctx;
}

void ocd_apphost_drop_app(ocd_apphost *h, uint64_t install) {
    if (!h) return;
    pthread_mutex_lock(&h->mu);
    for (happ **pp = &h->apps; *pp; pp = &(*pp)->next)
        if ((*pp)->install == install) { happ *a = *pp; *pp = a->next; happ_free(a); break; }
    pthread_mutex_unlock(&h->mu);
}

int ocd_apphost_set_app(ocd_apphost *h, uint64_t install, const char *manifest) {
    if (!h || !manifest) return -1;
    ocw_manifest m;
    if (ocw_manifest_parse(manifest, strlen(manifest), &m, NULL, 0) != 0) return -1;
    happ *a = calloc(1, sizeof *a);
    if (!a) { ocw_manifest_free(&m); return -1; }
    a->install = install;
    for (int i = 0; i < m.n_hosts; i++) if ((a->hosts[a->n_hosts] = strdup(m.hosts[i]))) a->n_hosts++;
    ocw_manifest_free(&m);
    ocd_apphost_drop_app(h, install);
    pthread_mutex_lock(&h->mu);
    a->next = h->apps;
    h->apps = a;
    pthread_mutex_unlock(&h->mu);
    return 0;
}

static int host_listed(ocd_apphost *h, uint64_t install, const char *host) {
    int ok = 0;
    pthread_mutex_lock(&h->mu);
    for (happ *a = h->apps; a && !ok; a = a->next)
        if (a->install == install)
            for (int i = 0; i < a->n_hosts && !ok; i++) ok = strcasecmp(a->hosts[i], host) == 0;
    pthread_mutex_unlock(&h->mu);
    return ok;
}

static int url_https_public(const char *url, char *host, size_t hcap, char *why, size_t cap) {
    char port[16];
    if (!url || strncasecmp(url, "https://", 8) != 0) { snprintf(why, cap, "only https addresses"); return 0; }
    if (strlen(url) > 2000 || ocd_unfurl_url_target(url, host, hcap, port, sizeof port) != 0) { snprintf(why, cap, "invalid_url"); return 0; }
    for (const char *p = url; *p; p++) if ((unsigned char)*p <= 0x20) { snprintf(why, cap, "invalid_url"); return 0; }
    if (!ocd_unfurl_url_public(url)) { snprintf(why, cap, "host_not_public"); return 0; }
    return 1;
}

int ocd_apphost_url_ok(ocd_apphost *h, uint64_t install, const char *url, char *why, size_t cap) {
    char host[256], port[16];
    if (!url || strncasecmp(url, "https://", 8) != 0) { snprintf(why, cap, "only https addresses"); return 0; }
    if (ocd_unfurl_url_target(url, host, sizeof host, port, sizeof port) != 0) { snprintf(why, cap, "invalid_url"); return 0; }
    /* Its own hosts before the name is looked up: one not listed is never resolved. */
    if (!host_listed(h, install, host)) { snprintf(why, cap, "host_not_allowed"); return 0; }
    return url_https_public(url, host, sizeof host, why, cap);
}

/* The real sender: unfurl.h's gated request, which checks each address it
 * connects to again, over a TLS client of its own. */
static int real_send(void *ctx, const char *method, const char *url, const char *ctype, const char *body, size_t len,
                     const char *headers, int timeout_ms, int *status, char **out_ctype, char **out, size_t *out_len) {
    (void)ctx;
    ocn_tls_client tls;
    if (ocn_tls_client_init_ca(&tls) != 0) return -1;
    ocd_public_resp r;
    int rc = ocd_public_request(&tls, method, url, ctype, body, len, headers, OCD_APPHOST_FETCH_MAX, timeout_ms, &r);
    ocn_tls_client_free(&tls);
    if (rc != 0) return -1;
    if (r.truncated) { ocd_public_resp_free(&r); return -1; }
    *status = r.status;
    *out_ctype = strdup(r.ctype);
    *out = r.body;
    *out_len = r.len;
    return 0;
}

static int send_req(ocd_apphost *h, const char *method, const char *url, const char *ctype, const char *body, size_t len,
                    const char *headers, int *status, char **out_ctype, char **out, size_t *out_len) {
    *out_ctype = NULL;
    *out = NULL;
    *out_len = 0;
    return (h->send ? h->send : real_send)(h->send_ctx, method, url, ctype, body, len, headers, OCD_APPHOST_FETCH_MS,
                                           status, out_ctype, out, out_len);
}

/* ---- reading an app's arguments ------------------------------------------------ */

typedef struct { oct_json d; int ok; } args_t;

static int args_read(args_t *a, const char *js) {
    memset(a, 0, sizeof *a);
    a->ok = js && oct_json_parse(&a->d, js, strlen(js)) == 0 && a->d.n > 0 && a->d.t[0].type == JSMN_OBJECT;
    return a->ok ? 0 : -1;
}

static void args_free(args_t *a) { if (a->ok) oct_json_free(&a->d); }

/* String argument `key`, unescaped (heap), at most `max` bytes; NULL when
 * absent, not a string, or too long. */
static char *arg_str(const args_t *a, const char *key, size_t max) {
    int i = oct_json_get(&a->d, 0, key);
    if (i < 0 || a->d.t[i].type != JSMN_STRING) return NULL;
    size_t n = (size_t)(a->d.t[i].end - a->d.t[i].start);
    if (n > 6 * max + 16) return NULL;
    char *out = malloc(n + 1);
    if (!out) return NULL;
    long m = oct_json_unescape(a->d.js + a->d.t[i].start, n, out, n + 1);
    if (m < 0 || (size_t)m > max || memchr(out, '\0', (size_t)m)) { free(out); return NULL; }
    out[m] = '\0';
    return out;
}

static int arg_bool(const args_t *a, const char *key) {
    int i = oct_json_get(&a->d, 0, key);
    return i >= 0 && oct_json_true(&a->d, i);
}

/* A person named as the Web API names them, "U42": 0 with the id, or -1. */
static int arg_user(const args_t *a, const char *key, uint64_t *id) {
    char *s = arg_str(a, key, 24);
    int rc = s ? ocd_webapi_id(s, strlen(s), 'U', id) : -1;
    free(s);
    return rc;
}

static char *errjson(const char *error) {
    ocd_mcp_buf b = { 0 };
    ocd_mcp_put(&b, "{\"ok\":false,\"error\":");
    ocd_mcp_put_str(&b, error, strlen(error));
    ocd_mcp_put(&b, "}");
    if (b.failed) { ocd_mcp_buf_free(&b); return NULL; }
    return b.p;
}

/* ---- the calls -------------------------------------------------------------------- */

static char *loop_ask(ocd_apphost *h, uint64_t install, const char *kind, ocd_mcp_buf *b, char *err, size_t cap) {
    if (b->failed || !b->p) { ocd_mcp_buf_free(b); snprintf(err, cap, "internal_error"); return NULL; }
    char *ans = h->loop ? h->loop(h->loop_ctx, install, kind, b->p, err, cap) : NULL;
    if (!h->loop) snprintf(err, cap, "not_allowed");
    ocd_mcp_buf_free(b);
    return ans;
}

/* A service op: {"op", "text", "value" | "value_b64", "user"}. */
static char *svc(ocd_apphost *h, uint64_t install, int op, const char *text, const char *value, size_t vlen, int b64,
                 uint64_t user, char *err, size_t cap) {
    ocd_mcp_buf b = { 0 };
    ocd_mcp_putf(&b, "{\"op\":%d,\"user\":%llu,\"text\":", op, (unsigned long long)user);
    ocd_mcp_put_str(&b, text ? text : "", text ? strlen(text) : 0);
    if (value) {
        ocd_mcp_put(&b, b64 ? ",\"value_b64\":" : ",\"value\":");
        ocd_mcp_put_str(&b, value, vlen);
    }
    ocd_mcp_put(&b, "}");
    return loop_ask(h, install, "svc", &b, err, cap);
}

static int utf8_ok(const unsigned char *s, size_t n) {
    for (size_t i = 0; i < n;) {
        unsigned c = s[i];
        size_t k = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (!k || i + k > n || (c == 0)) return 0;
        for (size_t j = 1; j < k; j++) if ((s[i + j] & 0xC0) != 0x80) return 0;
        i += k;
    }
    return 1;
}

/* files.get: the writer's base64 as the app asked for it -- text, which must
 * be UTF-8, or base64 for its own decoding. */
static char *file_out(char *ans, int binary) {
    args_t r;
    if (args_read(&r, ans) != 0) { args_free(&r); return ans; }
    int i = oct_json_get(&r.d, 0, "data");
    if (i < 0) { args_free(&r); return ans; }       /* an error: as it is */
    const char *enc = r.d.js + r.d.t[i].start;
    size_t elen = (size_t)(r.d.t[i].end - r.d.t[i].start), n = 0;
    ocd_mcp_buf b = { 0 };
    if (binary) {
        ocd_mcp_put(&b, "{\"ok\":true,\"base64\":\"");
        ocd_mcp_putn(&b, enc, elen);
        ocd_mcp_put(&b, "\"}");
    } else {
        unsigned char *raw = malloc(elen + 1);
        if (raw && mbedtls_base64_decode(raw, elen + 1, &n, (const unsigned char *)enc, elen) == 0 && utf8_ok(raw, n)) {
            ocd_mcp_put(&b, "{\"ok\":true,\"text\":");
            ocd_mcp_put_str(&b, (const char *)raw, n);
            ocd_mcp_put(&b, "}");
        } else ocd_mcp_put(&b, "{\"ok\":false,\"error\":\"not_text\"}");
        free(raw);
    }
    args_free(&r);
    free(ans);
    if (b.failed) { ocd_mcp_buf_free(&b); return NULL; }
    return b.p;
}

/* fetch: {"url","method","headers":{},"body"}. */
static char *do_fetch(ocd_apphost *h, uint64_t install, const args_t *a, char *err, size_t cap) {
    char *url = arg_str(a, "url", 2000), *method = arg_str(a, "method", 10), *body = arg_str(a, "body", OCD_APPHOST_FETCH_MAX);
    char why[96] = "";
    char *ret = NULL;
    static const char *const METHODS[] = { "GET", "POST", "PUT", "PATCH", "DELETE", "HEAD", NULL };
    int mok = 0;
    for (int i = 0; method && METHODS[i]; i++) if (!strcmp(method, METHODS[i])) mok = 1;
    if (!url || !mok || (!body && oct_json_get(&a->d, 0, "body") >= 0)) { ret = errjson("invalid_arguments"); goto out; }
    if (!ocd_apphost_url_ok(h, install, url, why, sizeof why)) { ret = errjson(why); goto out; }
    /* Its headers: names of letters, digits and dashes, values of one line,
     * none the request's own framing. */
    ocd_mcp_buf hb = { 0 };
    char ctype[200] = "";
    int hi = oct_json_get(&a->d, 0, "headers");
    if (hi >= 0 && a->d.t[hi].type == JSMN_OBJECT) {
        int k = hi + 1;
        for (int n = 0; n < a->d.t[hi].size; n++) {
            char name[64], val[1024];
            int vi = k + 1;
            if (oct_json_str(&a->d, k, name, sizeof name) != 0 || oct_json_str(&a->d, vi, val, sizeof val) != 0) {
                ocd_mcp_buf_free(&hb); ret = errjson("invalid_header"); goto out;
            }
            int bad = !name[0];
            for (const char *p = name; *p; p++) if (!isalnum((unsigned char)*p) && *p != '-') bad = 1;
            for (const char *p = val; *p; p++) if (*p == '\r' || *p == '\n') bad = 1;
            if (!strcasecmp(name, "host") || !strcasecmp(name, "content-length") || !strcasecmp(name, "connection") ||
                !strcasecmp(name, "transfer-encoding") || !strcasecmp(name, "user-agent") || !strcasecmp(name, "accept")) bad = 1;
            if (bad) { ocd_mcp_buf_free(&hb); ret = errjson("invalid_header"); goto out; }
            if (!strcasecmp(name, "content-type")) snprintf(ctype, sizeof ctype, "%.199s", val);
            else ocd_mcp_putf(&hb, "%s: %s\r\n", name, val);
            k = oct_json_skip(&a->d, vi);
        }
    }
    int status = 0;
    char *rctype = NULL, *rbody = NULL;
    size_t rlen = 0;
    size_t blen = body ? strlen(body) : 0;
    if (send_req(h, method, url, ctype[0] ? ctype : blen ? "text/plain; charset=utf-8" : NULL, body, blen,
                 hb.p, &status, &rctype, &rbody, &rlen) != 0) {
        ocd_mcp_buf_free(&hb);
        ret = errjson("request_failed");
        goto out;
    }
    ocd_mcp_buf_free(&hb);
    ocd_mcp_buf b = { 0 };
    ocd_mcp_putf(&b, "{\"ok\":true,\"status\":%d,\"content_type\":", status);
    ocd_mcp_put_str(&b, rctype ? rctype : "", rctype ? strlen(rctype) : 0);
    ocd_mcp_put(&b, ",\"body\":");
    ocd_mcp_put_str(&b, rbody ? rbody : "", utf8_ok((const unsigned char *)(rbody ? rbody : ""), rlen) ? rlen : 0);
    ocd_mcp_put(&b, "}");
    free(rctype);
    free(rbody);
    if (b.failed) { ocd_mcp_buf_free(&b); snprintf(err, cap, "internal_error"); goto out; }
    ret = b.p;
out:
    free(url);
    free(method);
    free(body);
    return ret;
}

/* Form-encode `s` onto `b`. */
static void form_put(ocd_mcp_buf *b, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') { char c[2] = { (char)*p, 0 }; ocd_mcp_put(b, c); }
        else ocd_mcp_putf(b, "%%%02X", *p);
    }
}

char *ocd_apphost_token_exchange(ocd_apphost *h, const char *token_url, const char *form, const char *old_refresh,
                                 char *err, size_t cap) {
    char host[256], why[96];
    if (!url_https_public(token_url, host, sizeof host, why, sizeof why)) { snprintf(err, cap, "%s", why); return NULL; }
    int status = 0;
    char *ctype = NULL, *body = NULL;
    size_t len = 0;
    if (send_req(h, "POST", token_url, "application/x-www-form-urlencoded", form, strlen(form), "Accept: application/json\r\n",
                 &status, &ctype, &body, &len) != 0) {
        snprintf(err, cap, "the provider could not be reached");
        return NULL;
    }
    free(ctype);
    char *ret = NULL;
    oct_json d;
    char access[2048] = "", refresh[2048] = "";
    uint64_t expires = 0;
    if (status / 100 == 2 && body && oct_json_parse(&d, body, len) == 0) {
        if (d.n > 0 && d.t[0].type == JSMN_OBJECT && oct_json_get_str(&d, 0, "access_token", access, sizeof access) == 0) {
            (void)oct_json_get_str(&d, 0, "refresh_token", refresh, sizeof refresh);
            int ei = oct_json_get(&d, 0, "expires_in");
            if (ei >= 0) (void)oct_json_u64(&d, ei, &expires);
            ocd_mcp_buf b = { 0 };
            ocd_mcp_put(&b, "{\"access_token\":");
            ocd_mcp_put_str(&b, access, strlen(access));
            const char *rt = refresh[0] ? refresh : old_refresh ? old_refresh : "";
            ocd_mcp_put(&b, ",\"refresh_token\":");
            ocd_mcp_put_str(&b, rt, strlen(rt));
            ocd_mcp_putf(&b, ",\"expires_at_ms\":%llu}",
                         (unsigned long long)(expires ? ocs_clock_wall_ms() + expires * 1000 : 0));
            if (!b.failed) ret = b.p; else ocd_mcp_buf_free(&b);
        }
        oct_json_free(&d);
    }
    if (!ret) snprintf(err, cap, "the provider refused");
    memset(access, 0, sizeof access);
    memset(refresh, 0, sizeof refresh);
    free(body);
    return ret;
}

/* oauth.token: the person's access token, refreshed first when it has run out. */
static char *do_token(ocd_apphost *h, uint64_t install, const char *provider, uint64_t user, char *err, size_t cap) {
    char *ans = svc(h, install, OCD_APPSVC_LINK_GET, provider, NULL, 0, 0, user, err, cap);
    if (!ans) return NULL;
    oct_json d;
    char *ret = NULL;
    if (oct_json_parse(&d, ans, strlen(ans)) != 0 || d.n < 1) { free(ans); return errjson("internal_error"); }
    int ok = oct_json_get(&d, 0, "ok");
    if (ok < 0 || !oct_json_true(&d, ok)) { oct_json_free(&d); return ans; }   /* its error, as it is */
    int ti = oct_json_get(&d, 0, "tokens");
    char access[2048] = "", refresh[2048] = "", token_url[1024] = "", cid[512] = "", csec[512] = "";
    uint64_t exp = 0;
    if (ti >= 0 && d.t[ti].type == JSMN_OBJECT) {
        (void)oct_json_get_str(&d, ti, "access_token", access, sizeof access);
        (void)oct_json_get_str(&d, ti, "refresh_token", refresh, sizeof refresh);
        int ei = oct_json_get(&d, ti, "expires_at_ms");
        if (ei >= 0) (void)oct_json_u64(&d, ei, &exp);
    }
    (void)oct_json_get_str(&d, 0, "token_url", token_url, sizeof token_url);
    (void)oct_json_get_str(&d, 0, "client_id", cid, sizeof cid);
    (void)oct_json_get_str(&d, 0, "client_secret", csec, sizeof csec);
    oct_json_free(&d);
    memset(ans, 0, strlen(ans));
    free(ans);
    uint64_t now = ocs_clock_wall_ms();
    if (exp && exp <= now + 60000) {
        if (!refresh[0]) { ret = errjson("token_expired"); goto out; }
        ocd_mcp_buf f = { 0 };
        ocd_mcp_put(&f, "grant_type=refresh_token&refresh_token=");
        form_put(&f, refresh);
        ocd_mcp_put(&f, "&client_id=");
        form_put(&f, cid);
        ocd_mcp_put(&f, "&client_secret=");
        form_put(&f, csec);
        char e2[96];
        char *tok = f.failed ? NULL : ocd_apphost_token_exchange(h, token_url, f.p, refresh, e2, sizeof e2);
        if (f.p) memset(f.p, 0, f.len);
        ocd_mcp_buf_free(&f);
        if (!tok) { ret = errjson("token_refresh_failed"); goto out; }
        char *st = svc(h, install, OCD_APPSVC_LINK_STORE, provider, tok, strlen(tok), 0, user, err, cap);
        free(st);
        if (oct_json_parse(&d, tok, strlen(tok)) == 0) {
            (void)oct_json_get_str(&d, 0, "access_token", access, sizeof access);
            int ei = oct_json_get(&d, 0, "expires_at_ms");
            exp = 0;
            if (ei >= 0) (void)oct_json_u64(&d, ei, &exp);
            oct_json_free(&d);
        }
        memset(tok, 0, strlen(tok));
        free(tok);
    }
    ocd_mcp_buf b = { 0 };
    ocd_mcp_put(&b, "{\"ok\":true,\"access_token\":");
    ocd_mcp_put_str(&b, access, strlen(access));
    if (exp) ocd_mcp_putf(&b, ",\"expires_in\":%llu", (unsigned long long)(exp > now ? (exp - now) / 1000 : 0));
    ocd_mcp_put(&b, "}");
    if (!b.failed) ret = b.p; else ocd_mcp_buf_free(&b);
out:
    memset(access, 0, sizeof access);
    memset(refresh, 0, sizeof refresh);
    memset(csec, 0, sizeof csec);
    return ret;
}

char *ocd_apphost_call(void *ctx, uint64_t install, const char *method, const char *args, char *err, size_t cap) {
    ocd_apphost *h = ctx;
    args_t a;
    if (!h || args_read(&a, args) != 0) { args_free(&a); snprintf(err, cap, "invalid_arguments"); return NULL; }
    char *ret = NULL, *s1 = NULL, *s2 = NULL;
    uint64_t user = 0;
    if (!strcmp(method, "api")) {
        /* A method of the table, and its arguments an object: the loop's to run. */
        s1 = arg_str(&a, "method", 64);
        int ai = oct_json_get(&a.d, 0, "args");
        if (!s1 || !ocd_webapi_method_find(s1, strlen(s1)) || ai < 0 || a.d.t[ai].type != JSMN_OBJECT) {
            ret = errjson(s1 && !ocd_webapi_method_find(s1, strlen(s1)) ? "unknown_method" : "invalid_arguments");
        } else {
            ocd_mcp_buf b = { 0 };
            ocd_mcp_put(&b, "{\"method\":");
            ocd_mcp_put_str(&b, s1, strlen(s1));
            ocd_mcp_put(&b, ",\"args\":");
            ocd_mcp_putn(&b, a.d.js + a.d.t[ai].start, (size_t)(a.d.t[ai].end - a.d.t[ai].start));
            ocd_mcp_put(&b, "}");
            ret = loop_ask(h, install, "api", &b, err, cap);
        }
    } else if (!strcmp(method, "kv.get") || !strcmp(method, "kv.delete")) {
        if (!(s1 = arg_str(&a, "key", 256)) || !s1[0]) ret = errjson("invalid_key");
        else ret = svc(h, install, !strcmp(method, "kv.get") ? OCD_APPSVC_KV_GET : OCD_APPSVC_KV_DELETE, s1, NULL, 0, 0, 0, err, cap);
    } else if (!strcmp(method, "kv.set")) {
        if (!(s1 = arg_str(&a, "key", 256)) || !s1[0]) ret = errjson("invalid_key");
        else if (!(s2 = arg_str(&a, "value", 64u << 10))) ret = errjson("invalid_value");
        else ret = svc(h, install, OCD_APPSVC_KV_SET, s1, s2, strlen(s2), 0, 0, err, cap);
    } else if (!strcmp(method, "kv.list")) {
        if (!(s1 = arg_str(&a, "prefix", 256))) ret = errjson("invalid_key");
        else ret = svc(h, install, OCD_APPSVC_KV_LIST, s1, NULL, 0, 0, 0, err, cap);
    } else if (!strcmp(method, "files.put")) {
        s1 = arg_str(&a, "name", 200);
        s2 = arg_str(&a, "text", 4u << 20);
        char *b64 = s2 ? NULL : arg_str(&a, "base64", ((4u << 20) / 3 + 4) * 4);
        if (!s1 || !s1[0]) ret = errjson("invalid_name");
        else if (!s2 && !b64) ret = errjson("invalid_value");
        else ret = svc(h, install, OCD_APPSVC_FILE_PUT, s1, s2 ? s2 : b64, strlen(s2 ? s2 : b64), !s2, 0, err, cap);
        free(b64);
    } else if (!strcmp(method, "files.get") || !strcmp(method, "files.delete")) {
        if (!(s1 = arg_str(&a, "name", 200)) || !s1[0]) ret = errjson("invalid_name");
        else if (!strcmp(method, "files.delete")) ret = svc(h, install, OCD_APPSVC_FILE_DELETE, s1, NULL, 0, 0, 0, err, cap);
        else if ((ret = svc(h, install, OCD_APPSVC_FILE_GET, s1, NULL, 0, 0, 0, err, cap))) ret = file_out(ret, arg_bool(&a, "binary"));
    } else if (!strcmp(method, "files.list")) {
        ret = svc(h, install, OCD_APPSVC_FILE_LIST, "", NULL, 0, 0, 0, err, cap);
    } else if (!strcmp(method, "secrets.get")) {
        if (!(s1 = arg_str(&a, "name", 64)) || !s1[0]) ret = errjson("unknown_secret");
        else ret = svc(h, install, OCD_APPSVC_SECRET_GET, s1, NULL, 0, 0, 0, err, cap);
    } else if (!strcmp(method, "oauth.url") || !strcmp(method, "oauth.token")) {
        if (arg_user(&a, "user", &user) != 0) ret = errjson("user_not_found");
        else if (!(s1 = arg_str(&a, "provider", 63)) || !s1[0]) ret = errjson("unknown_provider");
        else if (!strcmp(method, "oauth.url")) ret = svc(h, install, OCD_APPSVC_LINK_URL, s1, NULL, 0, 0, user, err, cap);
        else ret = do_token(h, install, s1, user, err, cap);
    } else if (!strcmp(method, "fetch")) {
        ret = do_fetch(h, install, &a, err, cap);
    } else if (!strcmp(method, "respond")) {
        int mi = oct_json_get(&a.d, 0, "message");
        if (!(s1 = arg_str(&a, "url", 600)) || mi < 0 || a.d.t[mi].type != JSMN_OBJECT) ret = errjson("invalid_arguments");
        else {
            ocd_mcp_buf b = { 0 };
            ocd_mcp_put(&b, "{\"url\":");
            ocd_mcp_put_str(&b, s1, strlen(s1));
            ocd_mcp_put(&b, ",\"message\":");
            ocd_mcp_putn(&b, a.d.js + a.d.t[mi].start, (size_t)(a.d.t[mi].end - a.d.t[mi].start));
            ocd_mcp_put(&b, "}");
            ret = loop_ask(h, install, "respond", &b, err, cap);
        }
    } else {
        snprintf(err, cap, "unknown_method");
    }
    free(s1);
    free(s2);
    args_free(&a);
    return ret;
}
