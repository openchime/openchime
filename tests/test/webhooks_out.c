/* Outgoing webhooks' delivery (webhooks_out.h, docs/details/WEBHOOKS.md): the
 * signature, the endpoint check and each delivery against a stand-in receiver,
 * the retry headers and reasons, and the whole path from the writer's
 * queue through the worker -- a failing address retried and, after a day of
 * failing on the writer's injected clock, turned off. */

#include "check.h"
#include "ocs/clock.h"
#include "testenv.h"
#include "ocd/dbwriter.h"
#include "ocd/webhooks_out.h"
#include "ocd/webapi.h"       /* a message's ts, as an envelope carries it */
#include "ocd/totp.h"
#include "ocd/widget.h"
#include "ocd/config.h"
#include "fakehttp.h"

#include <mbedtls/md.h>
#include <sqlite3.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RX_MAX FAKE_HTTP_MAX
enum { RX_ECHO, RX_ECHO_JSON, RX_OK, RX_FAIL, RX_WRONG, RX_NONE, RX_YES, RX_NO, RX_NO_RETRY };

/* A receiver, as the outgoing-request hook: answers each request as `mode[i]`
 * says -- RX_NONE is nobody there -- and keeps what came. */
typedef struct {
    fake_http rec;
    int       mode[RX_MAX];
} receiver;

static void header_value(const char *req, const char *name, char *out, size_t cap) {
    fake_http_header(req, name, out, cap);
}

static int receiver_hook(void *ctx, const ocd_https_req *rq, ocd_https_resp *r, char *err, size_t errcap) {
    receiver *rx = ctx;
    int i = rx->rec.seen;
    fake_http_record(&rx->rec, rq);
    int mode = i < RX_MAX ? rx->mode[i] : RX_NONE;
    if (mode == RX_NONE) { snprintf(err, errcap, "nobody listening"); return -1; }
    char challenge[96] = "";
    const char *ch = i < RX_MAX ? strstr(rx->rec.body[i], "\"challenge\":\"") : NULL;
    if (ch) {
        ch += 13;
        size_t k = strcspn(ch, "\"");
        snprintf(challenge, sizeof challenge, "%.*s", (int)k, ch);
    }
    char reply[256];
    int status = mode == RX_FAIL || mode == RX_NO_RETRY ? 500 : 200;
    if (mode == RX_ECHO) snprintf(reply, sizeof reply, "%s", challenge);
    else if (mode == RX_ECHO_JSON) snprintf(reply, sizeof reply, "{\"challenge\":\"%s\"}", challenge);
    else if (mode == RX_WRONG) snprintf(reply, sizeof reply, "not-the-challenge");
    else if (mode == RX_YES) snprintf(reply, sizeof reply, "{\"verified\":true}");
    else if (mode == RX_NO) snprintf(reply, sizeof reply, "{\"verified\":false}");
    else snprintf(reply, sizeof reply, "ok");
    return ocd_https_resp_set(r, status, mode == RX_NO_RETRY ? "X-Slack-No-Retry: 1\r\n" : NULL, reply, strlen(reply));
}

/* Install `rx` answering `n` requests as `modes` says; the address it is at. */
static void rx_start(receiver *rx, const int *modes, int n, char *url, size_t cap) {
    memset(rx, 0, sizeof *rx);
    for (int i = 0; i < RX_MAX; i++) rx->mode[i] = i < n ? modes[i] : RX_NONE;
    snprintf(url, cap, "https://receiver.test/events");
    ocd_https_seam_set_hook(receiver_hook, rx);
}

static void rx_end(receiver *rx) {
    (void)rx;
    fake_http_remove();
}

/* The clock the worker signs with. */
static uint64_t g_clock_ms = 1730295731000ull;
static uint64_t held_clock(void *ctx) { (void)ctx; return g_clock_ms; }

/* The worker's next result: what it has finished, or what a step on this
 * thread finishes. 1, or 0 when nothing was handed over. */
static int next_result(ocd_webhooks_out *o, ocd_owh_result *r) {
    if (ocd_webhooks_out_next(o, r)) return 1;
    ocd_webhooks_out_step(o, g_clock_ms);
    return ocd_webhooks_out_next(o, r);
}
/* Whether `head` carries a signature over `body` made with `secret`. */
static int signed_by(const char *head, const char *body, const char *secret) {
    char ts[32], sig[128];
    header_value(head, "X-Slack-Request-Timestamp:", ts, sizeof ts);
    header_value(head, "X-Slack-Signature:", sig, sizeof sig);
    char base[4096];
    int n = snprintf(base, sizeof base, "v0:%s:%s", ts, body);
    unsigned char mac[32];
    if (n < 0 || mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const unsigned char *)secret,
                                 strlen(secret), (const unsigned char *)base, (size_t)n, mac) != 0) return 0;
    char want[3 + 64 + 1] = "v0=";
    for (int i = 0; i < 32; i++) snprintf(want + 3 + 2 * i, 3, "%02x", mac[i]);
    return ts[0] && strcmp(sig, want) == 0;
}

/* A sender that never answers in time. */
static int timeout_sender(void *ctx, const char *url, const char *headers, const char *body, size_t len,
                          int timeout_ms, ocd_owh_reply *out) {
    (void)ctx; (void)url; (void)headers; (void)body; (void)len;
    memset(out, 0, sizeof *out);
    out->timed_out = timeout_ms == OCD_OUTWH_TIMEOUT_MS;
    return -1;
}

/* A sender that keeps how long it was given, and does not answer in it. */
static int g_given_ms;
static int given_sender(void *ctx, const char *url, const char *headers, const char *body, size_t len,
                        int timeout_ms, ocd_owh_reply *out) {
    (void)ctx; (void)url; (void)headers; (void)body; (void)len;
    memset(out, 0, sizeof *out);
    g_given_ms = timeout_ms;
    out->timed_out = 1;
    return -1;
}

static const uint8_t KEY[OCD_FACTOR_KEY_LEN] = { 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
                                                7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7 };

/* The writer's time `ms` further on, on the one clock the runner holds -- a
 * delivery's retry coming due, a failing webhook's grace running out; each call
 * on top of the last. 0 takes the clock back to where it stood before the first. */
static uint64_t g_ahead_ms;
static void clock_ahead(uint64_t ms) {
    if (ms) { g_ahead_ms += ms; ocs_clock_set_wall(ocs_clock_wall_ms() + ms); }
    else    { ocs_clock_set_wall(ocs_clock_wall_ms() - g_ahead_ms); g_ahead_ms = 0; }
}

static void test_signature(void) {
    /* The convention's own worked example. */
    const char *body = "token=xyzz0WbapA4vBCDEFasx0q6G&team_id=T1DC2JH3J&team_domain=testteamnow&channel_id=G8PSS9T3V"
                       "&channel_name=foobar&user_id=U2CERLKJA&user_name=roadrunner&command=%2Fwebhook-collect&text="
                       "&response_url=https%3A%2F%2Fhooks.slack.com%2Fcommands%2FT1DC2JH3J%2F397700885554%2F96rGlfmibIGlgcZRskXaIFfN"
                       "&trigger_id=398738663015.47445629121.803a0bc887a14d10d2c447fce8b6703c";
    char sig[3 + 64 + 1];
    CHECK(ocd_owh_sign("8f742231b10e8888abcd99yyyzzz85a5", 1531420618ull, body, strlen(body), sig) == 0);
    CHECK(strcmp(sig, "v0=a2114d57b48eac39b9ad189dd8316235a7b4a8d21a10bd27519666489c69b503") == 0);
    uint8_t raw[OCD_OUTWH_SECRET_LEN];
    for (size_t i = 0; i < sizeof raw; i++) raw[i] = (uint8_t)(i * 17);
    char text[2 * OCD_OUTWH_SECRET_LEN + 1];
    ocd_owh_secret_text(raw, text);
    CHECK(strlen(text) == 2 * OCD_OUTWH_SECRET_LEN && strncmp(text, "0011223344", 10) == 0);
    /* What an endpoint's answer to the check may be. */
    CHECK(ocd_owh_echoes("abc123", 6, "abc123"));
    CHECK(ocd_owh_echoes(" abc123\r\n", 9, "abc123"));
    CHECK(ocd_owh_echoes("{\"challenge\":\"abc123\"}", 22, "abc123"));
    CHECK(!ocd_owh_echoes("abc12", 5, "abc123"));
    CHECK(!ocd_owh_echoes("{\"challenge\":\"nope\"}", 20, "abc123"));
    CHECK(!ocd_owh_echoes(NULL, 0, "abc123"));
}

/* The endpoint check: signed, and passed only by an endpoint that echoes. */
static void test_check(void) {
    static receiver rx;
    char url[96];
    const int modes[] = { RX_ECHO, RX_ECHO_JSON, RX_WRONG, RX_FAIL };
    rx_start(&rx, modes, 4, url, sizeof url);
    ocd_webhooks_out *o = ocd_webhooks_out_new(KEY, NULL, held_clock, NULL);
    CHECK(o != NULL);
    if (!o) return;
    uint8_t secret[OCD_OUTWH_SECRET_LEN];
    memset(secret, 0xa5, sizeof secret);
    char text[2 * OCD_OUTWH_SECRET_LEN + 1];
    ocd_owh_secret_text(secret, text);
    const int want[] = { 1, 1, 0, 0 };
    for (int i = 0; i < 4; i++) {
        ocd_webhooks_out_check(o, 100u + (uint64_t)i, url, secret);
        ocd_owh_result r;
        CHECK(next_result(o, &r) && r.check_tag == 100u + (uint64_t)i && r.ok == want[i]);
    }
    ocd_webhooks_out_stop(o);
    rx_end(&rx);
    CHECK(rx.rec.seen == 4);
    CHECK(strstr(rx.rec.body[0], "\"type\":\"url_verification\"") && strstr(rx.rec.body[0], "\"challenge\":\""));
    CHECK(strncmp(rx.rec.head[0], "POST /events ", 13) == 0);
    CHECK(signed_by(rx.rec.head[0], rx.rec.body[0], text));
    char ts[32];
    header_value(rx.rec.head[0], "X-Slack-Request-Timestamp:", ts, sizeof ts);
    CHECK(strcmp(ts, "1730295731") == 0);                   /* the injected clock, in seconds */
    CHECK(strcmp(rx.rec.body[0], rx.rec.body[1]) != 0);             /* a new challenge each time */
}

static ocd_outwh_due due_for(uint64_t id, uint64_t hook, uint32_t attempts, const char *reason, char *url,
                            const char *payload, const uint8_t secret[OCD_OUTWH_SECRET_LEN]) {
    ocd_outwh_due d;
    memset(&d, 0, sizeof d);
    d.id = id; d.webhook_id = hook; d.attempts = attempts;
    snprintf(d.last_reason, sizeof d.last_reason, "%s", reason);
    d.url = url; d.event_id = (char *)"Ev01"; d.payload = (char *)payload;
    if (ocd_factor_seal(KEY, hook, secret, d.sealed) == 0) d.sealed_len = OCD_TOTP_SEALED_LEN;
    return d;
}

/* Deliveries: signed with the secret opened from its seal, retries marked,
 * each outcome with the reason the convention names. */
static void test_deliveries(void) {
    static receiver rx;
    char url[96];
    const int modes[] = { RX_OK, RX_FAIL, RX_NO_RETRY };
    rx_start(&rx, modes, 3, url, sizeof url);
    ocd_webhooks_out *o = ocd_webhooks_out_new(KEY, NULL, held_clock, NULL);
    CHECK(o != NULL);
    if (!o) return;
    uint8_t secret[OCD_OUTWH_SECRET_LEN];
    memset(secret, 0x3c, sizeof secret);
    char text[2 * OCD_OUTWH_SECRET_LEN + 1];
    ocd_owh_secret_text(secret, text);
    const char *payload = "{\"type\":\"event_callback\",\"event_id\":\"Ev01\"}";

    ocd_outwh_due d = due_for(41, 5, 0, "", url, payload, secret);
    ocd_webhooks_out_deliver(o, &d);
    ocd_owh_result r;
    CHECK(next_result(o, &r) && r.delivery == 41 && r.ok == 1);
    d = due_for(42, 5, 2, "http_timeout", url, payload, secret);
    ocd_webhooks_out_deliver(o, &d);
    CHECK(next_result(o, &r) && r.delivery == 42 && r.ok == 0 && strcmp(r.reason, "http_error") == 0);
    /* Failed, saying X-Slack-No-Retry: the writer drops it. */
    d = due_for(46, 5, 0, "", url, payload, secret);
    ocd_webhooks_out_deliver(o, &d);
    CHECK(next_result(o, &r) && r.delivery == 46 && r.ok == 0 && strcmp(r.reason, OCD_OUTWH_NO_RETRY) == 0);
    rx_end(&rx);
    CHECK(rx.rec.seen == 3);
    CHECK(strcmp(rx.rec.body[0], payload) == 0);
    CHECK(signed_by(rx.rec.head[0], rx.rec.body[0], text));
    CHECK(strcasestr(rx.rec.head[0], "Content-Type: application/json") != NULL);   /* contract: the envelope is JSON */
    CHECK(strcasestr(rx.rec.head[0], "X-Slack-Retry-Num") == NULL);   /* a first attempt is no retry */
    char v[32];
    header_value(rx.rec.head[1], "X-Slack-Retry-Num:", v, sizeof v);
    CHECK(strcmp(v, "2") == 0);
    header_value(rx.rec.head[1], "X-Slack-Retry-Reason:", v, sizeof v);
    CHECK(strcmp(v, "http_timeout") == 0);

    /* Nobody there: connection_failed. */
    d = due_for(43, 5, 0, "", url, payload, secret);
    ocd_webhooks_out_deliver(o, &d);
    CHECK(next_result(o, &r) && r.delivery == 43 && r.ok == 0 && strcmp(r.reason, "connection_failed") == 0);
    /* A secret sealed for another webhook does not open: nothing is sent. */
    d = due_for(44, 5, 0, "", url, payload, secret);
    d.webhook_id = 6;
    ocd_webhooks_out_deliver(o, &d);
    CHECK(next_result(o, &r) && r.delivery == 44 && r.ok == 0);
    ocd_webhooks_out_stop(o);

    /* No answer in time: http_timeout. */
    o = ocd_webhooks_out_new(KEY, timeout_sender, held_clock, NULL);
    CHECK(o != NULL);
    if (!o) return;
    d = due_for(45, 5, 0, "", url, payload, secret);
    ocd_webhooks_out_deliver(o, &d);
    CHECK(next_result(o, &r) && r.delivery == 45 && r.ok == 0 && strcmp(r.reason, "http_timeout") == 0);
    ocd_webhooks_out_stop(o);
}

/* ---- the whole path: the writer's queue, the worker, the receiver ---- */

/* The writer runs inline: what the test queued is done on this thread, and the
 * first result of `type` among what it left is taken. */
static ocd_dbres *wait_type(ocd_dbwriter *w, int type) {
    ocd_dbwriter_seam_run(w);
    ocd_dbres *r;
    while ((r = ocd_dbwriter_next_result(w)) != NULL) {
        if (r->type == type) return r;
        ocd_dbres_free(r);
    }
    return NULL;
}

/* Take what is due and hand it to the worker, as the net loop does; then hand
 * the outcomes back. How many were delivered. */
static size_t pass(ocd_dbwriter *w, ocd_webhooks_out *o, ocd_owh_result *last) {
    ocd_dbwriter_submit(w, ocd_job_new(OCD_JOB_OUTWH_TAKE, 0));
    ocd_dbres *r = wait_type(w, OCD_RES_OUTWH_DUE);
    size_t n = r ? r->n_owh_due : 0;
    for (size_t i = 0; i < n; i++) ocd_webhooks_out_deliver(o, &r->owh_due[i]);
    ocd_dbres_free(r);
    for (size_t i = 0; i < n; i++) {
        ocd_owh_result res;
        if (!next_result(o, &res)) break;
        if (last) *last = res;
        ocd_job *j = ocd_job_new(OCD_JOB_OUTWH_DONE, 0);
        j->owh_delivery = res.delivery;
        j->owh_app = (uint8_t)res.app;
        j->owh_ok = (uint8_t)res.ok;
        j->owh_reason = strdup(res.reason);
        ocd_dbwriter_submit(w, j);
        ocd_dbres_free(wait_type(w, OCD_RES_OUTWH_DONE));
    }
    return n;
}

static void sql_on(const char *path, const char *sql) {
    sqlite3 *db = NULL;
    CHECK(sqlite3_open(path, &db) == SQLITE_OK && sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
}

/* A message of `own`'s in `ch`: its id. */
static uint64_t say(ocd_dbwriter *w, uint64_t own, uint64_t ch, const char *text, uint8_t idem) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 3);
    j->user_id = own; j->channel_id = ch;
    memset(j->idem, idem, OCD_IDEM_LEN);
    ocd_job_set_body(j, text, strlen(text));
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_type(w, OCD_RES_SEND_OK);
    uint64_t id = r ? r->message_id : 0;
    ocd_dbres_free(r);
    return id;
}

/* Events to apps (docs/details/APPS.md §5): what an app subscribed to and holds
 * the scope for, from where its bot is; in the webhooks' envelope, with its
 * api_app_id and its bot in authorizations[], signed with its own secret and
 * retried as a webhook's delivery is. app_mention to the app named,
 * app_home_opened when its Home is opened. Not to one without the scope, nor
 * from where its bot is not, nor over HTTP to one on a socket. */
static void app_events_slack(void);

static void test_app_events(void) {
    char dir[256], path[300];
    CHECK(oc_test_mkdtemp("app-events", dir, sizeof dir) == 0);
    oc_test_path(path, sizeof path, dir, "w.db");
    ocd_dbwriter *w = ocd_dbwriter_seam_start_inline(path);
    CHECK(w != NULL);
    if (!w) return;
    ocd_dbwriter_seam_set_pw_mem(w, 2048);
    ocd_dbwriter_set_factor_key(w, KEY);
    uint64_t own = ocd_dbwriter_register_local(w, "app-own", "pw-own-1", OCW_ROLE_OWNER, 2048);
    uint64_t chs[2] = { 0, 0 };
    for (int k = 0; k < 2; k++) {
        ocd_job *j = ocd_job_new(OCD_JOB_CREATE_CHANNEL, 1);
        j->user_id = own; j->ch_is_public = 1; j->ch_name = strdup(k ? "elsewhere" : "standups");
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_type(w, OCD_RES_CHANNEL_INFO);
        chs[k] = r ? r->channel_id : 0;
        ocd_dbres_free(r);
    }
    /* Three apps: one that hears and may; one that hears and may not; one on a socket. */
    char sql[2048];
    snprintf(sql, sizeof sql,
        "INSERT INTO users(id,subject,display_name,role,disabled,created_at_ms,kind) VALUES"
        " (900,'bot:standup:01','Standup','member',0,1,'bot'),(901,'bot:quiet:02','Quiet','member',0,1,'bot'),"
        " (902,'bot:sock:03','Sock','member',0,1,'bot');"
        "INSERT INTO app_installs(id,app_key,bot_user_id,type,name,version,manifest,scopes,package_digest,signer,signing_secret,"
        "  installed_by,installed_via,installed_at_ms,updated_at_ms,events,delivery,events_url) VALUES"
        " (1,'standup',900,'external','Standup','1.0.0','{}','channels:history reactions:read app_mentions:read',x'00','k',"
        "   zeroblob(32),%llu,'upload',1,1,'message reaction_added app_mention app_home_opened','http','https://receiver.test/events'),"
        " (2,'quiet',901,'external','Quiet','1.0.0','{}','',x'00','k',zeroblob(32),%llu,'upload',1,1,'message','http','https://receiver.test/events'),"
        " (3,'sock',902,'external','Sock','1.0.0','{}','channels:history',x'00','k',zeroblob(32),%llu,'upload',1,1,'message','socket','');"
        "UPDATE app_installs SET signing_secret=x'%s' WHERE id=1;"
        "INSERT INTO channel_members(channel_id,user_id,joined_at_ms) VALUES (%llu,900,1),(%llu,901,1),(%llu,902,1);",
        (unsigned long long)own, (unsigned long long)own, (unsigned long long)own,
        "3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c",
        (unsigned long long)chs[0], (unsigned long long)chs[0], (unsigned long long)chs[0]);
    sql_on(path, sql);
    static const char SECRET[] = "3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c";

    static receiver rx;
    char url[96];
    const int modes[] = { RX_FAIL, RX_OK, RX_OK, RX_OK, RX_OK, RX_OK };
    rx_start(&rx, modes, 6, url, sizeof url);
    ocd_webhooks_out *o = ocd_webhooks_out_new(KEY, NULL, held_clock, NULL);
    CHECK(o != NULL);
    if (!o) { ocd_dbwriter_stop(w); return; }
    ocd_owh_result res;

    /* Where its bot is: to the app that may hear it, failing, then retried. */
    CHECK(say(w, own, chs[0], "standup at ten", 0x61) != 0);
    CHECK(pass(w, o, &res) == 1 && res.app && !res.ok);
    clock_ahead(120000u);
    CHECK(pass(w, o, &res) == 1 && res.app && res.ok);
    CHECK(pass(w, o, NULL) == 0);
    /* Where it is not: nothing. */
    CHECK(say(w, own, chs[1], "not here", 0x62) != 0);
    CHECK(pass(w, o, NULL) == 0);
    /* Its bot named: the message, and app_mention. */
    char text[64];
    snprintf(text, sizeof text, "<@U900> what's up");
    CHECK(say(w, own, chs[0], text, 0x63) != 0);
    CHECK(pass(w, o, NULL) == 2);
    /* Its Home opened. */
    ocd_job *j = ocd_job_new(OCD_JOB_APP_HOME_OPENED, 4);
    j->user_id = own; j->target_user_id = 900; j->app_text = strdup("home");
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_type(w, OCD_RES_OK));
    j = ocd_job_new(OCD_JOB_APP_HOME_OPENED, 4);
    j->user_id = own; j->target_user_id = 901; j->app_text = strdup("home");   /* not subscribed */
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_type(w, OCD_RES_OK));
    CHECK(pass(w, o, NULL) == 1);
    ocd_webhooks_out_stop(o);
    rx_end(&rx);

    CHECK(rx.rec.seen == 5);
    char want[160];
    for (int i = 0; i < 5; i++) {
        CHECK(signed_by(rx.rec.head[i], rx.rec.body[i], SECRET));
        CHECK(strstr(rx.rec.body[i], "\"type\":\"event_callback\"") && strstr(rx.rec.body[i], "\"api_app_id\":\"A1\"") &&
              strstr(rx.rec.body[i], "\"authorizations\":[{\"enterprise_id\":null,") &&
              strstr(rx.rec.body[i], "\"user_id\":\"U900\",\"is_bot\":true"));
    }
    snprintf(want, sizeof want, "\"channel\":\"C%llu\",\"channel_type\":\"channel\"", (unsigned long long)chs[0]);
    CHECK(strstr(rx.rec.body[0], "\"type\":\"message\"") && strstr(rx.rec.body[0], want) && strstr(rx.rec.body[0], "standup at ten"));
    char v[32];
    header_value(rx.rec.head[1], "X-Slack-Retry-Num:", v, sizeof v);
    CHECK(strcmp(v, "1") == 0 && strcmp(rx.rec.body[0], rx.rec.body[1]) == 0);
    int mention = strstr(rx.rec.body[2], "\"type\":\"app_mention\"") ? 2 : 3;
    CHECK(strstr(rx.rec.body[mention], "\"type\":\"app_mention\"") && strstr(rx.rec.body[mention], "\"text\":\"<@U900> what's up\""));
    CHECK(strstr(rx.rec.body[5 - mention], "\"type\":\"message\"") != NULL);
    CHECK(strstr(rx.rec.body[4], "\"type\":\"app_home_opened\"") && strstr(rx.rec.body[4], "\"tab\":\"home\""));
    for (int i = 0; i < 5; i++) CHECK(strstr(rx.rec.body[i], "elsewhere") == NULL && strstr(rx.rec.body[i], "not here") == NULL);
    /* The socket app's wait for its socket; the quiet one has none. */
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    CHECK(sqlite3_open(path, &db) == SQLITE_OK &&
          sqlite3_prepare_v2(db, "SELECT SUM(install_id=3), SUM(install_id=2), SUM(install_id=1) FROM app_deliveries;", -1, &st, NULL) == SQLITE_OK &&
          sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 2 && sqlite3_column_int(st, 1) == 0 && sqlite3_column_int(st, 2) == 0);
    sqlite3_finalize(st);
    /* A bot's post under another name and icon (APPS.md §7.3): the message
     * event carries both, as Slack's does; a person's carries neither. */
    j = ocd_job_new(OCD_JOB_SEND, 3);
    j->user_id = 901; j->channel_id = chs[0];
    memset(j->idem, 0x64, OCD_IDEM_LEN);
    ocd_job_set_body(j, "deploy done", 11);
    j->author_name = strdup("Ops Bot");
    j->author_icon = strdup(":fire:");
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_type(w, OCD_RES_SEND_OK));
    CHECK(sqlite3_prepare_v2(db, "SELECT payload FROM app_deliveries WHERE install_id=3 ORDER BY id;", -1, &st, NULL) == SQLITE_OK);
    int dressed = 0, plain = 0;
    while (st && sqlite3_step(st) == SQLITE_ROW) {
        const char *pl = (const char *)sqlite3_column_text(st, 0);
        if (strstr(pl, "deploy done"))
            dressed = strstr(pl, "\"subtype\":\"bot_message\"") && strstr(pl, "\"username\":\"Ops Bot\"") &&
                      strstr(pl, "\"icons\":{\"emoji\":\":fire:\"}");
        else if (strstr(pl, "standup at ten")) plain = !strstr(pl, "\"username\"") && !strstr(pl, "\"icons\"");
    }
    sqlite3_finalize(st);
    CHECK(dressed && plain);
    sqlite3_close(db);

    ocd_dbwriter_stop(w);
    clock_ahead(0);
    oc_test_rmtree(dir);
    app_events_slack();
}

/* How many rows of `table` matching `cond` carry `needle` in their payload. */
static int carried(const char *path, const char *table, const char *cond, const char *needle) {
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    char sql[256];
    snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM %s WHERE %s AND instr(payload, ?1) > 0;", table, cond);
    int n = -1;
    if (sqlite3_open(path, &db) == SQLITE_OK && sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, needle, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    return n;
}

/* Run `j` and drop whatever it answered. */
static void run_job(ocd_dbwriter *w, ocd_job *j) {
    ocd_dbwriter_submit(w, j);
    ocd_dbwriter_seam_run(w);
    ocd_dbres *r;
    while ((r = ocd_dbwriter_next_result(w)) != NULL) ocd_dbres_free(r);
}

static void chup(ocd_dbwriter *w, uint64_t who, uint64_t ch, uint8_t op, const char *v) {
    ocd_job *j = ocd_job_new(OCD_JOB_UPDATE_CHANNEL, 5);
    j->user_id = who; j->channel_id = ch; j->chup_op = op; j->ch_name = strdup(v);
    run_job(w, j);
}

/* Slack's other events to apps and webhooks (APPS.md §5.1, WEBHOOKS.md §2):
 * file_shared and the file_share message; the joins, leaves, topic, purpose,
 * name and pin messages, under `message`; the user groups' events,
 * workspace-wide. To an app that holds the scope and whose bot is there, and a
 * webhook set up for them; not to one without the scope, nor from a channel
 * the bot is not in, nor from an encrypted one. Read from the queues. */
static void app_events_slack(void) {
    char dir[256], path[300];
    CHECK(oc_test_mkdtemp("app-events-slack", dir, sizeof dir) == 0);
    oc_test_path(path, sizeof path, dir, "w.db");
    ocd_dbwriter *w = ocd_dbwriter_seam_start_inline(path);
    CHECK(w != NULL);
    if (!w) return;
    ocd_dbwriter_seam_set_pw_mem(w, 2048);
    ocd_dbwriter_set_factor_key(w, KEY);
    uint64_t own = ocd_dbwriter_register_local(w, "slack-own", "pw-own-1", OCW_ROLE_OWNER, 2048);
    uint64_t bob = ocd_dbwriter_register_local(w, "slack-bob", "pw-bob-1", OCW_ROLE_MEMBER, 2048);
    static const char *const NAMES[3] = { "standups", "elsewhere", "sealed" };
    uint64_t chs[3] = { 0, 0, 0 };
    for (int k = 0; k < 3; k++) {
        ocd_job *j = ocd_job_new(OCD_JOB_CREATE_CHANNEL, 1);
        j->user_id = own; j->ch_is_public = 1; j->ch_name = strdup(NAMES[k]);
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_type(w, OCD_RES_CHANNEL_INFO);
        chs[k] = r ? r->channel_id : 0;
        ocd_dbres_free(r);
    }
    /* One app with the scopes; one subscribed without them. Both bots in
     * #standups and the sealed one; neither in #elsewhere. */
    char sql[2048];
    snprintf(sql, sizeof sql,
        "INSERT INTO users(id,subject,display_name,role,disabled,created_at_ms,kind) VALUES"
        " (900,'bot:standup:01','Standup','member',0,1,'bot'),(901,'bot:quiet:02','Quiet','member',0,1,'bot');"
        "INSERT INTO app_installs(id,app_key,bot_user_id,type,name,version,manifest,scopes,package_digest,signer,signing_secret,"
        "  installed_by,installed_via,installed_at_ms,updated_at_ms,events,delivery,events_url) VALUES"
        " (1,'standup',900,'external','Standup','1.0.0','{}','channels:history files:read usergroups:read',x'00','k',"
        "   zeroblob(32),%llu,'upload',1,1,'message file_shared subteam_created subteam_updated subteam_members_changed"
        " subteam_self_added subteam_self_removed','http','https://receiver.test/events'),"
        " (2,'quiet',901,'external','Quiet','1.0.0','{}','',x'00','k',zeroblob(32),%llu,'upload',1,1,"
        "   'message file_shared subteam_created subteam_updated subteam_members_changed','http','https://receiver.test/events');"
        "INSERT INTO channel_members(channel_id,user_id,joined_at_ms) VALUES (%llu,900,1),(%llu,901,1),(%llu,900,1);"
        "INSERT INTO attachments(id,channel_id,message_id,uploader_id,storage_key,filename,mime,size,sha256,created_at_ms)"
        " VALUES (700,%llu,NULL,%llu,'k700','notes.txt','text/plain',42,x'01',1),"
        "        (701,%llu,NULL,%llu,'k701','away.txt','text/plain',7,x'01',1);",
        (unsigned long long)own, (unsigned long long)own,
        (unsigned long long)chs[0], (unsigned long long)chs[0], (unsigned long long)chs[2],
        (unsigned long long)chs[0], (unsigned long long)own, (unsigned long long)chs[1], (unsigned long long)own);
    sql_on(path, sql);
    /* A webhook set up for them, from #standups. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_OUTWH_CREATE, 6);
        j->user_id = own;
        j->owh_url = strdup("https://hooks.example/in");
        j->owh_events = strdup("subteam_members_changed subteam_updated subteam_created file_shared message");
        j->owh_n_channels = 1;
        j->owh_channels[0] = chs[0];
        j->owh_verified = 1;
        memset(j->owh_secret, 0x5a, OCD_OUTWH_SECRET_LEN);
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_type(w, OCD_RES_OUTWH_SECRET);
        CHECK(r != NULL);
        ocd_dbres_free(r);
    }
    sql_on(path, "UPDATE channels SET e2e=1 WHERE name='sealed';");
    const char *A1 = "install_id=1", *A2 = "install_id=2", *WH = "webhook_id>0";
    char want[256];

    /* A file shared in #standups: file_shared, and the message as file_share. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_SEND, 3);
        j->user_id = own; j->channel_id = chs[0];
        memset(j->idem, 0x71, OCD_IDEM_LEN);
        ocd_job_set_body(j, "the notes", 9);
        j->attach_ids[0] = 700; j->n_attach = 1;
        run_job(w, j);
        j = ocd_job_new(OCD_JOB_SEND, 3);   /* and one in #elsewhere */
        j->user_id = own; j->channel_id = chs[1];
        memset(j->idem, 0x72, OCD_IDEM_LEN);
        ocd_job_set_body(j, "away notes", 10);
        j->attach_ids[0] = 701; j->n_attach = 1;
        run_job(w, j);
    }
    snprintf(want, sizeof want, "{\"type\":\"file_shared\",\"channel_id\":\"C%llu\",\"file_id\":\"F700\",\"user_id\":\"U%llu\","
             "\"file\":{\"id\":\"F700\"},\"event_ts\":\"", (unsigned long long)chs[0], (unsigned long long)own);
    CHECK(carried(path, "app_deliveries", A1, want) == 1 && carried(path, "webhook_deliveries", WH, want) == 1);
    CHECK(carried(path, "app_deliveries", A2, "\"file_shared\"") == 0);   /* no files:read */
    CHECK(carried(path, "app_deliveries", A1, "\"subtype\":\"file_share\"") == 1 &&
          carried(path, "app_deliveries", A1, "\"files\":[{\"id\":\"F700\",\"name\":\"notes.txt\",\"title\":\"notes.txt\","
                                               "\"mimetype\":\"text/plain\",\"size\":42,") == 1 &&
          carried(path, "app_deliveries", A1, "\"upload\":true") == 1);
    CHECK(carried(path, "app_deliveries", "1=1", "F701") == 0 && carried(path, "webhook_deliveries", "1=1", "F701") == 0);

    /* Bob joins and leaves: channel_join and channel_leave. */
    {
        ocd_job *j = ocd_job_new(OCD_JOB_INVITE_CHANNEL, 7);
        j->user_id = own; j->channel_id = chs[0]; j->target_user_id = bob;
        run_job(w, j);
        j = ocd_job_new(OCD_JOB_LEAVE_CHANNEL, 8);
        j->user_id = bob; j->channel_id = chs[0];
        run_job(w, j);
    }
    for (int k = 0; k < 2; k++) {
        snprintf(want, sizeof want, "{\"type\":\"message\",\"subtype\":\"%s\",\"user\":\"U%llu\",\"text\":\"<@U%llu> has %s the channel\"",
                 k ? "channel_leave" : "channel_join", (unsigned long long)bob, (unsigned long long)bob, k ? "left" : "joined");
        CHECK(carried(path, "app_deliveries", A1, want) == 1 && carried(path, "webhook_deliveries", WH, want) == 1);
        CHECK(carried(path, "app_deliveries", A2, want) == 0);   /* no channels:history */
    }
    snprintf(want, sizeof want, "\"channel\":\"C%llu\",\"channel_type\":\"channel\"", (unsigned long long)chs[0]);
    CHECK(carried(path, "app_deliveries", A1, "\"subtype\":\"channel_join\"") == 1 && carried(path, "app_deliveries", A1, want) >= 3);

    /* The topic, the purpose and the name. */
    chup(w, own, chs[0], OCW_CHUP_TOPIC, "Daily at \"ten\"");
    chup(w, own, chs[0], OCW_CHUP_DESCRIPTION, "Where we say what we did");
    chup(w, own, chs[0], OCW_CHUP_TOPIC, "");
    chup(w, own, chs[0], OCW_CHUP_RENAME, "daily");
    snprintf(want, sizeof want, "\"subtype\":\"channel_topic\",\"user\":\"U%llu\",\"text\":\"<@U%llu> set the channel topic: "
             "Daily at \\\"ten\\\"\",\"topic\":\"Daily at \\\"ten\\\"\"", (unsigned long long)own, (unsigned long long)own);
    CHECK(carried(path, "app_deliveries", A1, want) == 1 && carried(path, "webhook_deliveries", WH, want) == 1);
    snprintf(want, sizeof want, "\"text\":\"<@U%llu> cleared the channel topic\",\"topic\":\"\"", (unsigned long long)own);
    CHECK(carried(path, "app_deliveries", A1, want) == 1);
    snprintf(want, sizeof want, "\"subtype\":\"channel_purpose\",\"user\":\"U%llu\",\"text\":\"<@U%llu> set the channel purpose: "
             "Where we say what we did\",\"purpose\":\"Where we say what we did\"", (unsigned long long)own, (unsigned long long)own);
    CHECK(carried(path, "app_deliveries", A1, want) == 1 && carried(path, "webhook_deliveries", WH, want) == 1);
    snprintf(want, sizeof want, "\"subtype\":\"channel_name\",\"user\":\"U%llu\",\"text\":\"<@U%llu> has renamed the channel from "
             "\\\"standups\\\" to \\\"daily\\\"\",\"old_name\":\"standups\",\"name\":\"daily\"",
             (unsigned long long)own, (unsigned long long)own);
    CHECK(carried(path, "app_deliveries", A1, want) == 1 && carried(path, "webhook_deliveries", WH, want) == 1);

    /* A message pinned: pinned_item, with the message as its item. */
    uint64_t mid = say(w, own, chs[0], "pin me", 0x73);
    CHECK(mid != 0);
    {
        ocd_job *j = ocd_job_new(OCD_JOB_PIN, 9);
        j->user_id = own; j->channel_id = chs[0]; j->message_id = mid; j->pin_op = OCW_PIN_ADD;
        run_job(w, j);
    }
    snprintf(want, sizeof want, "\"subtype\":\"pinned_item\",\"user\":\"U%llu\",\"text\":\"<@U%llu> pinned a message to this channel.\","
             "\"item_type\":\"C\",\"item\":{\"type\":\"message\",\"user\":\"U%llu\",\"ts\":\"",
             (unsigned long long)own, (unsigned long long)own, (unsigned long long)own);
    CHECK(carried(path, "app_deliveries", A1, want) == 1 && carried(path, "webhook_deliveries", WH, want) == 1);

    /* Where the bot is not, and where it is but the channel is encrypted: nothing. */
    chup(w, own, chs[1], OCW_CHUP_TOPIC, "Not heard");
    chup(w, own, chs[2], OCW_CHUP_TOPIC, "Sealed away");
    CHECK(carried(path, "app_deliveries", "1=1", "Not heard") == 0 && carried(path, "app_deliveries", "1=1", "Sealed away") == 0 &&
          carried(path, "webhook_deliveries", "1=1", "Not heard") == 0 && carried(path, "webhook_deliveries", "1=1", "Sealed away") == 0);

    /* A user group made, changed, and its people: workspace-wide. */
    uint64_t gid = 0;
    {
        ocd_job *j = ocd_job_new(OCD_JOB_CREATE_GROUP, 10);
        j->user_id = own; j->grp_handle = strdup("oncall"); j->grp_name = strdup("On call"); j->grp_desc = strdup("Who answers");
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = wait_type(w, OCD_RES_GROUP_CHANGED);
        gid = r && r->n_groups ? r->groups[0].id : 0;
        ocd_dbres_free(r);
        CHECK(gid != 0);
        j = ocd_job_new(OCD_JOB_UPDATE_GROUP, 11);
        j->user_id = own; j->group_id = gid;
        j->grp_handle = strdup("oncall"); j->grp_name = strdup("On call now"); j->grp_desc = strdup("Who answers");
        run_job(w, j);
        j = ocd_job_new(OCD_JOB_GROUP_ADD_MEMBERS, 12);
        j->user_id = own; j->group_id = gid;
        j->grp_uids = malloc(2 * sizeof *j->grp_uids);
        j->grp_uids[0] = bob; j->grp_uids[1] = own; j->n_grp_uids = 2;
        run_job(w, j);
        j = ocd_job_new(OCD_JOB_GROUP_REMOVE_MEMBERS, 13);
        j->user_id = own; j->group_id = gid;
        j->grp_uids = malloc(sizeof *j->grp_uids);
        j->grp_uids[0] = bob; j->n_grp_uids = 1;
        run_job(w, j);
    }
    snprintf(want, sizeof want, "{\"type\":\"subteam_created\",\"subteam\":{\"id\":\"S%llu\",\"team_id\":", (unsigned long long)gid);
    CHECK(carried(path, "app_deliveries", A1, want) == 1 && carried(path, "webhook_deliveries", WH, want) == 1);
    CHECK(carried(path, "app_deliveries", A1, "\"is_usergroup\":true,\"name\":\"On call\",\"description\":\"Who answers\",\"handle\":\"oncall\"") == 1);
    snprintf(want, sizeof want, "{\"type\":\"subteam_updated\",\"subteam\":{\"id\":\"S%llu\",", (unsigned long long)gid);
    CHECK(carried(path, "app_deliveries", A1, want) == 1 && carried(path, "webhook_deliveries", WH, want) == 1 &&
          carried(path, "app_deliveries", A1, "\"name\":\"On call now\"") == 1);
    snprintf(want, sizeof want, "{\"type\":\"subteam_members_changed\",\"subteam_id\":\"S%llu\",", (unsigned long long)gid);
    CHECK(carried(path, "app_deliveries", A1, want) == 2 && carried(path, "webhook_deliveries", WH, want) == 2);
    snprintf(want, sizeof want, "\"added_users\":[\"U%llu\",\"U%llu\"],\"added_users_count\":\"2\",\"removed_users\":[],"
             "\"removed_users_count\":\"0\"", (unsigned long long)bob, (unsigned long long)own);   /* in the order given */
    CHECK(carried(path, "app_deliveries", A1, want) == 1);
    snprintf(want, sizeof want, "\"added_users\":[],\"added_users_count\":\"0\",\"removed_users\":[\"U%llu\"],\"removed_users_count\":\"1\"",
             (unsigned long long)bob);
    CHECK(carried(path, "app_deliveries", A1, want) == 1);
    CHECK(carried(path, "app_deliveries", A2, "\"subteam_") == 0);   /* no usergroups:read */
    /* A bot is never in a group, so neither app is told it was added to one. */
    CHECK(carried(path, "app_deliveries", "1=1", "subteam_self_") == 0);

    ocd_dbwriter_stop(w);
    oc_test_rmtree(dir);
}

static void test_path(void) {
    char dir[256], path[300];
    CHECK(oc_test_mkdtemp("webhooks-out", dir, sizeof dir) == 0);
    oc_test_path(path, sizeof path, dir, "w.db");
    ocd_dbwriter *w = ocd_dbwriter_seam_start_inline(path);
    CHECK(w != NULL);
    if (!w) return;
    ocd_dbwriter_seam_set_pw_mem(w, 2048);
    ocd_dbwriter_set_factor_key(w, KEY);
    uint64_t own = ocd_dbwriter_register_local(w, "path-own", "pw-own-1", OCW_ROLE_OWNER, 2048);
    CHECK(own != 0);
    ocd_job *j = ocd_job_new(OCD_JOB_CREATE_CHANNEL, 1);
    j->user_id = own; j->ch_is_public = 1; j->ch_name = strdup("path-hooks");
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_type(w, OCD_RES_CHANNEL_INFO);
    uint64_t ch = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(ch != 0);

    static receiver rx;
    char url[96];
    /* The check; a first attempt and two retries failing; the third retry
     * answered; then, a day on, one more failure. */
    const int modes[] = { RX_ECHO, RX_FAIL, RX_FAIL, RX_FAIL, RX_OK, RX_FAIL, RX_FAIL };
    rx_start(&rx, modes, 7, url, sizeof url);
    ocd_webhooks_out *o = ocd_webhooks_out_new(KEY, NULL, held_clock, NULL);
    CHECK(o != NULL);
    if (!o) { ocd_dbwriter_stop(w); return; }

    /* Created as the net loop does: checked by the writer, then the endpoint,
     * then saved. */
    j = ocd_job_new(OCD_JOB_OUTWH_CREATE, 2);
    j->user_id = own; j->owh_url = strdup("https://receiver.test/events"); j->owh_events = strdup("message");
    j->owh_n_channels = 1; j->owh_channels[0] = ch;
    ocd_dbwriter_submit(w, j);
    r = wait_type(w, OCD_RES_OUTWH_CHECK);
    CHECK(r != NULL);
    uint8_t secret[OCD_OUTWH_SECRET_LEN] = { 0 };
    if (r) memcpy(secret, r->owh_secret, sizeof secret);
    ocd_dbres_free(r);
    ocd_webhooks_out_check(o, 9, url, secret);
    ocd_owh_result res;
    CHECK(next_result(o, &res) && res.check_tag == 9 && res.ok == 1);
    j = ocd_job_new(OCD_JOB_OUTWH_CREATE, 2);
    j->user_id = own; j->owh_url = strdup("https://receiver.test/events"); j->owh_events = strdup("message");
    j->owh_n_channels = 1; j->owh_channels[0] = ch; j->owh_verified = 1;
    memcpy(j->owh_secret, secret, sizeof secret);
    ocd_dbwriter_submit(w, j);
    r = wait_type(w, OCD_RES_OUTWH_SECRET);
    uint64_t hook = r ? r->message_id : 0;
    ocd_dbres_free(r);
    CHECK(hook != 0);

    /* A message: queued, delivered, failing, retried, then answered. */
    j = ocd_job_new(OCD_JOB_SEND, 3);
    j->user_id = own; j->channel_id = ch;
    memset(j->idem, 0x51, OCD_IDEM_LEN);
    ocd_job_set_body(j, "ship it", 7);
    ocd_dbwriter_submit(w, j);
    r = wait_type(w, OCD_RES_SEND_OK);
    uint64_t sent_id = r ? r->message_id : 0, sent_at = r ? r->server_time : 0;
    ocd_dbres_free(r);
    CHECK(pass(w, o, &res) == 1 && !res.ok);
    for (int a = 1; a <= 3; a++) {
        clock_ahead((uint64_t)a * 120000u);
        CHECK(pass(w, o, &res) == 1 && res.ok == (a == 3));
    }
    CHECK(pass(w, o, NULL) == 0);                           /* done: nothing more due */

    /* Another, failing for a day: the webhook is turned off. */
    j = ocd_job_new(OCD_JOB_SEND, 3);
    j->user_id = own; j->channel_id = ch;
    memset(j->idem, 0x52, OCD_IDEM_LEN);
    ocd_job_set_body(j, "again", 5);
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_type(w, OCD_RES_SEND_OK));
    CHECK(pass(w, o, &res) == 1 && !res.ok);
    clock_ahead(OCD_OUTWH_DISABLE_MS + 600000u);
    ocd_dbwriter_submit(w, ocd_job_new(OCD_JOB_OUTWH_TAKE, 0));
    r = wait_type(w, OCD_RES_OUTWH_DUE);
    CHECK(r && r->n_owh_due == 1);
    if (r && r->n_owh_due == 1) ocd_webhooks_out_deliver(o, &r->owh_due[0]);
    ocd_dbres_free(r);
    CHECK(next_result(o, &res) && !res.ok);
    j = ocd_job_new(OCD_JOB_OUTWH_DONE, 0);
    j->owh_delivery = res.delivery; j->owh_reason = strdup(res.reason);
    ocd_dbwriter_submit(w, j);
    r = wait_type(w, OCD_RES_OUTWH_DONE);
    CHECK(r && r->owh_disabled == 1);
    ocd_dbres_free(r);
    CHECK(pass(w, o, NULL) == 0);                           /* off: nothing is taken */

    ocd_webhooks_out_stop(o);
    rx_end(&rx);
    CHECK(rx.rec.seen == 7);
    char text[2 * OCD_OUTWH_SECRET_LEN + 1];
    ocd_owh_secret_text(secret, text);
    char v[32];
    for (int i = 1; i < 7; i++) CHECK(signed_by(rx.rec.head[i], rx.rec.body[i], text));
    CHECK(strcasestr(rx.rec.head[1], "X-Slack-Retry-Num") == NULL);
    header_value(rx.rec.head[2], "X-Slack-Retry-Num:", v, sizeof v);
    CHECK(strcmp(v, "1") == 0);
    header_value(rx.rec.head[4], "X-Slack-Retry-Num:", v, sizeof v);
    CHECK(strcmp(v, "3") == 0);
    header_value(rx.rec.head[4], "X-Slack-Retry-Reason:", v, sizeof v);
    CHECK(strcmp(v, "http_error") == 0);
    /* The same event each time it was tried. */
    char e1[64], e4[64];
    const char *p1 = strstr(rx.rec.body[1], "\"event_id\":\""), *p4 = strstr(rx.rec.body[4], "\"event_id\":\"");
    CHECK(p1 && p4);
    if (p1 && p4) {
        snprintf(e1, sizeof e1, "%.*s", (int)strcspn(p1 + 12, "\""), p1 + 12);
        snprintf(e4, sizeof e4, "%.*s", (int)strcspn(p4 + 12, "\""), p4 + 12);
        CHECK(strcmp(e1, e4) == 0);
    }
    CHECK(strstr(rx.rec.body[1], "\"text\":\"ship it\"") != NULL);   /* contract: the message as sent */
    /* Its ts, as delivered: the second it was posted and its id (ARCH-131),
     * which reads back as naming that message. */
    char ts[OCD_WEBAPI_TS_MAX], want[96];
    ocd_webapi_ts(ts, sent_at, sent_id);
    snprintf(want, sizeof want, "\"ts\":\"%s\"", ts);
    CHECK(sent_id != 0 && strstr(rx.rec.body[1], want) != NULL);
    uint64_t sec = 0, frac = 0;
    int digits = 0;
    CHECK(ocd_webapi_ts_parse(ts, strlen(ts), &sec, &frac, &digits) == 0 && ocd_webapi_ts_names(sec, frac, digits, sent_id, sent_at));

    ocd_dbwriter_stop(w);
    clock_ahead(0);
    oc_test_rmtree(dir);
}

/* A delivery queued before a stop is sent after the next start: the queue is
 * the database's, so a new writer and a new worker on the same file deliver
 * it, once, as the event it was queued as. */
static void test_restart(void) {
    char dir[256], path[300];
    CHECK(oc_test_mkdtemp("webhooks-restart", dir, sizeof dir) == 0);
    oc_test_path(path, sizeof path, dir, "w.db");
    ocd_dbwriter *w = ocd_dbwriter_seam_start_inline(path);
    CHECK(w != NULL);
    if (!w) return;
    ocd_dbwriter_seam_set_pw_mem(w, 2048);
    ocd_dbwriter_set_factor_key(w, KEY);
    uint64_t own = ocd_dbwriter_register_local(w, "restart-own", "pw-own-1", OCW_ROLE_OWNER, 2048);
    CHECK(own != 0);
    ocd_job *j = ocd_job_new(OCD_JOB_CREATE_CHANNEL, 1);
    j->user_id = own; j->ch_is_public = 1; j->ch_name = strdup("restart-hooks");
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = wait_type(w, OCD_RES_CHANNEL_INFO);
    uint64_t ch = r ? r->channel_id : 0;
    ocd_dbres_free(r);
    CHECK(ch != 0);

    static receiver rx;
    char url[96];
    const int modes[] = { RX_ECHO, RX_OK };   /* the check, then the one delivery */
    rx_start(&rx, modes, 2, url, sizeof url);
    ocd_webhooks_out *o = ocd_webhooks_out_new(KEY, NULL, held_clock, NULL);
    CHECK(o != NULL);
    if (!o) { ocd_dbwriter_stop(w); return; }

    j = ocd_job_new(OCD_JOB_OUTWH_CREATE, 2);
    j->user_id = own; j->owh_url = strdup("https://receiver.test/events"); j->owh_events = strdup("message");
    j->owh_n_channels = 1; j->owh_channels[0] = ch;
    ocd_dbwriter_submit(w, j);
    r = wait_type(w, OCD_RES_OUTWH_CHECK);
    CHECK(r != NULL);
    uint8_t secret[OCD_OUTWH_SECRET_LEN] = { 0 };
    if (r) memcpy(secret, r->owh_secret, sizeof secret);
    ocd_dbres_free(r);
    ocd_webhooks_out_check(o, 9, url, secret);
    ocd_owh_result res;
    CHECK(next_result(o, &res) && res.check_tag == 9 && res.ok == 1);
    j = ocd_job_new(OCD_JOB_OUTWH_CREATE, 2);
    j->user_id = own; j->owh_url = strdup("https://receiver.test/events"); j->owh_events = strdup("message");
    j->owh_n_channels = 1; j->owh_channels[0] = ch; j->owh_verified = 1;
    memcpy(j->owh_secret, secret, sizeof secret);
    ocd_dbwriter_submit(w, j);
    r = wait_type(w, OCD_RES_OUTWH_SECRET);
    uint64_t hook = r ? r->message_id : 0;
    ocd_dbres_free(r);
    CHECK(hook != 0);

    /* Queued, and the worker and the writer stopped before anything is taken. */
    j = ocd_job_new(OCD_JOB_SEND, 3);
    j->user_id = own; j->channel_id = ch;
    memset(j->idem, 0x61, OCD_IDEM_LEN);
    ocd_job_set_body(j, "before the stop", 15);
    ocd_dbwriter_submit(w, j);
    ocd_dbres_free(wait_type(w, OCD_RES_SEND_OK));
    ocd_webhooks_out_stop(o);
    ocd_dbwriter_stop(w);

    /* What the queue holds across the stop: one delivery, and its event. */
    char queued[64] = "";
    int rows = 0;
    {
        sqlite3 *db = NULL;
        sqlite3_stmt *st = NULL;
        if (sqlite3_open(path, &db) == SQLITE_OK) {
            if (sqlite3_prepare_v2(db, "SELECT event_id FROM webhook_deliveries;", -1, &st, NULL) == SQLITE_OK)
                while (sqlite3_step(st) == SQLITE_ROW) {
                    rows++;
                    snprintf(queued, sizeof queued, "%s", (const char *)sqlite3_column_text(st, 0));
                }
            sqlite3_finalize(st);
        }
        sqlite3_close(db);
    }
    CHECK(rows == 1 && queued[0]);

    /* Started again on the same file: it is taken and delivered, once. */
    w = ocd_dbwriter_seam_start_inline(path);
    CHECK(w != NULL);
    o = ocd_webhooks_out_new(KEY, NULL, held_clock, NULL);
    CHECK(o != NULL);
    if (w && o) {
        ocd_dbwriter_set_factor_key(w, KEY);
        CHECK(pass(w, o, &res) == 1 && res.ok == 1);
        CHECK(pass(w, o, NULL) == 0);                       /* delivered: nothing more due */
    }
    if (o) ocd_webhooks_out_stop(o);
    rx_end(&rx);
    CHECK(rx.rec.seen == 2);
    char text[2 * OCD_OUTWH_SECRET_LEN + 1];
    ocd_owh_secret_text(secret, text);
    CHECK(signed_by(rx.rec.head[1], rx.rec.body[1], text));
    char got[64] = "";
    const char *p = strstr(rx.rec.body[1], "\"event_id\":\"");
    CHECK(p != NULL);
    if (p) snprintf(got, sizeof got, "%.*s", (int)strcspn(p + 12, "\""), p + 12);
    CHECK(strcmp(got, queued) == 0);
    CHECK(strstr(rx.rec.body[1], "\"text\":\"before the stop\"") != NULL);   /* contract: the message as sent */

    if (w) ocd_dbwriter_stop(w);
    clock_ahead(0);
    oc_test_rmtree(dir);
}

/* A widget's verification webhook (WEB-WIDGET.md §3c): asked, signed with the
 * operator's key, at a public address only; its yes, its no, a failure and
 * nobody there each come back as the vouch's outcome. */
/* An app's command, as the worker posts it (APPS.md §6): form-encoded, signed
 * with the app's secret, the app's answer handed back; an error status and
 * silence each a failure saying which. */
static struct { int seen, mode[3], timeout[3]; char head[3][1024], body[3][512]; } g_run;
static int run_sender(void *ctx, const char *url, const char *headers, const char *body, size_t len,
                      int timeout_ms, ocd_owh_reply *out) {
    (void)ctx; (void)url;
    memset(out, 0, sizeof *out);
    int i = g_run.seen++;
    if (i >= 3) return -1;
    snprintf(g_run.head[i], sizeof g_run.head[i], "%s", headers);
    snprintf(g_run.body[i], sizeof g_run.body[i], "%.*s", (int)len, body);
    g_run.timeout[i] = timeout_ms;
    if (g_run.mode[i] < 0) { out->timed_out = 1; return -1; }
    out->status = g_run.mode[i];
    out->body = strdup("{\"text\":\"Noted\"}");
    out->body_len = out->body ? strlen(out->body) : 0;
    return 0;
}
static void test_app_run(void) {
    memset(&g_run, 0, sizeof g_run);
    g_run.mode[0] = 200; g_run.mode[1] = 500; g_run.mode[2] = -1;
    ocd_webhooks_out *o = ocd_webhooks_out_new(KEY, run_sender, held_clock, NULL);
    CHECK(o != NULL);
    if (!o) return;
    const char *secret = "3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c";
    const char *form = "token=&command=%2Fstandup&text=today";
    ocd_owh_result r;
    ocd_webhooks_out_run(o, 71, "https://receiver.test/commands", secret, form);
    CHECK(next_result(o, &r) && r.run && r.check_tag == 71 && r.ok && r.body && !strcmp(r.body, "{\"text\":\"Noted\"}"));
    free(r.body);
    CHECK(strstr(g_run.head[0], "Content-Type: application/x-www-form-urlencoded") && !strcmp(g_run.body[0], form) &&
          signed_by(g_run.head[0], g_run.body[0], secret) && g_run.timeout[0] == OCD_OUTWH_TIMEOUT_MS);
    ocd_webhooks_out_run(o, 72, "https://receiver.test/commands", secret, form);
    CHECK(next_result(o, &r) && r.run && r.check_tag == 72 && !r.ok && !strcmp(r.reason, "http_error"));
    free(r.body);
    ocd_webhooks_out_run(o, 73, "https://receiver.test/commands", secret, form);
    CHECK(next_result(o, &r) && r.run && r.check_tag == 73 && !r.ok && !strcmp(r.reason, "http_timeout") && r.body == NULL);
    CHECK(g_run.seen == 3 && ocd_webhooks_out_pending(o) == 0);
    ocd_webhooks_out_stop(o);
}

static void test_vouch(void) {
    char cfgerr[160];
    const char *was = getenv("OPENCHIME_MODE");
    char mode_was[32];
    snprintf(mode_was, sizeof mode_was, "%s", was ? was : "");
    setenv("OPENCHIME_MODE", "development", 1);
    setenv("OPENCHIME_DEV_HARNESS_RESOLVE", "verify.test=93.184.216.34,inside.test=10.1.2.3", 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    receiver rx;
    char unused[96];
    const int modes[] = { RX_YES, RX_NO, RX_FAIL, RX_NONE };
    rx_start(&rx, modes, 4, unused, sizeof unused);
    ocd_webhooks_out *o = ocd_webhooks_out_new(KEY, NULL, held_clock, NULL);
    CHECK(o != NULL);
    if (o) {
        const char *secret = "a-verify-secret-of-some-length";
        const char *body = "{\"type\":\"widget_visitor\",\"visitor\":\"U9\",\"name\":\"Dana Lee\",\"email\":\"\",\"origin\":\"https://shop.test\"}";
        const int want[] = { 1, 0, 0, 0 };
        for (int i = 0; i < 4; i++) {
            ocd_webhooks_out_vouch(o, 900u + (uint64_t)i, "https://verify.test/visitors", secret, body);
            ocd_owh_result r;
            CHECK(next_result(o, &r) && r.vouch && r.check_tag == 900u + (uint64_t)i && r.ok == want[i] && r.delivery == 0);
        }
        CHECK(rx.rec.seen == 4);
        CHECK(strstr(rx.rec.head[0], "POST /visitors ") && signed_by(rx.rec.head[0], rx.rec.body[0], secret) && !strcmp(rx.rec.body[0], body));
        CHECK(!signed_by(rx.rec.head[0], rx.rec.body[0], "another-secret-entirely"));
        /* A private address, or one given as an address, is not asked at all. */
        const char *inside[] = { "https://inside.test/visitors", "https://127.0.0.1/visitors", "https://10.0.0.8/visitors", "https://nowhere.test/visitors" };
        for (int i = 0; i < 4; i++) {
            ocd_webhooks_out_vouch(o, 950u + (uint64_t)i, inside[i], secret, body);
            ocd_owh_result r;
            CHECK(next_result(o, &r) && r.vouch && r.check_tag == 950u + (uint64_t)i && !r.ok && !strcmp(r.reason, "private_address"));
        }
        CHECK(rx.rec.seen == 4);
        CHECK(ocd_webhooks_out_pending(o) == 0);
        ocd_webhooks_out_stop(o);
    }
    rx_end(&rx);
    /* The time it is given: the vouch's own, not a delivery's. */
    g_given_ms = 0;
    o = ocd_webhooks_out_new(KEY, given_sender, held_clock, NULL);
    if (o) {
        ocd_webhooks_out_vouch(o, 990, "https://verify.test/visitors", "a-verify-secret-of-some-length", "{}");
        ocd_owh_result r;
        CHECK(next_result(o, &r) && r.vouch && !r.ok && !strcmp(r.reason, "http_timeout") && g_given_ms == OCD_WIDGET_VOUCH_MS);
        ocd_webhooks_out_stop(o);
    }
    unsetenv("OPENCHIME_DEV_HARNESS_RESOLVE");
    if (mode_was[0]) setenv("OPENCHIME_MODE", mode_was, 1); else unsetenv("OPENCHIME_MODE");
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
}

int run_webhooks_out_tests(void) {
    printf("test_webhooks_out: the signature, the endpoint check, deliveries and their retries, the path from the queue, a restart\n");
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);   /* the writer's clock, the test's */
    test_signature();
    test_check();
    test_deliveries();
    test_path();
    test_app_events();
    test_restart();
    test_vouch();
    test_app_run();
    ocs_clock_release();
    return failures;
}
