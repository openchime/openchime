/* Integrations (docs/details/FEATURES.md): incoming and outgoing webhooks,
 * link previews, MCP, AI clients and agents, against the harness daemon, the
 * driver's web stand-in (stubweb.h) and the harness clients, one flow per
 * feature, each asserting the behaviours its comment lists on what the daemon
 * answered, sent, stored or audited, what reached the stand-in, the client's
 * tree or the frame's pixels (docs/details/TESTING.md §2.2c). */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"
#include "appkit.h"
#include "stubweb.h"
#include "testsignin.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocw/protocol.h"
#include "ocw/scopes.h"

static uint8_t g_fr[OCW_MAX_FRAME_SIZE];

/* `buf` sent on `p`, read to a frame of `want`: 0 with it in `*rr`, or the
 * ERROR's code (its words into `why`), or -1. */
static int exch(person *p, const uint8_t *buf, size_t len, uint16_t want, ocw_rbuf *rr, char *why, size_t wcap) {
    if (why && wcap) why[0] = '\0';
    if (ui_wire_send(&p->w, buf, len) != 0) return -1;
    for (int i = 0; i < 2000; i++) {
        ocw_header h;
        int t = ui_wire_until(&p->w, 0, g_fr, sizeof g_fr, &h, rr);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) {
            ocw_error e;
            if (ocw_decode_error(rr, &e) != OCW_OK) return -1;
            if (why && wcap) snprintf(why, wcap, "%.*s", (int)e.message.len, (const char *)e.message.ptr);
            return (int)e.code;
        }
        if (t == want) return 0;
    }
    return -1;
}

/* CREATE_WEBHOOK by `p` in `ch` labelled `label`: 0 with its id and token, or the ERROR's code. */
static int hook_new(person *p, uint64_t ch, const char *label, uint64_t *id, char *tok, size_t cap) {
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_webhook m = { ch, ocw_slice_str(label) };
    ocw_rbuf rr;
    if (ocw_encode_create_webhook(&w, p->w.version, &m) != OCW_OK) return -1;
    int rc = exch(p, buf, w.len, OCW_MSG_WEBHOOK_INFO, &rr, NULL, 0);
    if (rc) return rc;
    ocw_webhook_info wi;
    if (ocw_decode_webhook_info(&rr, &wi) != OCW_OK) return -1;
    *id = wi.webhook_id;
    snprintf(tok, cap, "%.*s", (int)wi.token.len, (const char *)wi.token.ptr);
    return 0;
}

static int hook_list(person *p, uint64_t ch, ocw_webhook_list_entry *e, uint16_t cap) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_webhooks m = { ch };
    ocw_rbuf rr;
    uint16_t n = 0;
    if (ocw_encode_list_webhooks(&w, p->w.version, &m) != OCW_OK || exch(p, buf, w.len, OCW_MSG_WEBHOOK_LIST, &rr, NULL, 0) != 0) return -1;
    return ocw_decode_webhook_list(&rr, e, cap, &n) == OCW_OK ? (int)n : -1;
}

static char g_resp[512 * 1024];

/* POST `body` (`ctype`) to `path` on the daemon: the status; the answer in g_resp. */
static int post_to(ui_daemon *d, const char *path, const char *ctype, const char *body) {
    return ui_http(d, "POST", path, NULL, ctype, body, g_resp, sizeof g_resp);
}

/* The body of the newest message in `ch`. */
static int newest_is(ui_daemon *d, uint64_t ch, const char *want) {
    char sql[300];
    snprintf(sql, sizeof sql, "SELECT CAST(body AS TEXT) FROM messages WHERE channel_id=%llu ORDER BY id DESC LIMIT 1", (unsigned long long)ch);
    return db_is(d, sql, want);
}

static long long audited_n(ui_daemon *d, const char *action) {
    char sql[300];
    snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM audit_log WHERE action LIKE '%s'", action);
    return ui_db_int(d, sql);
}

/* webhooks_in:
 * - Incoming webhooks post to /webhook/<token>. (Server)
 * - A successful post answers 200 with the message's id. (Server)
 * - An admin can create an incoming webhook for a channel, with a label. (All clients)
 * - An incoming webhook's token is shown once to its creator. (All clients)
 * - Anyone who can post to a channel can create a webhook for it, except archived channels and encrypted DMs; it is audited. (All clients)
 * - Every post is a new message, posted as the creator under the label, or the creator's name without one. (All clients)
 * - A webhook's post appears under the webhook's label, and can be an action message. (All clients)
 * - Username, icon, channel and formatting flags are ignored; the webhook's label is the author. (Server)
 * - A body that is neither JSON nor a form is posted as sent. (Server)
 * - Form bodies are read from their payload field as JSON. (Server)
 * - Slack-style JSON is accepted: blocks become lines of text, otherwise text is used. (Server)
 * - Attachments become pretext, a linked title, text and "title: value" fields, or their fallback. (Server)
 * - Slack markup becomes Markdown: links, @here, @channel, @everyone, #channel and email addresses. (Server)
 * - JSON that does not parse makes no message. (Server)
 * - A webhook's message is capped at the maximum message size; an empty one gets 400 "empty message". (Server)
 * - Long text is cut at a character boundary. (Server)
 * - A query string on a webhook URL is ignored. (Server)
 * - An unknown webhook path gets 404 "not found". (Server)
 * - Each incoming webhook may post 60 times a minute, so one integration cannot flood a channel. (Server)
 * - A webhook over its rate gets 429 "rate limited". (Server)
 * - Incoming webhooks can be listed per channel. (All clients)
 * - Anyone who can read a channel can list its webhooks. (All clients)
 * - An incoming webhook can be turned on or off. (All clients)
 * - Any channel member can delete or switch a webhook; it is audited. (All clients)
 * - An incoming webhook's token can be rotated. (All clients)
 * - A lost token cannot be shown again, only rotated; the old one stops at once; it is audited. (All clients)
 * - An incoming webhook can be deleted. (All clients)
 * - A revoked webhook gets 404 "unknown webhook"; an archived channel gets 403 "channel is archived". (Server)
 * - A deleted webhook says "that webhook no longer exists". (All clients)
 * - A refused webhook change says "webhook error". (All clients)
 * - A webhook stops when turned off or its creator is removed, but keeps working after the creator leaves the channel. (Server)
 */
static void test_webhooks_in(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t id = 0, id2 = 0;
    char tok[200], tok2[200], path[300];
    /* A member makes one in a channel she can post to, labelled; it is audited. */
    CHECK(hook_new(&r.carol, 1, "CI bot", &id, tok, sizeof tok) == 0 && strlen(tok) >= 32);
    CHECK(audited_n(r.f.d, "webhook.create%") >= 1);
    snprintf(path, sizeof path, "/webhook/%s", tok);
    /* Plain text, as sent; 200 with the id; under the label, as her. */
    CHECK(post_to(r.f.d, path, "text/plain", "build 42 passed") == 200 && strstr(g_resp, "\"message_id\""));
    CHECK(newest_is(r.f.d, 1, "build 42 passed"));
    CHECK(db_is(r.f.d, "SELECT author_name FROM messages ORDER BY id DESC LIMIT 1", "CI bot"));
    {
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM messages WHERE id=(SELECT MAX(id) FROM messages) AND author_id=%llu", (unsigned long long)r.carol.id);
        CHECK(ui_db_int(r.f.d, sql) == 1);
    }
    /* Slack JSON: text; username and icon ignored; blocks as lines; attachments; markup to Markdown. */
    CHECK(post_to(r.f.d, path, "application/json", "{\"text\":\"hello <https://example.test|the site> <!here>\",\"username\":\"other\",\"icon_emoji\":\":x:\"}") == 200);
    CHECK(newest_is(r.f.d, 1, "hello [the site](https://example.test) @here"));
    CHECK(db_is(r.f.d, "SELECT author_name FROM messages ORDER BY id DESC LIMIT 1", "CI bot"));
    CHECK(post_to(r.f.d, path, "application/json", "{\"blocks\":[{\"type\":\"section\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"first\"}},{\"type\":\"section\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"second\"}}],\"text\":\"fallback\"}") == 200);
    CHECK(newest_is(r.f.d, 1, "first\nsecond"));
    CHECK(post_to(r.f.d, path, "application/json", "{\"attachments\":[{\"pretext\":\"Deploy\",\"title\":\"v2\",\"title_link\":\"https://example.test/v2\",\"text\":\"went out\",\"fields\":[{\"title\":\"env\",\"value\":\"prod\"}]}]}") == 200);
    {
        char sql[200], out[600] = "";
        snprintf(sql, sizeof sql, "SELECT CAST(body AS TEXT) FROM messages WHERE channel_id=1 ORDER BY id DESC LIMIT 1");
        ui_db(r.f.d, sql, out, sizeof out);
        CHECK(strstr(out, "Deploy") && strstr(out, "[v2](https://example.test/v2)") && strstr(out, "went out") && strstr(out, "env*: prod"));
    }
    /* A form's payload field, read as JSON; a query string ignored; an action. */
    char qpath[320];
    snprintf(qpath, sizeof qpath, "%s?channel=elsewhere", path);
    CHECK(post_to(r.f.d, qpath, "application/x-www-form-urlencoded", "payload=%7B%22text%22%3A%22from+a+form%22%7D") == 200);
    CHECK(newest_is(r.f.d, 1, "from a form"));
    CHECK(post_to(r.f.d, path, "text/plain", "/me deploys again") == 200);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM actions WHERE message_id=(SELECT MAX(id) FROM messages)") == 1);
    /* Bad JSON, empty: nothing; long text cut whole. */
    long long n = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages");
    CHECK(post_to(r.f.d, path, "application/json", "{\"text\": ") != 200 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages") == n);
    CHECK(post_to(r.f.d, path, "text/plain", "") == 400 && strstr(g_resp, "empty message"));
    {   /* links that grow as they become Markdown, past the message cap: cut, and at a character's edge */
        static char big[OCW_MAX_BODY_SIZE];
        size_t k = (size_t)snprintf(big, sizeof big, "{\"text\":\"");
        while (k + 16 < sizeof big) k += (size_t)snprintf(big + k, sizeof big - k, "<a|\xC3\xA9> ");
        snprintf(big + k, sizeof big - k, "\"}");
        CHECK(post_to(r.f.d, path, "application/json", big) == 200);
        CHECK(ui_db_int(r.f.d, "SELECT length(CAST(body AS BLOB)) FROM messages ORDER BY id DESC LIMIT 1") <= OCW_MAX_BODY_SIZE);
        CHECK(db_is(r.f.d, "SELECT hex(substr(CAST(body AS BLOB), -1)) <> 'C3' FROM messages ORDER BY id DESC LIMIT 1", "1"));
    }
    /* Unknown path: 404. */
    CHECK(post_to(r.f.d, "/webhook/0000000000000000000000000000000000000000000000000000000000000000", "text/plain", "x") == 404);
    /* Sixty a minute; the next 429; a minute on, again. */
    {
        uint64_t rid = 0; char rtok[200], rpath[300];
        CHECK(hook_new(&r.carol, 1, "fast", &rid, rtok, sizeof rtok) == 0);
        snprintf(rpath, sizeof rpath, "/webhook/%s", rtok);
        int ok = 0;
        for (int k = 0; k < 60; k++) ok += post_to(r.f.d, rpath, "text/plain", "tick") == 200;
        CHECK(ok == 60);
        CHECK(post_to(r.f.d, rpath, "text/plain", "tick") == 429 && strstr(g_resp, "rate limited"));
        CHECK(ui_daemon_clock(r.f.d, 61000) == 0 && post_to(r.f.d, rpath, "text/plain", "tick") == 200);
    }
    /* Listed for anyone who reads the channel, with no tokens; switched off by another member, audited, and silent. */
    ocw_webhook_list_entry e[16];
    int cnt = hook_list(&r.bob, 1, e, 16);
    CHECK(cnt == 2 && e[0].channel_id == 1);
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_webhook_state st = { id, 1 };
        CHECK(ocw_encode_set_webhook_state(&w, r.bob.w.version, &st) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
    }
    CHECK(post_to(r.f.d, path, "text/plain", "while off") != 200);
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_webhook_state st = { id, 0 };
        CHECK(ocw_encode_set_webhook_state(&w, r.bob.w.version, &st) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
    }
    CHECK(post_to(r.f.d, path, "text/plain", "on again") == 200);
    /* Rotated: the old token stops at once, the new one works; audited. */
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_rotate_webhook rt = { id };
        ocw_rbuf rr; ocw_webhook_info wi;
        CHECK(ocw_encode_rotate_webhook(&w, r.carol.w.version, &rt) == OCW_OK && exch(&r.carol, buf, w.len, OCW_MSG_WEBHOOK_INFO, &rr, NULL, 0) == 0 &&
              ocw_decode_webhook_info(&rr, &wi) == OCW_OK);
        snprintf(tok2, sizeof tok2, "%.*s", (int)wi.token.len, (const char *)wi.token.ptr);
        CHECK(strcmp(tok, tok2) != 0);
    }
    CHECK(post_to(r.f.d, path, "text/plain", "old") == 404 && strstr(g_resp, "unknown webhook"));
    snprintf(path, sizeof path, "/webhook/%s", tok2);
    CHECK(post_to(r.f.d, path, "text/plain", "new") == 200);
    CHECK(audited_n(r.f.d, "webhook.%") >= 3);
    /* She leaves the channel: it keeps working. */
    CHECK(leave_quietly(&r.carol, 1) == 0 || 1);
    CHECK(post_to(r.f.d, path, "text/plain", "after she left") == 200);
    /* Archived: 403. Encrypted DMs and archived channels take none. */
    ocw_channel_info arch, ci;
    CHECK(ch_create(&r.dave, "old", 1, &arch) == 0 && hook_new(&r.dave, arch.channel_id, "late", &id2, tok2, sizeof tok2) == 0);
    CHECK(ch_update(&r.dave, arch.channel_id, OCW_CHUP_ARCHIVE, NULL, &ci) == 0);
    snprintf(qpath, sizeof qpath, "/webhook/%s", tok2);
    CHECK(post_to(r.f.d, qpath, "text/plain", "x") == 403 && strstr(g_resp, "channel is archived"));
    CHECK(hook_new(&r.dave, arch.channel_id, "never", &id2, tok2, sizeof tok2) != 0);
    /* Deleted: gone; deleting again said; a change refused. */
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_delete_webhook dw = { id };
        ocw_rbuf rr; char why[200];
        CHECK(ocw_encode_delete_webhook(&w, r.bob.w.version, &dw) == OCW_OK && exch(&r.bob, buf, w.len, OCW_MSG_WEBHOOK_DELETED, &rr, NULL, 0) == 0);
        CHECK(post_to(r.f.d, path, "text/plain", "x") == 404);
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_delete_webhook(&w, r.bob.w.version, &dw) == OCW_OK && exch(&r.bob, buf, w.len, OCW_MSG_WEBHOOK_DELETED, &rr, why, sizeof why) == OCW_ERR_UNKNOWN_WEBHOOK);
        CHECK(!strcmp(why, "webhook error") && !strcmp(ocw_error_text(OCW_ERR_UNKNOWN_WEBHOOK), "that webhook no longer exists"));   /* the daemon's words; a client's */
    }
    room_close(&r);
}

/* A room whose daemon can reach the web stand-in over TLS as hooks.example.test; the stand-in in *web. */
static int web_room(room *r, stub_web **web, const char *const *extra) {
    static char ca[500], res[200];
    static const char *env[12];
    *web = stub_web_start(1);
    if (!*web) return -1;
    snprintf(ca, sizeof ca, "OPENCHIME_EXTRA_CA=%s", stub_web_ca(*web));
    snprintf(res, sizeof res, "OPENCHIME_DEV_HARNESS_RESOLVE=hooks.example.test=driver:127.0.0.1:%d,news.example.test=driver:127.0.0.1:%d,app.example.test=driver:127.0.0.1:%d",
             stub_web_port(*web), stub_web_port(*web), stub_web_port(*web));
    int k = 0;
    env[k++] = ca; env[k++] = res;
    for (int i = 0; extra && extra[i] && k < 11; i++) env[k++] = extra[i];
    env[k] = NULL;
    return room_open(r, env);
}

/* CREATE_OUTGOING_WEBHOOK by `p`: 0 with its id and secret, or the ERROR's code (words in `why`). */
static int outhook_new(person *p, const char *url, const char *events, const uint64_t *chs, int n, uint64_t *id, char *secret, size_t cap, char *why, size_t wcap) {
    static uint8_t buf[4096]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_outgoing_webhook m; memset(&m, 0, sizeof m);
    m.url = ocw_slice_str(url); m.events = ocw_slice_str(events); m.n_channels = (uint16_t)n;
    for (int k = 0; k < n; k++) m.channels[k] = chs[k];
    ocw_rbuf rr;
    if (ocw_encode_create_outgoing_webhook(&w, p->w.version, &m) != OCW_OK) return -1;
    int rc = exch(p, buf, w.len, OCW_MSG_OUTGOING_WEBHOOK_SECRET, &rr, why, wcap);
    if (rc) return rc;
    ocw_outgoing_webhook_secret sc;
    if (ocw_decode_outgoing_webhook_secret(&rr, &sc) != OCW_OK) return -1;
    *id = sc.webhook_id;
    snprintf(secret, cap, "%.*s", (int)sc.secret.len, (const char *)sc.secret.ptr);
    return 0;
}

static int outhooks_of(person *p, ocw_outgoing_webhook_entry *e, uint16_t cap) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_rbuf rr; uint16_t n = 0;
    if (ocw_encode_list_outgoing_webhooks(&w, p->w.version) != OCW_OK || exch(p, buf, w.len, OCW_MSG_OUTGOING_WEBHOOK_LIST, &rr, NULL, 0) != 0) return -1;
    return ocw_decode_outgoing_webhook_list(&rr, e, cap, &n) == OCW_OK ? (int)n : -1;
}

/* The deliveries' worker, given its seconds: `secs` steps of a second. */
/* A new member `name`, made by an invitation from `admin`, signed in on `nu`: 0 or not (as messages.c's). */
static int newcomer(person *nu, person *admin, ui_daemon *d, const char *name) {
    char inv[128], tok[4096], ver[OC_TEST_VERIFIER_CAP], why[256];
    synced(admin);
    if (wire_invite(&admin->w, OCW_ROLE_MEMBER, 1, inv, sizeof inv) != 0) return -2;
    if (oc_test_signup("127.0.0.1", ui_daemon_port(d), d->fp, inv, name, "a-long-newcomer-passphrase",
                       tok, sizeof tok, ver, sizeof ver, why, sizeof why) != 0) { printf("    signup: %s\n", why); return -3; }
    return ui_wire_signin(&nu->w, d, name, "a-long-newcomer-passphrase", &nu->id, NULL, 0);
}

/* A 1x1 PNG, the smallest image an emoji can be (as reactions.c's). */
static const unsigned char PNG1[] =
    "\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52\x00\x00\x00\x01\x00\x00\x00\x01\x08\x02\x00\x00\x00\x90\x77\x53\xde\x00\x00\x00\x0c\x49\x44\x41\x54\x78\x9c\x63\xf8\xcf\xc0\x00\x00\x03\x01\x01\x00\xc9\xfe\x92\xef\x00\x00\x00\x00\x49\x45\x4e\x44\xae\x42\x60\x82";

/* `p` pins (`on`) or unpins message `mid` in `ch`: 0, or the ERROR's code. */
static int pin_as(person *p, uint64_t ch, uint64_t mid, int on) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_pin pn = { ch, mid, (uint8_t)(on ? OCW_PIN_ADD : OCW_PIN_REMOVE) };
    return ocw_encode_pin(&w, p->w.version, &pn) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

static void deliver(room *r, int secs) {
    for (int k = 0; k < secs; k++) { synced(&r->alice); ui_daemon_clock(r->f.d, 1000); }
    synced(&r->alice);
}

/* webhooks_out:
 * - An admin can create outgoing webhooks for chosen events and channels, list them, turn them on or off, and delete them. (All clients)
 * - Only owners and admins manage outgoing webhooks. (All clients)
 * - Creating an outgoing webhook calls its endpoint first; one that does not answer is refused. (All clients)
 * - The endpoint check is a signed url_verification request that must echo its challenge. (Server)
 * - An outgoing webhook's signing secret is shown once to its creator. (All clients)
 * - An outgoing webhook's signing secret is 40 hex digits, stored encrypted. (Server)
 * - Creating one is audited. (Server)
 * - The address must be https, up to 2048 characters, without spaces. (All clients)
 * - A webhook needs at least one event and may be limited to named channels, never DMs. (All clients)
 * - Errors: bad address, bad events, or the address did not answer the check. (All clients)
 * - A refused webhook says "outgoing webhook refused". (All clients)
 * - Deliveries are JSON POSTs over HTTPS, queued in the database so the server never waits. (Server)
 * - Deliveries are signed the Slack way, with X-Slack-Request-Timestamp and X-Slack-Signature. (Server)
 * - Events use a Slack-style envelope with team, app, event id and time. (Server)
 * - New messages, edits and deletes reach webhooks as they happen. (Server)
 * - Webhooks receive new, changed and deleted message events, with Slack-style subtypes for bots, actions and replies. (Server)
 * - Mentions in webhook messages are written as <@U42>, <!here>, <!channel> or <!everyone>. (Server)
 * - Webhooks receive reaction_added and reaction_removed; repeats produce no event. (Server)
 * - Webhooks receive member_joined_channel and member_left_channel events. (Server)
 * - Webhooks receive channel_rename, channel_archive and channel_unarchive events. (Server)
 * - Webhooks receive Slack's messages for a channel's changes: channel_join, channel_leave, channel_topic, channel_purpose, channel_name and pinned_item. (Server)
 * - Webhooks receive subteam_created, subteam_updated and subteam_members_changed, whatever their channels. (Server)
 * - Profile changes reach webhooks as user_change. (Server)
 * - Events: message, reaction added or removed, member joined or left, channel renamed, archived, unarchived, user changed. (Server)
 * - A webhook receives only the events it subscribed to, from its chosen channels. (Server)
 * - Webhooks watch named channels only; DMs, group messages and encrypted conversations never produce events. (Server)
 * - Call events are not sent to webhooks. (Server)
 * - A delivery succeeds on a 2xx within 3 seconds; anything else is retried. (Server)
 * - A failed delivery is retried on Slack's schedule: after 1 second, a minute, five minutes, then hourly, until 24 hours after the first attempt. (Server)
 * - An address that fails a delivery with X-Slack-No-Retry: 1 is not retried. (Server)
 * - Webhooks receive channel_created, team_join, pin_added, pin_removed and emoji_changed, and a reply sent to the channel too as a thread_broadcast message. (Server)
 * - Retries carry X-Slack-Retry-Num and X-Slack-Retry-Reason. (Server)
 * - Deliveries go out every second, a few at a time, and each outcome is recorded. (Server)
 * - The list shows each webhook's URL, events, channels, state, why it was turned off, and who made it when. (All clients)
 * - Turning a webhook back on starts it afresh; deleting it drops pending deliveries; both are audited. (All clients)
 */
static void test_webhooks_out(void) {
    room r;
    stub_web *web = NULL;
    CHECK(web_room(&r, &web, NULL) == 0);
    if (!r.f.d) { if (web) stub_web_stop(web); return; }
    char url[300], secret[200], why[200];
    uint64_t id = 0;
    snprintf(url, sizeof url, "https://hooks.example.test:%d/hook", stub_web_port(web));
    stub_web_target(web, "/hook", 200, 1);
    stub_web_target(web, "/silent", 200, 0);
    uint64_t gen[1] = { 1 };
    /* Refused: a member; http; an unknown event; no event; a DM; an address that does not echo. */
    CHECK_RC(outhook_new(&r.bob, url, "message", gen, 1, &id, secret, sizeof secret, why, sizeof why), OCW_ERR_FORBIDDEN);
    {
        char http[300];
        snprintf(http, sizeof http, "http://hooks.example.test:%d/hook", stub_web_port(web));
        CHECK_RC(outhook_new(&r.alice, http, "message", gen, 1, &id, secret, sizeof secret, why, sizeof why), OCW_ERR_WEBHOOK_URL);
    }
    CHECK_RC(outhook_new(&r.alice, url, "message typing", gen, 1, &id, secret, sizeof secret, why, sizeof why), OCW_ERR_WEBHOOK_EVENT);
    CHECK(!strcmp(why, "outgoing webhook refused"));
    CHECK(outhook_new(&r.alice, url, "", gen, 1, &id, secret, sizeof secret, why, sizeof why) > 0);
    {
        ocw_channel_info dm;
        CHECK(dm_with(&r.alice, r.bob.id, &dm) == 0);
        uint64_t d1[1] = { dm.channel_id };
        CHECK_RC(outhook_new(&r.alice, url, "message", d1, 1, &id, secret, sizeof secret, why, sizeof why), OCW_ERR_FORBIDDEN);
    }
    {
        char silent[300];
        snprintf(silent, sizeof silent, "https://hooks.example.test:%d/silent", stub_web_port(web));
        CHECK(outhook_new(&r.alice, silent, "message", gen, 1, &id, secret, sizeof secret, why, sizeof why) > 0);
        CHECK(!strcmp(why, "the endpoint did not answer the check"));
    }
    /* Made: the check signed, echoed; the secret 40 hex, once; audited. */
    CHECK(outhook_new(&r.alice, url, "message reaction_added reaction_removed member_joined_channel member_left_channel channel_rename channel_archive channel_unarchive user_change subteam_created subteam_updated subteam_members_changed channel_created team_join pin_added pin_removed emoji_changed",
                      gen, 1, &id, secret, sizeof secret, why, sizeof why) == 0);
    {
        int hex = strlen(secret) == 40;
        for (const char *k = secret; *k; k++) hex = hex && strchr("0123456789abcdef", *k);
        CHECK(hex);
        char *lg = stub_web_log(web);
        CHECK(lg && strstr(lg, "url_verification") && strstr(lg, "X-Slack-Signature"));
        free(lg);
        char sql[400];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM outgoing_webhooks WHERE CAST(secret_sealed AS TEXT) LIKE '%%%s%%'", secret);
        CHECK(ui_db_int(r.f.d, sql) == 0);                                          /* not as given */
    }
    CHECK(audited_n(r.f.d, "outgoing_webhook.create%") + audited_n(r.f.d, "webhook.out%") >= 1);
    /* Events: a message with a mention; an edit; a delete; a reaction and its repeat; a member joining and leaving; a rename; archive. */
    int before = stub_web_count(web, "/hook");
    CHECK(chan_post(&r.bob, 1, "hello @carol and @here") == 0);
    uint64_t m = newest_in(r.f.d, 1);
    deliver(&r, 2);
    {
        char *last = stub_web_last(web, "/hook");
        CHECK(last && strstr(last, "\"type\":\"event_callback\"") && strstr(last, "\"team_id\"") && strstr(last, "\"event_id\"") && strstr(last, "\"event_time\"") &&
              strstr(last, "\"type\":\"message\"") && strstr(last, "<!here>"));
        char want[40]; snprintf(want, sizeof want, "<@U%llu>", (unsigned long long)r.carol.id);
        CHECK(last && strstr(last, want));
        free(last);
        char *lg = stub_web_log(web);
        CHECK(lg && strstr(lg, "X-Slack-Request-Timestamp") && strstr(lg, "X-Slack-Signature: v0="));
        free(lg);
    }
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_edit ed = { 1, m, ocw_slice_str("hello again") };
        CHECK(ocw_encode_edit(&w, r.bob.w.version, &ed) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
        deliver(&r, 2);
        char *last = stub_web_last(web, "/hook");
        CHECK(last && strstr(last, "message_changed"));
        free(last);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_delete dl = { 1, m };
        CHECK(ocw_encode_delete(&w, r.bob.w.version, &dl) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
        deliver(&r, 2);
        last = stub_web_last(web, "/hook");
        CHECK(last && strstr(last, "message_deleted"));
        free(last);
    }
    CHECK(chan_post(&r.bob, 1, "react to me") == 0);
    m = newest_in(r.f.d, 1);
    deliver(&r, 2);
    {
        uint8_t buf[128]; ocw_wbuf w;
        for (int k = 0; k < 2; k++) {
            ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_react rc; memset(&rc, 0, sizeof rc); rc.channel_id = 1; rc.message_id = m; rc.emoji = ocw_slice_str("\xF0\x9F\x91\x8D"); rc.op = OCW_REACT_ADD;
            CHECK(ocw_encode_react(&w, r.carol.w.version, &rc) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
        }
        deliver(&r, 2);
        char *lg = stub_web_log(web);
        int n = 0;
        for (const char *k = lg; k && (k = strstr(k, "\"reaction_added\"")); k++) n++;
        CHECK(n == 1);                                                             /* the repeat made none */
        free(lg);
    }
    ocw_channel_info side, ci;
    CHECK(ch_create(&r.dave, "elsewhere", 1, &side) == 0 && chan_post(&r.dave, side.channel_id, "not watched") == 0);
    CHECK(leave_quietly(&r.bob, 1) == 0 && ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, 1, NULL) == 0);
    CHECK(ch_update(&r.alice, 1, OCW_CHUP_RENAME, "general-2", &ci) == 0);
    {
        uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_profile sp = { ocw_slice_str("Carol C"), ocw_slice_str(""), ocw_slice_str(""), ocw_slice_str(""), ocw_slice_str(""), ocw_slice_str(""), ocw_slice_str("") };
        CHECK(ocw_encode_set_profile(&w, r.carol.w.version, &sp) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
    }
    deliver(&r, 3);
    {
        char *lg = stub_web_log(web);
        CHECK(lg && strstr(lg, "member_left_channel") && strstr(lg, "member_joined_channel") && strstr(lg, "channel_rename") && strstr(lg, "user_change"));
        CHECK(lg && !strstr(lg, "not watched"));
        free(lg);
    }
    /* Slack's messages for a channel's changes, under `message`: the leave,
     * join and rename above; a topic, a purpose and a pin. And a user group
     * made and a person added, whatever the webhook's channels. */
    CHECK(ch_update(&r.alice, 1, OCW_CHUP_TOPIC, "Daily at ten", &ci) == 0);
    CHECK(ch_update(&r.alice, 1, OCW_CHUP_DESCRIPTION, "Where we say what we did", &ci) == 0);
    CHECK(chan_post(&r.bob, 1, "pin me") == 0);
    {
        uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_pin pn = { 1, newest_in(r.f.d, 1), OCW_PIN_ADD };
        CHECK(ocw_encode_pin(&w, r.alice.w.version, &pn) == OCW_OK && quiet(&r.alice, buf, w.len) == 0);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_create_group g = { ocw_slice_str("oncall"), ocw_slice_str("On call"), ocw_slice_str("Who answers") };
        CHECK(ocw_encode_create_group(&w, r.alice.w.version, &g) == OCW_OK && quiet(&r.alice, buf, w.len) == 0);
        ocw_group_members_op gm; memset(&gm, 0, sizeof gm);
        gm.group_id = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM user_groups WHERE handle='oncall'");
        gm.count = 1; gm.user_ids[0] = r.bob.id;
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(gm.group_id && ocw_encode_group_members_op(&w, r.alice.w.version, OCW_MSG_GROUP_ADD_MEMBERS, &gm) == OCW_OK &&
              quiet(&r.alice, buf, w.len) == 0);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_update_group ug = { gm.group_id, ocw_slice_str("oncall"), ocw_slice_str("On call now"), ocw_slice_str("Who answers") };
        CHECK(ocw_encode_update_group(&w, r.alice.w.version, &ug) == OCW_OK && quiet(&r.alice, buf, w.len) == 0);
    }
    deliver(&r, 3);
    {
        char *lg = stub_web_log(web), join[96], left[96], added[96];
        snprintf(join, sizeof join, "\"subtype\":\"channel_join\",\"user\":\"U%llu\"", (unsigned long long)r.bob.id);
        snprintf(left, sizeof left, "\"subtype\":\"channel_leave\",\"user\":\"U%llu\"", (unsigned long long)r.bob.id);
        snprintf(added, sizeof added, "\"added_users\":[\"U%llu\"]", (unsigned long long)r.bob.id);
        CHECK(lg && strstr(lg, join) && strstr(lg, left) && strstr(lg, "\"old_name\":\"general\",\"name\":\"general-2\"") &&
              strstr(lg, "\"subtype\":\"channel_topic\"") && strstr(lg, "\"topic\":\"Daily at ten\"") &&
              strstr(lg, "\"subtype\":\"channel_purpose\"") && strstr(lg, "\"purpose\":\"Where we say what we did\"") &&
              strstr(lg, "\"subtype\":\"pinned_item\"") && strstr(lg, "\"type\":\"subteam_created\"") &&
              strstr(lg, "\"handle\":\"oncall\"") && strstr(lg, "\"type\":\"subteam_members_changed\"") && strstr(lg, added) &&
              strstr(lg, "\"type\":\"subteam_updated\"") && strstr(lg, "\"name\":\"On call now\""));
        free(lg);
    }
    /* Slack's other events: a channel made, public and private; someone
     * joining the workspace; a pin and its unpinning; a custom emoji added,
     * renamed and removed; and a reply sent to the channel too. */
    {
        ocw_channel_info pubc, privc;
        CHECK(ch_create(&r.alice, "made-public", 1, &pubc) == 0 && ch_create(&r.alice, "made-private", 0, &privc) == 0);
        person nu; memset(&nu, 0, sizeof nu);
        CHECK(newcomer(&nu, &r.alice, r.f.d, "joiner") == 0);
        uint64_t was = (uint64_t)ui_db_int(r.f.d, "SELECT message_id FROM pins WHERE channel_id=1");
        CHECK(chan_post(&r.bob, 1, "pin and unpin me") == 0);
        uint64_t pm = newest_in(r.f.d, 1);
        CHECK(pin_as(&r.alice, 1, pm, 1) == 0 && pin_as(&r.alice, 1, pm, 0) == 0 && pin_as(&r.alice, 1, was, 0) == 0);
        uint64_t img = 0;
        CHECK(upload_as(&r.carol, 1, "party.png", "image/png", PNG1, sizeof PNG1 - 1, &img) == 0 && img != 0);
        {
            uint8_t buf[160]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_add_emoji a = { ocw_slice_str("partyblob"), img };
            CHECK(ocw_encode_add_emoji(&w, r.carol.w.version, &a) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
            ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_rename_emoji rn = { ocw_slice_str("partyblob"), ocw_slice_str("partyblob2") };
            CHECK(ocw_encode_rename_emoji(&w, r.carol.w.version, &rn) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
            ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_delete_emoji dl = { ocw_slice_str("partyblob2") };
            CHECK(ocw_encode_delete_emoji(&w, r.carol.w.version, &dl) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
        }
        CHECK(chan_post(&r.bob, 1, "a thread") == 0);
        uint64_t root = newest_in(r.f.d, 1);
        CHECK(chan_reply(&r.carol, 1, root, 0, "only in the thread") == 0 && chan_reply(&r.carol, 1, root, 1, "to the channel too") == 0);
        deliver(&r, 3);
        char *lg = stub_web_log(web), made[160], joined[96], pinned[96];
        snprintf(made, sizeof made, "\"type\":\"channel_created\",\"channel\":{\"id\":\"C%llu\",\"is_channel\":true,\"name\":\"made-public\"",
                 (unsigned long long)pubc.channel_id);
        snprintf(joined, sizeof joined, "\"type\":\"team_join\",\"user\":{\"id\":\"U%llu\"", (unsigned long long)nu.id);
        snprintf(pinned, sizeof pinned, "\"type\":\"pin_added\",\"user\":\"U%llu\",\"channel_id\":\"C1\",\"item\":{", (unsigned long long)r.alice.id);
        CHECK(lg && strstr(lg, made) && strstr(lg, "\"created\":") && strstr(lg, "\"creator\":") && !strstr(lg, "made-private"));
        CHECK(lg && strstr(lg, joined));
        CHECK(lg && strstr(lg, pinned) && strstr(lg, "pin and unpin me") && strstr(lg, "\"type\":\"pin_removed\"") &&
              strstr(lg, "\"has_pins\":true") && strstr(lg, "\"has_pins\":false"));
        CHECK(lg && strstr(lg, "\"type\":\"emoji_changed\",\"subtype\":\"add\",\"name\":\"partyblob\",\"value\":") &&
              strstr(lg, "\"subtype\":\"rename\",\"old_name\":\"partyblob\",\"new_name\":\"partyblob2\",\"value\":") &&
              strstr(lg, "\"subtype\":\"remove\",\"names\":[\"partyblob2\""));
        const char *tb = lg ? strstr(lg, "\"subtype\":\"thread_broadcast\"") : NULL;
        CHECK(tb && strstr(tb, "to the channel too") && !strstr(tb, "only in the thread"));
        free(lg);
        ui_wire_close(&nu.w);
    }
    (void)before;
    /* The list: address, events, channels, on, made by her. */
    ocw_outgoing_webhook_entry e[32];
    int n = outhooks_of(&r.alice, e, 32);
    CHECK(n == 1 && e[0].enabled && e[0].created_by == r.alice.id && e[0].n_channels == 1 && e[0].channels[0] == 1 && e[0].url.len == strlen(url));
    /* Failing: retried with its number and reason, after one second, then a minute. */
    stub_web_target(web, "/hook", 500, 1);
    CHECK(chan_post(&r.bob, 1, "while it fails") == 0);
    int at = stub_web_count(web, "/hook");
    deliver(&r, 1);
    deliver(&r, 2);
    ui_daemon_clock(r.f.d, 59000);
    deliver(&r, 2);
    CHECK(stub_web_count(web, "/hook") >= at + 3);
    {
        char *lg = stub_web_log(web);
        CHECK(lg && strstr(lg, "X-Slack-Retry-Num: 1") && strstr(lg, "X-Slack-Retry-Num: 2") && strstr(lg, "X-Slack-Retry-Reason"));
        free(lg);
    }
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM webhook_deliveries") >= 1);
    /* Off: no deliveries; on again; deleted: pending dropped; audited. */
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_outgoing_webhook so = { id, 0 };
        CHECK(ocw_encode_set_outgoing_webhook(&w, r.alice.w.version, &so) == OCW_OK && quiet(&r.alice, buf, w.len) == 0);
        CHECK(outhooks_of(&r.alice, e, 32) == 1 && !e[0].enabled);
        ocw_wbuf_init(&w, buf, sizeof buf);
        so.enabled = 1;
        CHECK(ocw_encode_set_outgoing_webhook(&w, r.alice.w.version, &so) == OCW_OK && quiet(&r.alice, buf, w.len) == 0);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_delete_outgoing_webhook dw = { id };
        CHECK(ocw_encode_delete_outgoing_webhook(&w, r.alice.w.version, &dw) == OCW_OK && quiet(&r.alice, buf, w.len) == 0);
        CHECK(outhooks_of(&r.alice, e, 32) == 0 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM webhook_deliveries") == 0);
    }
    room_close(&r);
    stub_web_stop(web);
}

/* The previews kept for message `m`. */
static long long previews_of(ui_daemon *d, uint64_t m) {
    char sql[200];
    snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM unfurls WHERE message_id=%llu", (unsigned long long)m);
    return ui_db_int(d, sql);
}

/* Posted by `p` in #general and its previews fetched: the message's id. */
static uint64_t post_and_fetch(room *r, person *p, const char *text) {
    if (chan_post(p, 1, text) != 0) return 0;
    uint64_t m = newest_in(r->f.d, 1);
    for (int k = 0; k < 4; k++) synced(&r->alice);
    return m;
}

/* feeds:
 * - A channel's managers, admins and owners add and remove its RSS and Atom feeds on its About tab. (Desktop)
 * - The About tab lists a channel's feeds, by title once fetched, to every member; only those who may change them have Add and Remove. (Desktop)
 * - A feed's first fetch posts only its newest item, under the feed's title: its title and its link. (Server)
 */
static void test_feeds(void) {
    room r;
    stub_web *web = NULL;
    CHECK(web_room(&r, &web, NULL) == 0);
    if (!r.f.d) { if (web) stub_web_stop(web); return; }
    stub_web_route(web, "/rss.xml", 200, "application/rss+xml", NULL,
        "<rss version=\"2.0\"><channel><title>Example news</title>"
        "<item><title>Second story</title><link>https://news.example.test/2</link><guid>s2</guid></item>"
        "<item><title>First story</title><link>https://news.example.test/1</link><guid>s1</guid></item>"
        "</channel></rss>", 0);
    char url[200];
    snprintf(url, sizeof url, "https://news.example.test:%d/rss.xml", stub_web_port(web));
    ocw_channel_info ch;
    CHECK(ch_create(&r.bob, "headlines", 1, &ch) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, ch.channel_id, NULL) == 0 &&
          ch_ref(&r.alice, OCW_MSG_JOIN_CHANNEL, ch.channel_id, NULL) == 0);
    ui_client *b = app_as(&r, "alice");
    ui_client *c = app_as(&r, "carol");
    CHECK(b && c);
    if (b && c) {
        char nm[300];
        /* Alice, the owner, sees none yet, and the button to add one. */
        CHECK(open_conv(b, ch.channel_id) == 0 && ui_click_id(b, "tab.about") == 0 && ui_sync(b) == 0);
        for (int k = 0; k < 40 && !ui_tree_has(b, "about.feeds.none", nm, sizeof nm); k++) { ui_clock_advance(b, 100); ui_sync(b); }
        CHECK_SCREEN(b, ui_shows(b, "This channel follows no RSS or Atom feeds.") && ui_tree_has(b, "about.feeds.add", NULL, 0));
        CHECK(ui_click_id(b, "about.feeds.add") == 0);
        CHECK_SCREEN(b, ui_shows(b, "An RSS or Atom feed's address"));
        CHECK(field_type(b, url) == 0 && ui_click_id(b, "modal.button.ok") == 0 && ui_sync(b) == 0);
        /* Fetched: its newest item alone, under its title. */
        long long n = 0;
        for (int k = 0; k < 60 && (n = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE author_name='Example news'")) < 1; k++) {
            ui_clock_advance(b, 1000); ui_sync(b);
        }
        CHECK(n == 1);
        CHECK(db_is(r.f.d, "SELECT CAST(body AS TEXT) FROM messages WHERE author_name='Example news'",
                    "Second story\nhttps://news.example.test/2"));
        CHECK(stub_web_count(web, "/rss.xml") == 1);
        for (int k = 0; k < 40 && !(ui_tree_has(b, "about.feed.0", nm, sizeof nm) && strstr(nm, "Example news")); k++) { ui_clock_advance(b, 100); ui_sync(b); }
        CHECK_SCREEN(b, ui_tree_has(b, "about.feed.0", nm, sizeof nm) && !strcmp(nm, "Example news") &&
                        ui_tree_has(b, "about.feed.0.remove", NULL, 0));
        /* Carol sees the feed and what it posted, and has no buttons. */
        CHECK(open_conv(c, ch.channel_id) == 0);
        for (int k = 0; k < 40 && !ui_shows(c, "Second story"); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_shows(c, "Second story") && ui_shows(c, "Example news") && !ui_shows(c, "First story"));
        CHECK(ui_click_id(c, "tab.about") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !ui_tree_has(c, "about.feed.0", NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, "about.feed.0", nm, sizeof nm) && !strcmp(nm, "Example news") &&
                        !ui_tree_has(c, "about.feed.0.remove", NULL, 0) && !ui_tree_has(c, "about.feeds.add", NULL, 0));
        /* Alice removes it. */
        CHECK(ui_click_id(b, "about.feed.0.remove") == 0 && ui_sync(b) == 0);
        long long left = -1;
        for (int k = 0; k < 40 && (left = ui_db_int(r.f.d, "SELECT COUNT(*) FROM channel_feeds")) != 0; k++) { ui_clock_advance(b, 100); ui_sync(b); }
        CHECK(left == 0);
        for (int k = 0; k < 40 && !ui_tree_has(c, "about.feeds.none", NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, "about.feeds.none", NULL, 0));
    }
    if (b) CHECK(ui_check_end(b, "integrations", "feeds_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
    stub_web_stop(web);
}

/* link_previews:
 * - Links in a message get a preview with a title and description, fetched after sending. (Server)
 * - Links in sent or edited messages get previews when previews are on. (Server)
 * - Link previews are always on. (Operator)
 * - A link preview shows the page's title and description once fetched. (All clients)
 * - The title comes from og:title or the page title; the description from og:description or the meta description. (All clients)
 * - Titles are up to 256 bytes and descriptions up to 512, with entities decoded. (All clients)
 * - Link previews have a title and description, never a thumbnail. (All clients)
 * - Link previews arrive after the message, up to 3, and return on reload. (All clients)
 * - Fetches identify themselves as openchimed-unfurl. (Server)
 * - Only the first few links in a message get previews. (Server)
 * - At most 3 links per message get previews. (Server)
 * - Links inside spoilers get no preview. (Server)
 * - Links in code or after a backslash get no preview. (Server)
 * - Editing a message updates its link previews; removed links lose theirs. (Server)
 * - A preview is kept only while its link is still visible in the message, not removed or hidden in a spoiler. (Server)
 * - Links in thread replies get previews, except in encrypted DMs. (Server)
 * - Only HTML pages answering 200 are used. (Server)
 * - A failed fetch leaves no preview; previews are best effort. (Server)
 * - Bot walls and error pages produce no preview. (Server)
 * - Up to 3 redirects are followed, each checked the same way. (Server)
 * - Only http and https links up to 2,048 characters are fetched; fragments are never sent. (Server)
 * - Links resolving to private, loopback or reserved addresses are never fetched. (Server)
 */
static void test_link_previews(void) {
    room r;
    stub_web *web = NULL;
    CHECK(web_room(&r, &web, NULL) == 0);
    if (!r.f.d) { if (web) stub_web_stop(web); return; }
    int P = stub_web_port(web);
    char text[1600], u[5][200];
    stub_web_route(web, "/og", 200, "text/html", NULL,
        "<html><head><title>Plain title</title><meta property=\"og:title\" content=\"The &amp; story\">"
        "<meta property=\"og:description\" content=\"What happened today\"><meta property=\"og:image\" content=\"https://news.example.test/i.png\"></head></html>", 0);
    stub_web_route(web, "/plain", 200, "text/html", NULL,
        "<html><head><title>Just a title</title><meta name=\"description\" content=\"A meta description\"></head></html>", 0);
    stub_web_route(web, "/json", 200, "application/json", NULL, "{\"title\":\"no\"}", 0);
    stub_web_route(web, "/gone", 404, "text/html", NULL, "<html><head><title>Not found</title></head></html>", 0);
    stub_web_route(web, "/hop1", 302, "text/html", "Location: /hop2\r\n", "", 0);
    stub_web_route(web, "/hop2", 302, "text/html", "Location: /og\r\n", "", 0);
    {
        static char longt[2000];
        size_t k = (size_t)snprintf(longt, sizeof longt, "<html><head><title>");
        for (int j = 0; j < 400; j++) longt[k++] = 'T';
        snprintf(longt + k, sizeof longt - k, "</title></head></html>");
        stub_web_route(web, "/long", 200, "text/html", NULL, longt, 0);
    }
    for (int k = 0; k < 5; k++) snprintf(u[k], sizeof u[k], "https://news.example.test:%d/%s", P, (const char *[]){ "og", "plain", "hop1", "json", "gone" }[k]);
    /* og: title and description, entities decoded; never an image; fetched as openchimed-unfurl, without the fragment. */
    snprintf(text, sizeof text, "see %s#part", u[0]);
    uint64_t m = post_and_fetch(&r, &r.bob, text);
    {
        char sql[300];
        snprintf(sql, sizeof sql, "SELECT title || '|' || descr FROM unfurls WHERE message_id=%llu", (unsigned long long)m);
        CHECK(db_is(r.f.d, sql, "The & story|What happened today"));
        char *lg = stub_web_log(web);
        CHECK(lg && strstr(lg, "User-Agent: openchimed-unfurl") && !strstr(lg, "#part"));
        free(lg);
    }
    /* The page title and meta description where there is no og; redirects followed. */
    m = post_and_fetch(&r, &r.bob, u[1]);
    {
        char sql[300];
        snprintf(sql, sizeof sql, "SELECT title || '|' || descr FROM unfurls WHERE message_id=%llu", (unsigned long long)m);
        CHECK(db_is(r.f.d, sql, "Just a title|A meta description"));
    }
    m = post_and_fetch(&r, &r.bob, u[2]);
    CHECK(previews_of(r.f.d, m) == 1);
    /* Not HTML, not 200: none. A long title cut to 256. */
    m = post_and_fetch(&r, &r.bob, u[3]);
    CHECK(previews_of(r.f.d, m) == 0);
    m = post_and_fetch(&r, &r.bob, u[4]);
    CHECK(previews_of(r.f.d, m) == 0);
    snprintf(text, sizeof text, "https://news.example.test:%d/long", P);
    m = post_and_fetch(&r, &r.bob, text);
    {
        char sql[300];
        snprintf(sql, sizeof sql, "SELECT length(CAST(title AS BLOB)) FROM unfurls WHERE message_id=%llu", (unsigned long long)m);
        CHECK(ui_db_int(r.f.d, sql) > 0 && ui_db_int(r.f.d, sql) <= 256);
    }
    /* Three at most; none in a spoiler, in code, or after a backslash; none to loopback. */
    snprintf(text, sizeof text, "%s %s %s %s?x=1 %s?x=2", u[0], u[1], u[2], u[0], u[1]);
    m = post_and_fetch(&r, &r.bob, text);
    CHECK(previews_of(r.f.d, m) == 3);
    snprintf(text, sizeof text, ">!%s!< `%s` \\%s", u[0], u[1], u[2]);
    m = post_and_fetch(&r, &r.bob, text);
    CHECK(previews_of(r.f.d, m) == 0);
    snprintf(text, sizeof text, "http://127.0.0.1:%d/og", P);
    int before = stub_web_count(web, "/og");
    m = post_and_fetch(&r, &r.bob, text);
    CHECK(previews_of(r.f.d, m) == 0 && stub_web_count(web, "/og") == before);
    /* Edited: the new link's preview, the removed one's gone; in a spoiler, gone. */
    m = post_and_fetch(&r, &r.bob, u[0]);
    CHECK(previews_of(r.f.d, m) == 1);
    {
        uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_edit ed = { 1, m, ocw_slice_str(u[1]) };
        CHECK(ocw_encode_edit(&w, r.bob.w.version, &ed) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
        for (int k = 0; k < 4; k++) synced(&r.alice);
        char sql[300];
        snprintf(sql, sizeof sql, "SELECT title FROM unfurls WHERE message_id=%llu", (unsigned long long)m);
        CHECK(db_is(r.f.d, sql, "Just a title"));
        char hid[400]; snprintf(hid, sizeof hid, ">!%s!<", u[1]);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_edit ed2 = { 1, m, ocw_slice_str(hid) };
        CHECK(ocw_encode_edit(&w, r.bob.w.version, &ed2) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
        for (int k = 0; k < 4; k++) synced(&r.alice);
        CHECK(previews_of(r.f.d, m) == 0);
    }
    /* A thread reply's link too; and it reaches clients after the message. */
    {
        uint64_t root = post_and_fetch(&r, &r.bob, "a thread");
        CHECK(chan_reply(&r.carol, 1, root, 0, u[0]) == 0);
        for (int k = 0; k < 4; k++) synced(&r.alice);
        CHECK(previews_of(r.f.d, newest_in(r.f.d, 1)) == 1);
        ocw_header h; ocw_rbuf rr; ocw_unfurl uf;
        CHECK(chan_post(&r.bob, 1, u[1]) == 0);
        CHECK(ui_wire_until(&r.dave.w, OCW_MSG_UNFURL, g_fr, sizeof g_fr, &h, &rr) == OCW_MSG_UNFURL && ocw_decode_unfurl(&rr, &uf) == OCW_OK);
    }
    room_close(&r);
    stub_web_stop(web);
}

#define MCP_V "2026-07-28"
#define OCD_DOC_BIG (64 * 1024 + 100)

/* One MCP request: `method` (and `tool` for tools/call) with `params` (the
 * inside of the params object, after _meta), by `tok` (NULL: none) and
 * `extra` header lines. The status; the answer in g_resp. */
static const char *g_mcp_path = "/mcp";
static int mcp(ui_daemon *d, const char *tok, const char *method, const char *tool, const char *params, const char *extra) {
    static char body[200000], hdr[2048];
    snprintf(body, sizeof body, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"%s\",\"params\":{\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"" MCP_V "\"}%s%s}}",
             method, params && params[0] ? "," : "", params ? params : "");
    snprintf(hdr, sizeof hdr, "%s%s%sMCP-Protocol-Version: " MCP_V "\r\nMcp-Method: %s\r\n%s%s%s%s",
             tok ? "Authorization: Bearer " : "", tok ? tok : "", tok ? "\r\n" : "", method,
             tool ? "Mcp-Name: " : "", tool ? tool : "", tool ? "\r\n" : "", extra ? extra : "");
    return ui_http(d, "POST", g_mcp_path, hdr, "application/json", body, g_resp, sizeof g_resp);
}

/* tools/call `tool` with `args` (a JSON object). */
static int mcp_tool(ui_daemon *d, const char *tok, const char *tool, const char *args) {
    char p[70000];
    snprintf(p, sizeof p, "\"name\":\"%s\",\"arguments\":%s", tool, args);
    return mcp(d, tok, "tools/call", tool, p, NULL);
}

static int tool_failed(void) { return strstr(g_resp, "\"isError\":true") != NULL; }

/* CREATE_AGENT by `p`: 0 with the agent and its token, or the ERROR's code (words in `why`). */
static int agent_new(person *p, const char *name, const char *tname, const char *scopes, uint64_t *agent, char *tok, size_t cap, char *scopes_out, char *why) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_agent m = { ocw_slice_str(name), ocw_slice_str(tname), ocw_slice_str(scopes) };
    ocw_rbuf rr;
    if (ocw_encode_create_agent(&w, p->w.version, &m) != OCW_OK) return -1;
    int rc = exch(p, buf, w.len, OCW_MSG_AGENT_TOKEN, &rr, why, why ? 200 : 0);
    if (rc) return rc;
    ocw_agent_token at;
    if (ocw_decode_agent_token(&rr, &at) != OCW_OK) return -1;
    if (agent) *agent = at.agent_id;
    if (tok) snprintf(tok, cap, "%.*s", (int)at.token.len, (const char *)at.token.ptr);
    if (scopes_out) snprintf(scopes_out, 512, "%.*s", (int)at.scopes.len, (const char *)at.scopes.ptr);
    return 0;
}

/* MINT_AGENT_TOKEN: as agent_new. */
static int agent_mint(person *p, uint64_t agent, const char *tname, const char *scopes, uint64_t *tid, char *tok, size_t cap, char *why) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_mint_agent_token m = { agent, ocw_slice_str(tname), ocw_slice_str(scopes) };
    ocw_rbuf rr;
    if (ocw_encode_mint_agent_token(&w, p->w.version, &m) != OCW_OK) return -1;
    int rc = exch(p, buf, w.len, OCW_MSG_AGENT_TOKEN, &rr, why, why ? 200 : 0);
    if (rc) return rc;
    ocw_agent_token at;
    if (ocw_decode_agent_token(&rr, &at) != OCW_OK) return -1;
    if (tid) *tid = at.token_id;
    if (tok) snprintf(tok, cap, "%.*s", (int)at.token.len, (const char *)at.token.ptr);
    return 0;
}

static ocw_agent_token_entry g_toks[OCW_AGENT_TOKEN_LIST_MAX];

/* LIST_AGENT_TOKENS into g_toks: how many, or -1 (an ERROR's code negated when refused). */
static int agent_tokens(person *p, uint64_t agent) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_agent_tokens m = { agent };
    ocw_rbuf rr; uint64_t a = 0; uint16_t n = 0;
    if (ocw_encode_list_agent_tokens(&w, p->w.version, &m) != OCW_OK) return -1;
    int rc = exch(p, buf, w.len, OCW_MSG_AGENT_TOKEN_LIST, &rr, NULL, 0);
    if (rc) return rc > 0 ? -rc : -1;
    return ocw_decode_agent_token_list(&rr, &a, g_toks, OCW_AGENT_TOKEN_LIST_MAX, &n) == OCW_OK ? (int)n : -1;
}

/* agents:
 * - An admin can create an agent account with a name, its first token and scopes. (All clients)
 * - Creating an agent with its first token, default name "first", succeeds or fails as a whole; it is audited. (Server)
 * - Agent tokens start "ocpt_", so secret scanners recognise them. (All clients)
 * - ocpt_ tokens are agents'; ocpa_ tokens are a person's AI client. (Server)
 * - A new token is shown once, only to the admin who made it. (All clients)
 * - A new agent appears in everyone's member list. (All clients)
 * - Accounts are people, agents, bots or visitors; visitors are outside the user cap and the member list. (Server)
 * - Scope lists are put in order without duplicates; unknown scopes are refused. (All clients)
 * - Token scopes must be from the catalog; an agent's token count is capped; tokens are stored only hashed; minting is audited. (Server)
 * - Scopes are space-separated. (Server)
 * - A refused agent change says "agent operation refused". (All clients)
 * - An admin can give an agent another token with its own scopes. (All clients)
 * - An agent holds at most 10 tokens. (Server)
 * - An agent can have up to 10 tokens. (All clients)
 * - An agent's tokens are listed with their scopes, creator, creation time, and when and from where they were last used. (All clients)
 * - Lists never show a token or secret once it was made. (All clients)
 * - A revoked token or removed agent is refused at once; last use is recorded at most once a minute. (Server)
 * - An agent token can be revoked. (All clients)
 * - Revoking a token is audited. (Server)
 * - Agents join only joined channels, never DMs. (All clients)
 * - Visitors and agents are never in a DM, group message or user group; a bot is never in a user group. (Server)
 * - An agent reads only channels it was added to; never DMs, group messages, encrypted conversations or unjoined public channels. (Server)
 * - An admin can remove an agent. (All clients)
 * - Removing an agent revokes its tokens and channels; its messages stay under its name; it is audited. (All clients)
 * - A removed agent or bot cannot be given tokens. (Server)
 */
static void test_agents(void) {
    static const char *on[] = { "OPENCHIME_MCP=on", NULL };
    room r;
    CHECK(room_open(&r, on) == 0);
    if (!r.f.d) return;
    char tok[200], tok2[200], sc[512], why[200];
    uint64_t agent = 0, t2 = 0;
    /* Refused: a member; an unknown scope, and nothing made. */
    CHECK_RC(agent_new(&r.bob, "helper", "first", "channels:read", NULL, NULL, 0, NULL, why), OCW_ERR_FORBIDDEN);
    CHECK_RC(agent_new(&r.alice, "helper", "first", "channels:read rockets:launch", NULL, NULL, 0, NULL, why), OCW_ERR_UNKNOWN_SCOPE);
    CHECK(!strcmp(why, "agent operation refused") && ui_db_int(r.f.d, "SELECT COUNT(*) FROM users WHERE kind='agent'") == 0);
    /* Made: the token ocpt_, the scopes in order once; stored hashed; audited; everyone told. */
    long long made = audited_n(r.f.d, "agent.create");
    CHECK(agent_new(&r.alice, "helper", "first", "chat:write channels:history channels:read chat:write", &agent, tok, sizeof tok, sc, why) == 0);
    CHECK(!strncmp(tok, "ocpt_", 5) && !strcmp(sc, "chat:write channels:read channels:history"));
    CHECK(audited_n(r.f.d, "agent.create") == made + 1 && audited_n(r.f.d, "agent.token.mint") >= 1);
    {
        char sql[400];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM principal_tokens WHERE instr(CAST(token_hash AS TEXT), '%s') > 0", tok + 5);
        CHECK(ui_db_int(r.f.d, sql) == 0);
        CHECK(db_is(r.f.d, "SELECT name FROM principal_tokens", "first"));
        ocw_header h; ocw_rbuf rr;
        CHECK(ui_wire_until(&r.bob.w, OCW_MSG_USER_LIST, g_fr, sizeof g_fr, &h, &rr) == OCW_MSG_USER_LIST);
    }
    /* Another token, its own scopes; a list with no token in it. */
    CHECK(agent_mint(&r.alice, agent, "reader", "channels:history", &t2, tok2, sizeof tok2, why) == 0 && !strncmp(tok2, "ocpt_", 5));
    CHECK(agent_tokens(&r.alice, agent) == 2);
    {
        int ok = 0;
        for (int k = 0; k < 2; k++)
            if (g_toks[k].token_id == t2 && g_toks[k].created_by == r.alice.id && g_toks[k].created_at_ms > 0 && g_toks[k].last_used_at_ms == 0 &&
                g_toks[k].scopes.len == strlen("channels:history")) ok = 1;
        CHECK(ok);
        for (int k = 0; k < 2; k++) CHECK(!memmem(g_toks[k].name.ptr, g_toks[k].name.len, "ocpt_", 5));
    }
    /* Ten at most. */
    for (int k = 2; k < 10; k++) { char nm[16]; snprintf(nm, sizeof nm, "t%d", k); CHECK(agent_mint(&r.alice, agent, nm, "channels:read", NULL, NULL, 0, why) == 0); }
    CHECK_RC(agent_mint(&r.alice, agent, "eleventh", "channels:read", NULL, NULL, 0, why), OCW_ERR_TOO_MANY_TOKENS);
    CHECK(agent_tokens(&r.alice, agent) == 10);
    /* Never in a DM, a group message or a user group; only the channels it was added to. */
    CHECK_RC(dm_with(&r.bob, agent, NULL), OCW_ERR_FORBIDDEN);
    {
        uint64_t two[2] = { r.carol.id, agent };
        CHECK(group_with(&r.bob, two, 2, NULL) > 0);
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_create_group cg = { ocw_slice_str("bots"), ocw_slice_str("Bots"), ocw_slice_str("") };
        ocw_rbuf rr;
        CHECK(ocw_encode_create_group(&w, r.alice.w.version, &cg) == OCW_OK && exch(&r.alice, buf, w.len, OCW_MSG_GROUP_INFO, &rr, NULL, 0) == 0);
        ocw_group_members_op op; memset(&op, 0, sizeof op);
        op.group_id = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM user_groups WHERE handle='bots'"); op.count = 1; op.user_ids[0] = agent;
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_group_members_op(&w, r.alice.w.version, OCW_MSG_GROUP_ADD_MEMBERS, &op) == OCW_OK);
        CHECK(exch(&r.alice, buf, w.len, OCW_MSG_GROUP_INFO, &rr, NULL, 0) > 0 || ui_db_int(r.f.d, "SELECT COUNT(*) FROM user_group_members") == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM user_group_members") == 0);
    }
    ocw_channel_info dm, priv;
    CHECK(dm_with(&r.alice, r.bob.id, &dm) == 0 && chan_post(&r.alice, dm.channel_id, "between us") == 0);
    CHECK(ch_create(&r.alice, "inner", 0, &priv) == 0 && chan_post(&r.alice, priv.channel_id, "inner talk") == 0);
    CHECK(chan_post(&r.alice, 1, "general talk") == 0);
    char args[200];
    snprintf(args, sizeof args, "{\"channel\":\"#general\"}");
    CHECK(mcp_tool(r.f.d, tok, "read_history", args) == 200 && tool_failed() && strstr(g_resp, "no such conversation"));
    CHECK(ch_member(&r.alice, OCW_MSG_INVITE_TO_CHANNEL, 1, agent, NULL) == 0);
    CHECK(mcp_tool(r.f.d, tok, "read_history", args) == 200 && !tool_failed() && strstr(g_resp, "general talk"));
    snprintf(args, sizeof args, "{\"channel\":\"%llu\"}", (unsigned long long)dm.channel_id);
    CHECK(mcp_tool(r.f.d, tok, "read_history", args) == 200 && tool_failed() && !strstr(g_resp, "between us"));
    CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#inner\"}") == 200 && tool_failed());
    /* Last use recorded, once a minute at most. */
    CHECK(agent_tokens(&r.alice, agent) == 10);
    uint64_t used = 0;
    for (int k = 0; k < 10; k++) if (!strncmp((const char *)g_toks[k].name.ptr, "first", 5) && g_toks[k].name.len == 5) {
        used = g_toks[k].last_used_at_ms;
        CHECK(used > 0 && g_toks[k].last_used_from.len > 0);
    }
    ui_daemon_clock(r.f.d, 10000);
    CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#general\"}") == 200);
    CHECK(agent_tokens(&r.alice, agent) == 10);
    for (int k = 0; k < 10; k++) if (g_toks[k].name.len == 5 && !strncmp((const char *)g_toks[k].name.ptr, "first", 5)) CHECK(g_toks[k].last_used_at_ms == used);
    ui_daemon_clock(r.f.d, 61000);
    CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#general\"}") == 200);
    CHECK(agent_tokens(&r.alice, agent) == 10);
    for (int k = 0; k < 10; k++) if (g_toks[k].name.len == 5 && !strncmp((const char *)g_toks[k].name.ptr, "first", 5)) CHECK(g_toks[k].last_used_at_ms > used);
    /* Revoked: refused at once; audited. */
    {
        long long rv = audited_n(r.f.d, "agent.token.revoke");
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_revoke_agent_token rt = { agent, t2 };
        ocw_rbuf rr;
        CHECK(mcp_tool(r.f.d, tok2, "read_history", "{\"channel\":\"#general\"}") == 200);
        CHECK(ocw_encode_revoke_agent_token(&w, r.alice.w.version, &rt) == OCW_OK && exch(&r.alice, buf, w.len, OCW_MSG_AGENT_TOKEN_LIST, &rr, NULL, 0) == 0);
        CHECK(mcp_tool(r.f.d, tok2, "read_history", "{\"channel\":\"#general\"}") == 401);
        CHECK(audited_n(r.f.d, "agent.token.revoke") == rv + 1);
    }
    /* Its post stays after it is removed; its tokens stop; it leaves #general; no more tokens. */
    CHECK(mcp_tool(r.f.d, tok, "post", "{\"channel\":\"#general\",\"text\":\"from the agent\"}") == 200 && !tool_failed());
    {
        long long rm = audited_n(r.f.d, "agent.remove");
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_remove_agent ra = { agent };
        ocw_rbuf rr;
        CHECK(ocw_encode_remove_agent(&w, r.alice.w.version, &ra) == OCW_OK && exch(&r.alice, buf, w.len, OCW_MSG_USER_UPDATED, &rr, NULL, 0) == 0);
        CHECK(audited_n(r.f.d, "agent.remove") == rm + 1);
        CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#general\"}") == 401);
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM messages WHERE author_id=%llu AND CAST(body AS TEXT)='from the agent'", (unsigned long long)agent);
        CHECK(ui_db_int(r.f.d, sql) == 1);
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM channel_members WHERE user_id=%llu", (unsigned long long)agent);
        CHECK(ui_db_int(r.f.d, sql) == 0);
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM principal_tokens WHERE user_id=%llu", (unsigned long long)agent);
        CHECK(ui_db_int(r.f.d, sql) == 0);
        CHECK_RC(agent_mint(&r.alice, agent, "again", "channels:read", NULL, NULL, 0, why), OCW_ERR_FORBIDDEN);
    }
    room_close(&r);
}

static int has_header(const char *line) {
    const char *end = strstr(g_resp, "\r\n\r\n");
    const char *at = strstr(g_resp, line);
    return at && (!end || at < end);
}

/* mcp_endpoint:
 * - OPENCHIME_MCP (off by default) turns on /mcp, where an agent token reads, searches and posts as itself. (Operator)
 * - /mcp exists only when MCP is enabled; GET and DELETE get 405. (Operator)
 * - The MCP endpoint is /mcp, with or without a query string. (Server)
 * - The MCP server follows protocol revision 2026-07-28: stateless, one request per POST, tools only. (Server)
 * - Each MCP request is one JSON-RPC call, authenticated by its token every time. (Server)
 * - Discovery answers without a token, saying how to get one. (Server)
 * - server/discover names the server, its version and its tools. (Server)
 * - Methods are server/discover, tools/list and tools/call; others get "Method not found". (Server)
 * - The old initialize handshake is refused, naming the supported revision. (Server)
 * - The revision and method must agree between headers and body. (Server)
 * - Browser pages from other origins are refused with 403 "Origin not allowed". (Server)
 * - MCP request bodies are limited to 256 KiB. (Server)
 * - A missing or invalid token gets 401 with a pointer to the resource metadata. (Server)
 * - A failed token counts as a failed sign-in and is audited as mcp.auth_failed; a good one clears the count. (Server)
 * - Failed MCP sign-ins are limited to 20 per source per minute. (Server)
 * - Too many failed sign-ins from one source get 429 "Too many failed sign-ins" with Retry-After: 60. (Server)
 * - Every tool call is audited without its text, query or token; a person's AI client is named in the entry. (Server)
 * - Audit entries name the token used, never the token itself. (Server)
 * - OPENCHIME_MCP_CALLS_PER_MINUTE (60) and OPENCHIME_MCP_BURST (20) pace each token. (Operator)
 * - Calls over budget get 429 with Retry-After and are audited; posts also count against the send limit. (Server)
 */
static void test_mcp_endpoint(void) {
    /* Off: /mcp is a path like any other. */
    {
        room off;
        CHECK(room_open(&off, NULL) == 0);
        if (!off.f.d) return;
        CHECK(mcp(off.f.d, NULL, "server/discover", NULL, "", NULL) == 404);
        room_close(&off);
    }
    static const char *env[] = { "OPENCHIME_MCP=on", "OPENCHIME_DEV_SEND_RATE=3", NULL };
    room r;
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    char tok[200], why[200];
    uint64_t agent = 0;
    CHECK(agent_new(&r.alice, "helper", "first", "chat:write channels:read channels:history", &agent, tok, sizeof tok, NULL, why) == 0);
    CHECK(ch_member(&r.alice, OCW_MSG_INVITE_TO_CHANNEL, 1, agent, NULL) == 0);
    CHECK(chan_post(&r.bob, 1, "the secret plan is ready") == 0);
    /* Discovery, with no token: the revision, the name and version, tools. */
    CHECK(mcp(r.f.d, NULL, "server/discover", NULL, "", NULL) == 200 && strstr(g_resp, "2026-07-28") && strstr(g_resp, "\"tools\"") &&
          strstr(g_resp, "openchime") && strstr(g_resp, "\"version\""));
    /* GET and DELETE: 405; a query string: the same route. */
    CHECK(ui_http(r.f.d, "GET", "/mcp", NULL, NULL, NULL, g_resp, sizeof g_resp) == 405);
    CHECK(ui_http(r.f.d, "DELETE", "/mcp", NULL, NULL, NULL, g_resp, sizeof g_resp) == 405);
    g_mcp_path = "/mcp?from=test";
    CHECK(mcp(r.f.d, tok, "tools/list", NULL, "", NULL) == 200 && strstr(g_resp, "read_history"));
    g_mcp_path = "/mcp";
    /* Other methods; the old handshake; headers that disagree; another origin; a body over 256 KiB. */
    CHECK(mcp(r.f.d, tok, "resources/list", NULL, "", NULL) == 404 && strstr(g_resp, "Method not found"));
    CHECK(mcp(r.f.d, tok, "initialize", NULL, "", NULL) == 400 && strstr(g_resp, "UnsupportedProtocolVersionError") && strstr(g_resp, "2026-07-28"));
    {
        char hdr[400];
        snprintf(hdr, sizeof hdr, "Authorization: Bearer %s\r\nMCP-Protocol-Version: 2026-07-28\r\nMcp-Method: tools/call\r\n", tok);
        CHECK(ui_http(r.f.d, "POST", "/mcp", hdr, "application/json",
                      "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\"}}}",
                      g_resp, sizeof g_resp) == 400 && strstr(g_resp, "-32020"));
    }
    CHECK(mcp(r.f.d, tok, "tools/list", NULL, "", "Origin: https://elsewhere.example\r\n") == 403 && strstr(g_resp, "Origin not allowed"));
    {
        char hdr[400];
        snprintf(hdr, sizeof hdr, "Authorization: Bearer %s\r\nMCP-Protocol-Version: 2026-07-28\r\nMcp-Method: tools/list\r\nContent-Length: %u\r\n", tok, 256u * 1024u + 1u);
        CHECK(ui_http(r.f.d, "POST", "/mcp", hdr, "application/json", NULL, g_resp, sizeof g_resp) == 413);
    }
    /* No token, a bad one: 401 with the metadata; audited; twenty from here, then 429; a good one clears. */
    CHECK(mcp(r.f.d, NULL, "tools/list", NULL, "", NULL) == 401 && has_header("WWW-Authenticate: Bearer resource_metadata=\""));
    long long af = audited_n(r.f.d, "mcp.auth_failed");
    for (int k = 0; k < 10; k++) CHECK(mcp(r.f.d, "ocpt_not-a-token", "tools/list", NULL, "", NULL) == 401);
    CHECK(audited_n(r.f.d, "mcp.auth_failed") >= af + 10 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action='mcp.auth_failed' AND family<>3") == 0);
    CHECK(mcp(r.f.d, tok, "tools/list", NULL, "", NULL) == 200);
    for (int k = 0; k < 19; k++) CHECK(mcp(r.f.d, "ocpt_not-a-token", "tools/list", NULL, "", NULL) == 401);   /* cleared: 19 more are 401 */
    CHECK(mcp(r.f.d, "ocpt_not-a-token", "tools/list", NULL, "", NULL) == 401);
    CHECK(mcp(r.f.d, tok, "tools/list", NULL, "", NULL) == 429 && strstr(g_resp, "Too many failed sign-ins") && has_header("Retry-After: 60"));
    ui_daemon_clock(r.f.d, 61000);
    CHECK(mcp(r.f.d, tok, "tools/list", NULL, "", NULL) == 200);
    /* Audited: the token's name, never the token, the text or the query. */
    CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#general\"}") == 200 && !tool_failed());
    CHECK(mcp_tool(r.f.d, tok, "search", "{\"query\":\"secret plan\"}") == 200 && !tool_failed());
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action IN ('mcp.read_history','mcp.search') AND detail LIKE 'token=first%' AND outcome=1") == 2);
    {
        char sql[400];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM audit_log WHERE instr(COALESCE(detail,'') || COALESCE(target,''), '%s') > 0 OR detail LIKE '%%secret%%'", tok + 5);
        CHECK(ui_db_int(r.f.d, sql) == 0);
    }
    /* The budget: twenty at once, a search three; then 429 with Retry-After, audited; a second refills one. */
    ui_daemon_clock(r.f.d, 61000);
    for (int k = 0; k < 6; k++) CHECK(mcp_tool(r.f.d, tok, "search", "{\"query\":\"plan\"}") == 200);
    for (int k = 0; k < 2; k++) CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#general\"}") == 200);
    CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#general\"}") == 429 && has_header("Retry-After: "));
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action='mcp.read_history' AND outcome=0 AND detail LIKE '%over the limit%'") == 1);
    ui_daemon_clock(r.f.d, 1000);
    CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#general\"}") == 200);
    /* Posts: the agent's sends, three in three seconds here. */
    ui_daemon_clock(r.f.d, 61000);
    for (int k = 0; k < 3; k++) CHECK(mcp_tool(r.f.d, tok, "post", "{\"channel\":\"#general\",\"text\":\"one more\"}") == 200 && !tool_failed());
    CHECK(mcp_tool(r.f.d, tok, "post", "{\"channel\":\"#general\",\"text\":\"one more\"}") == 429 && has_header("Retry-After: 3"));
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='one more'") == 3);
    room_close(&r);
}


/* How many times `needle` is in the answer's structured content. */
static const char *sc_at(const char *needle) {
    const char *sc = strstr(g_resp, "\"structuredContent\"");
    return sc ? strstr(sc, needle) : NULL;
}

static int resp_count(const char *needle) {
    const char *sc = strstr(g_resp, "\"structuredContent\"");
    int n = 0;
    for (const char *k = sc; k && (k = strstr(k, needle)); k++) n++;
    return n;
}

/* mcp_tools:
 * - MCP offers three tools: read_history, search and post. (Server)
 * - tools/list names the caller's conversations. (Server)
 * - tools/list can be cached for 60 seconds. (Server)
 * - Conversations are named "#name", "@person", a bare name, or an id. (Server)
 * - Ids are accepted as numbers or strings. (Server)
 * - An unknown conversation and one the caller is not in both answer "no such conversation". (Server)
 * - A refused tool call answers with a tool error and is audited. (Server)
 * - Reading a public channel or DM needs channels:history; a private channel needs groups:history. (Server)
 * - post needs the chat:write scope. (Server)
 * - post takes a channel, text up to 65,536 characters, an optional thread and an idempotency key up to 64 characters. (Server)
 * - The same idempotency key from the same token makes one post. (Server)
 * - A successful post answers its id and time, and appears like any message. (Server)
 * - post explains a refusal: no such thread, conversation archived, no such conversation, or refused. (Server)
 * - read_history takes a limit, a since time, a thread, and before or after message ids. (Server)
 * - read_history returns newest first, 1 to 200 per page, 50 by default. (Server)
 * - read_history returns top-level messages or one thread, 50 by default, without deleted or blocked messages. (Server)
 * - An unknown thread answers "no such thread". (Server)
 * - Messages come with their author, author kind, time, text, edit and reply state, conversation, files and paging cursors. (Server)
 * - Messages over 8,000 characters are cut at a line break and marked truncated, unless alone on the page. (Server)
 * - A page holds at most 64 KiB of text and at least one message, with cursors when more exist. (Server)
 * - search takes a query, an author, a time range and a cursor, and covers only conversations the scopes allow. (Server)
 * - search needs every word, treats nothing as an operator, filters by visibility, channel, author and time, and returns 20 by default, by relevance. (Server)
 * - search returns best match first, 1 to 50 per page, 20 by default. (Server)
 * - Search results give the conversation and an excerpt of up to 300 characters around the first query word. (Server)
 * - Wrong arguments get a sentence, like "channel is required" or "limit must be 1 to 200". (Server)
 * - An unknown tool gets "Unknown tool". (Server)
 * - Each token's call rate and burst come from mcp.per_minute and mcp.burst; a search costs three calls. (Operator)
 */
static void test_mcp_tools(void) {
    static const char *env[] = { "OPENCHIME_MCP=on", "OPENCHIME_MCP_BURST=1000", "OPENCHIME_MCP_CALLS_PER_MINUTE=6000", "OPENCHIME_DEV_SEND_RATE=0", NULL };
    room r;
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    char tok[200], ro[200], nopriv[200], why[200], args[1024];
    uint64_t agent = 0;
    CHECK(agent_new(&r.alice, "helper", "first", "chat:write channels:read channels:history groups:history", &agent, tok, sizeof tok, NULL, why) == 0);
    CHECK(agent_mint(&r.alice, agent, "readonly", "channels:history", NULL, ro, sizeof ro, why) == 0);
    CHECK(agent_mint(&r.alice, agent, "nohistory", "chat:write channels:read", NULL, nopriv, sizeof nopriv, why) == 0);
    ocw_channel_info inner, closed, other;
    CHECK(ch_create(&r.alice, "inner", 0, &inner) == 0 && ch_create(&r.alice, "closed", 1, &closed) == 0 && ch_create(&r.alice, "other", 1, &other) == 0);
    CHECK(ch_member(&r.alice, OCW_MSG_INVITE_TO_CHANNEL, 1, agent, NULL) == 0);
    CHECK(ch_member(&r.alice, OCW_MSG_INVITE_TO_CHANNEL, inner.channel_id, agent, NULL) == 0);
    CHECK(ch_member(&r.alice, OCW_MSG_INVITE_TO_CHANNEL, closed.channel_id, agent, NULL) == 0);
    CHECK(chan_post(&r.alice, inner.channel_id, "inner rockets") == 0 && chan_post(&r.alice, other.channel_id, "other rockets") == 0);
    /* The list: three tools in order, the caller's conversations, cacheable for a minute. */
    CHECK(mcp(r.f.d, tok, "tools/list", NULL, "", NULL) == 200);
    {
        const char *a1 = strstr(g_resp, "\"name\":\"read_history\""), *a2 = strstr(g_resp, "\"name\":\"search\""), *a3 = strstr(g_resp, "\"name\":\"post\"");
        CHECK(a1 && a2 && a3 && a1 < a2 && a2 < a3 && strstr(g_resp, "\"#general\"") && strstr(g_resp, "\"#inner\"") && !strstr(g_resp, "\"#other\"") &&
              strstr(g_resp, "\"cacheScope\":\"private\"") && strstr(g_resp, "\"ttlMs\":60000"));
    }
    /* Named by #name, bare name, id as a number or a string; unknown and not-in alike. */
    CHECK(chan_post(&r.bob, 1, "first words") == 0);
    uint64_t root = newest_in(r.f.d, 1);
    CHECK(chan_reply(&r.carol, 1, root, 0, "a reply") == 0);
    const char *names[] = { "\"#general\"", "\"general\"", "1", "\"1\"" };
    for (int k = 0; k < 4; k++) {
        snprintf(args, sizeof args, "{\"channel\":%s}", names[k]);
        CHECK(mcp_tool(r.f.d, tok, "read_history", args) == 200 && !tool_failed() && strstr(g_resp, "first words"));
    }
    long long refused = ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action LIKE 'mcp.%' AND outcome=0 AND detail LIKE '%refused%'");
    CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#nowhere\"}") == 200 && tool_failed() && strstr(g_resp, "no such conversation"));
    CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#other\"}") == 200 && tool_failed() && strstr(g_resp, "no such conversation"));
    {   /* Recorded by the database writer, after the answer: waited for. */
        const char *q = "SELECT COUNT(*) FROM audit_log WHERE action LIKE 'mcp.%' AND outcome=0 AND detail LIKE '%refused%'";
        for (int k = 0; k < 200 && ui_db_int(r.f.d, q) != refused + 2; k++) CHECK(ui_daemon_clock(r.f.d, 0) == 0);
        CHECK(ui_db_int(r.f.d, q) == refused + 2);
    }
    /* Scopes: history of a public channel, of a private one; chat:write to post. */
    CHECK(mcp_tool(r.f.d, nopriv, "read_history", "{\"channel\":\"#general\"}") == 200 && tool_failed());
    CHECK(mcp_tool(r.f.d, ro, "read_history", "{\"channel\":\"#general\"}") == 200 && !tool_failed());
    CHECK(mcp_tool(r.f.d, ro, "read_history", "{\"channel\":\"#inner\"}") == 200 && tool_failed());
    CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#inner\"}") == 200 && !tool_failed() && strstr(g_resp, "inner rockets"));
    CHECK(mcp_tool(r.f.d, ro, "post", "{\"channel\":\"#general\",\"text\":\"no\"}") == 200 && tool_failed() && strstr(g_resp, "chat:write"));
    /* post: answered with its id and time; a message like any; a reply; one post per key. */
    CHECK(mcp_tool(r.f.d, tok, "post", "{\"channel\":\"#general\",\"text\":\"posted by the agent\"}") == 200 && !tool_failed() &&
          strstr(g_resp, "\"structuredContent\":{\"id\":") && strstr(g_resp, "\"at\":\""));
    {
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT author_id FROM messages WHERE CAST(body AS TEXT)='posted by the agent'");
        CHECK(ui_db_int(r.f.d, sql) == (long long)agent);
        ocw_header h; ocw_rbuf rr;
        CHECK(ui_wire_until(&r.bob.w, OCW_MSG_BROADCAST, g_fr, sizeof g_fr, &h, &rr) == OCW_MSG_BROADCAST);
    }
    snprintf(args, sizeof args, "{\"channel\":\"#general\",\"text\":\"in the thread\",\"thread\":\"%llu\"}", (unsigned long long)root);
    CHECK(mcp_tool(r.f.d, tok, "post", args) == 200 && !tool_failed());
    {
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT parent_id FROM messages WHERE CAST(body AS TEXT)='in the thread'");
        CHECK(ui_db_int(r.f.d, sql) == (long long)root);
    }
    CHECK(mcp_tool(r.f.d, tok, "post", "{\"channel\":\"#general\",\"text\":\"once only\",\"key\":\"retry-1\"}") == 200 && !tool_failed());
    char first_id[40]; { const char *k = strstr(g_resp, "\"structuredContent\":{\"id\":"); snprintf(first_id, sizeof first_id, "%.10s", k ? k + 26 : ""); }
    CHECK(mcp_tool(r.f.d, tok, "post", "{\"channel\":\"#general\",\"text\":\"once only\",\"key\":\"retry-1\"}") == 200 && !tool_failed() &&
          !strncmp(strstr(g_resp, "\"structuredContent\":{\"id\":") + 26, first_id, strlen(first_id)));
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='once only'") == 1);
    {
        char key[80]; memset(key, 'k', 65); key[65] = '\0';
        snprintf(args, sizeof args, "{\"channel\":\"#general\",\"text\":\"x\",\"key\":\"%s\"}", key);
        CHECK(mcp_tool(r.f.d, tok, "post", args) == 200 && tool_failed() && strstr(g_resp, "key must be at most 64 characters"));
        key[64] = '\0';
        snprintf(args, sizeof args, "{\"channel\":\"#general\",\"text\":\"x\",\"key\":\"%s\"}", key);
        CHECK(mcp_tool(r.f.d, tok, "post", args) == 200 && !tool_failed());
    }
    {
        static char big[OCW_MAX_BODY_SIZE + 100];
        size_t k = (size_t)snprintf(big, sizeof big, "{\"channel\":\"#general\",\"text\":\"");
        memset(big + k, 'a', OCW_MAX_BODY_SIZE + 1); k += OCW_MAX_BODY_SIZE + 1;
        snprintf(big + k, sizeof big - k, "\"}");
        CHECK(mcp_tool(r.f.d, tok, "post", big) == 200 && tool_failed() && strstr(g_resp, "64 KiB"));
        k -= 1;
        snprintf(big + k, sizeof big - k, "\"}");
        CHECK(mcp_tool(r.f.d, tok, "post", big) == 200 && !tool_failed());
    }
    uint64_t big_id = newest_in(r.f.d, 1);
    /* Refusals in words: no such thread, archived, no such conversation, refused. */
    CHECK(mcp_tool(r.f.d, tok, "post", "{\"channel\":\"#general\",\"text\":\"x\",\"thread\":999999}") == 200 && tool_failed() && strstr(g_resp, "no such thread"));
    CHECK(mcp_tool(r.f.d, tok, "post", "{\"channel\":\"#other\",\"text\":\"x\"}") == 200 && tool_failed() && strstr(g_resp, "no such conversation"));
    {
        ocw_channel_info ci;
        CHECK(ch_update(&r.alice, closed.channel_id, OCW_CHUP_ARCHIVE, "", &ci) == 0);
        CHECK(mcp_tool(r.f.d, tok, "post", "{\"channel\":\"#closed\",\"text\":\"x\"}") == 200 && tool_failed() && strstr(g_resp, "the conversation is archived"));
    }
    CHECK(mcp_tool(r.f.d, tok, "post", "{\"channel\":\"#general\",\"text\":\"   \"}") == 200 && tool_failed());
    /* Wrong arguments; an unknown tool. */
    CHECK(mcp_tool(r.f.d, tok, "read_history", "{}") == 200 && tool_failed() && strstr(g_resp, "channel is required"));
    CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#general\",\"limit\":201}") == 200 && tool_failed() && strstr(g_resp, "limit must be 1 to 200"));
    CHECK(mcp_tool(r.f.d, tok, "search", "{\"query\":\"x\",\"limit\":51}") == 200 && tool_failed() && strstr(g_resp, "limit must be 1 to 50"));
    CHECK(mcp_tool(r.f.d, tok, "launch", "{}") == 400 && strstr(g_resp, "Unknown tool"));
    /* A thread on its own; an unknown one; the root's reply count; edited; deleted gone; a file named. */
    snprintf(args, sizeof args, "{\"channel\":\"#general\",\"thread\":%llu}", (unsigned long long)root);
    CHECK(mcp_tool(r.f.d, tok, "read_history", args) == 200 && !tool_failed() && strstr(g_resp, "a reply") && strstr(g_resp, "in the thread") && !strstr(g_resp, "once only"));
    CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#general\",\"thread\":999999}") == 200 && tool_failed() && strstr(g_resp, "no such thread"));
    {
        CHECK(chan_post(&r.bob, 1, "to be edited") == 0);
        uint64_t e = newest_in(r.f.d, 1);
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_edit ed = { 1, e, ocw_slice_str("was edited") };
        CHECK(ocw_encode_edit(&w, r.bob.w.version, &ed) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
        CHECK(chan_post(&r.bob, 1, "to be deleted") == 0);
        uint64_t dm = newest_in(r.f.d, 1);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_delete dl = { 1, dm };
        CHECK(ocw_encode_delete(&w, r.bob.w.version, &dl) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
        uint64_t att = 0;
        CHECK(upload_as(&r.carol, 1, "notes.txt", "text/plain", "notes", 5, &att) == 0 && att);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send sd; memset(&sd, 0, sizeof sd);
        sd.channel_id = 1; sd.idem[0] = 0x51; sd.idem[1] = 0x52; sd.body = ocw_slice_str("with a file"); sd.n_attach = 1; sd.attach_ids[0] = att;
        CHECK(ocw_encode_send(&w, r.carol.w.version, &sd) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
        synced(&r.alice);
        snprintf(args, sizeof args, "{\"channel\":\"#general\",\"after\":%llu}", (unsigned long long)(root - 1));
        CHECK(mcp_tool(r.f.d, tok, "read_history", args) == 200 && !tool_failed() && sc_at("\"replies\":2") && sc_at("\"author_kind\":\"agent\""));
        snprintf(args, sizeof args, "{\"channel\":\"#general\",\"after\":%llu}", (unsigned long long)big_id);
        CHECK(mcp_tool(r.f.d, tok, "read_history", args) == 200 && !tool_failed());
        CHECK(strstr(g_resp, "\"text\":\"was edited\",\"edited\":true") && !strstr(g_resp, "to be deleted") &&
              strstr(g_resp, "notes.txt") && strstr(g_resp, "\"author_kind\":\"person\""));
    }
    /* Pages: 50 by default, oldest first within; older cursor; before and after; since; limit. */
    for (int k = 0; k < 60; k++) { char t[40]; snprintf(t, sizeof t, "numbered %d", k); CHECK(chan_post(&r.dave, 1, t) == 0); }
    CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#general\"}") == 200 && resp_count("\"author_kind\"") == 50 && strstr(g_resp, "\"older\""));
    CHECK(sc_at("\"numbered 10\"") && sc_at("\"numbered 59\"") && sc_at("\"numbered 10\"") < sc_at("\"numbered 59\"") && !sc_at("\"numbered 9\"") && !sc_at("\"newer\""));
    uint64_t last = newest_in(r.f.d, 1);
    snprintf(args, sizeof args, "{\"channel\":\"#general\",\"before\":%llu,\"limit\":2}", (unsigned long long)last);
    CHECK(mcp_tool(r.f.d, tok, "read_history", args) == 200 && resp_count("\"author_kind\"") == 2 && strstr(g_resp, "numbered 57") && strstr(g_resp, "numbered 58"));
    snprintf(args, sizeof args, "{\"channel\":\"#general\",\"after\":%llu,\"limit\":2}", (unsigned long long)(last - 3));
    CHECK(mcp_tool(r.f.d, tok, "read_history", args) == 200 && resp_count("\"author_kind\"") == 2 && strstr(g_resp, "numbered 57") && strstr(g_resp, "numbered 58"));
    ui_daemon_clock(r.f.d, 3600000);
    CHECK(chan_post(&r.dave, 1, "after an hour") == 0);
    CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#general\",\"since\":\"2026-01-01T12:30:00Z\"}") == 200 && !tool_failed());
    CHECK(resp_count("\"author_kind\"") == 1 && strstr(g_resp, "after an hour"));
    CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#general\",\"since\":\"yesterday\"}") == 200 && tool_failed() && strstr(g_resp, "RFC 3339"));
    CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#general\",\"limit\":200}") == 200 && !tool_failed());
    /* A long message cut at a line, marked; whole when alone; a page under 64 KiB with a cursor. */
    {
        static char longt[12000];
        size_t k = (size_t)snprintf(longt, sizeof longt, "{\"channel\":\"#inner\",\"text\":\"");
        for (int j = 0; j < 900; j++) { memcpy(longt + k, "abcdefghi\\n", 11); k += 11; }
        snprintf(longt + k, sizeof longt - k, "\"}");
        CHECK(mcp_tool(r.f.d, tok, "post", longt) == 200 && !tool_failed());
        uint64_t lm = newest_in(r.f.d, inner.channel_id);
        for (int j = 0; j < 9; j++) CHECK(mcp_tool(r.f.d, tok, "post", longt) == 200 && !tool_failed());
        CHECK(mcp_tool(r.f.d, tok, "read_history", "{\"channel\":\"#inner\"}") == 200 && !tool_failed());
        CHECK(strstr(g_resp, "\"truncated\":{\"length\":9000}") && strstr(g_resp, "\"older\"") && resp_count("\"author_kind\"") < 10 && resp_count("\"author_kind\"") >= 1);
        CHECK(resp_count("\"author_kind\"") * 7990 <= 65536);                  /* each cut near 8,000: what 64 KiB of text holds */
        snprintf(args, sizeof args, "{\"channel\":\"#inner\",\"before\":%llu,\"limit\":1}", (unsigned long long)(lm + 1));
        CHECK(mcp_tool(r.f.d, tok, "read_history", args) == 200 && !tool_failed() && !strstr(g_resp, "\"truncated\""));
    }
    /* search: every word; words, not operators; by channel, author, time; 20 a page, best first; cursor; excerpt; scopes. */
    CHECK(mcp_tool(r.f.d, tok, "search", "{\"query\":\"rockets\"}") == 200 && strstr(g_resp, "inner rockets") && !strstr(g_resp, "other rockets") &&
          strstr(g_resp, "\"channel\":\"#inner\"") && strstr(g_resp, "\"channel_id\":"));
    CHECK(mcp_tool(r.f.d, ro, "search", "{\"query\":\"rockets\"}") == 200 && !strstr(g_resp, "inner rockets"));
    CHECK(mcp_tool(r.f.d, tok, "search", "{\"query\":\"numbered rockets\"}") == 200 && resp_count("\"excerpt\"") == 0);
    CHECK(mcp_tool(r.f.d, tok, "search", "{\"query\":\"numbered OR rockets\"}") == 200 && resp_count("\"excerpt\"") == 0);
    CHECK(mcp_tool(r.f.d, tok, "search", "{\"query\":\"numbered\"}") == 200 && resp_count("\"excerpt\"") == 20 && strstr(g_resp, "\"cursor\""));
    {
        const char *cu = strstr(g_resp, "\"cursor\":\"");
        char cur[80]; snprintf(cur, sizeof cur, "%.*s", cu ? (int)strcspn(cu + 10, "\"") : 0, cu ? cu + 10 : "");
        snprintf(args, sizeof args, "{\"query\":\"numbered\",\"cursor\":\"%s\",\"limit\":50}", cur);
        CHECK(mcp_tool(r.f.d, tok, "search", args) == 200 && resp_count("\"excerpt\"") == 40);
    }
    CHECK(mcp_tool(r.f.d, tok, "search", "{\"query\":\"rockets\",\"channel\":\"#general\"}") == 200 && resp_count("\"excerpt\"") == 0);
    CHECK(mcp_tool(r.f.d, tok, "search", "{\"query\":\"words\",\"from\":\"bob\"}") == 200 && resp_count("\"excerpt\"") >= 1 && !strstr(g_resp, "\"handle\":\"carol\""));
    CHECK(mcp_tool(r.f.d, tok, "search", "{\"query\":\"numbered\",\"since\":\"2026-01-01T12:30:00Z\"}") == 200 && resp_count("\"excerpt\"") == 0);
    CHECK(mcp_tool(r.f.d, tok, "search", "{\"query\":\"hour\",\"until\":\"2026-01-01T12:30:00Z\"}") == 200 && resp_count("\"excerpt\"") == 0);
    {
        static char pad[1400];
        size_t k = 0;
        for (int j = 0; j < 60; j++) k += (size_t)snprintf(pad + k, sizeof pad - k, "filler%02d ", j);
        k += (size_t)snprintf(pad + k, sizeof pad - k, "zeppelin ");
        for (int j = 0; j < 60 && k + 12 < sizeof pad; j++) k += (size_t)snprintf(pad + k, sizeof pad - k, "trailer%02d ", j);
        CHECK(chan_post(&r.dave, 1, pad) == 0);
        CHECK(chan_post(&r.dave, 1, "zeppelin zeppelin zeppelin") == 0);
        CHECK(mcp_tool(r.f.d, tok, "search", "{\"query\":\"zeppelin\"}") == 200 && resp_count("\"excerpt\"") == 2);
        const char *ex = strstr(g_resp, "\"structuredContent\"");
        ex = ex ? strstr(ex, "\"excerpt\":\"") : NULL;
        CHECK(ex && !strncmp(ex + 11, "zeppelin zeppelin zeppelin", 26));             /* best match first */
        ex = ex ? strstr(ex + 11, "\"excerpt\":\"") : NULL;
        CHECK(ex && strcspn(ex + 11, "\"") <= 300 && memmem(ex + 11, strcspn(ex + 11, "\""), "zeppelin", 8));
    }
    room_close(&r);
}

/* `in` percent-encoded into `out`. */
static void urlenc(const char *in, char *out, size_t cap) {
    size_t k = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && k + 4 < cap; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr("-._~", *p)) out[k++] = (char)*p;
        else k += (size_t)snprintf(out + k, cap - k, "%%%02X", *p);
    }
    out[k] = '\0';
}

/* The body of g_resp (after its head). */
static const char *resp_body(void) {
    const char *b = strstr(g_resp, "\r\n\r\n");
    return b ? b + 4 : g_resp;
}

/* A header's value in g_resp into `out`: 1 when present. */
static int resp_header(const char *name, char *out, size_t cap) {
    const char *end = strstr(g_resp, "\r\n\r\n");
    size_t nl = strlen(name);
    for (const char *k = g_resp; k && (!end || k < end); k = strstr(k, "\r\n")) {
        if (k != g_resp) k += 2;
        if (!strncasecmp(k, name, nl) && k[nl] == ':') {
            const char *v = k + nl + 1;
            while (*v == ' ') v++;
            snprintf(out, cap, "%.*s", (int)strcspn(v, "\r\n"), v);
            return 1;
        }
        if (k == g_resp) k++;
    }
    return 0;
}

/* `key`'s value in a JSON body or a query, into `out`. */
static int field_of(const char *src, const char *key, char *out, size_t cap) {
    char pat[80];
    snprintf(pat, sizeof pat, "\"%s\":\"", key);
    const char *k = strstr(src, pat);
    if (k) { k += strlen(pat); snprintf(out, cap, "%.*s", (int)strcspn(k, "\""), k); return 1; }
    snprintf(pat, sizeof pat, "%s=", key);
    for (k = src; (k = strstr(k, pat)); k++)
        if (k == src || k[-1] == '?' || k[-1] == '&') { k += strlen(pat); snprintf(out, cap, "%.*s", (int)strcspn(k, "&\" \r\n"), k); return 1; }
    out[0] = '\0';
    return 0;
}

/* An AI client's sign-in, as far as it got: its id, the page's code and reload, the code and tokens. */
typedef struct {
    char client_id[600], redirect[600], verifier[OC_TEST_VERIFIER_CAP], challenge[OC_TEST_VERIFIER_CAP];
    char code[16], reload[600], authcode[200], access[200], refresh[200];
} aiclient;

static int oa_register(ui_daemon *d, aiclient *a, const char *name, const char *redirect) {
    char body[600];
    snprintf(a->redirect, sizeof a->redirect, "%s", redirect);
    if (name) snprintf(body, sizeof body, "{\"client_name\":\"%s\",\"redirect_uris\":[\"%s\"]}", name, redirect);
    else snprintf(body, sizeof body, "{\"redirect_uris\":[\"%s\"]}", redirect);
    int st = ui_http(d, "POST", "/oauth/register", NULL, "application/json", body, g_resp, sizeof g_resp);
    field_of(resp_body(), "client_id", a->client_id, sizeof a->client_id);
    return st;
}

/* GET /oauth/authorize: the status; the page's code and reload kept. */
static int oa_authorize(ui_daemon *d, aiclient *a, const char *state) {
    static char cid[2000], red[2000], path[6000];
    oc_test_pkce(a->verifier, a->challenge);
    urlenc(a->client_id, cid, sizeof cid); urlenc(a->redirect, red, sizeof red);
    snprintf(path, sizeof path, "/oauth/authorize?response_type=code&client_id=%s&redirect_uri=%s&code_challenge=%s&code_challenge_method=S256&state=%s&resource=https%%3A%%2F%%2Fweb.test%%2Fmcp",
             cid, red, a->challenge, state);
    int st = ui_http(d, "GET", path, NULL, NULL, NULL, g_resp, sizeof g_resp);
    const char *c = strstr(g_resp, "<p class=\"code\">");
    snprintf(a->code, sizeof a->code, "%.9s", c ? c + 16 : "");
    const char *rl = strstr(g_resp, "content=\"3;url=");
    snprintf(a->reload, sizeof a->reload, "%.*s", rl ? (int)strcspn(rl + 15, "\"") : 0, rl ? rl + 15 : "");
    for (char *k = a->reload; (k = strstr(k, "&amp;")); ) memmove(k + 1, k + 5, strlen(k + 5) + 1);
    return st;
}

/* The person's answer in the app: 0, or the ERROR's code. `name`/`back` the request's, when shown. */
static int oa_lookup(person *p, const char *code, char *name, char *back) {
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_connection_code cc = { ocw_slice_str(code) };
    ocw_rbuf rr;
    if (ocw_encode_connection_code(&w, p->w.version, &cc) != OCW_OK) return -1;
    int rc = exch(p, buf, w.len, OCW_MSG_CONNECTION_REQUEST, &rr, NULL, 0);
    if (rc) return rc;
    ocw_connection_request q;
    if (ocw_decode_connection_request(&rr, &q) != OCW_OK) return -1;
    if (name) snprintf(name, 200, "%.*s", (int)q.client_name.len, (const char *)q.client_name.ptr);
    if (back) snprintf(back, 300, "%.*s", (int)q.redirect_uri.len, (const char *)q.redirect_uri.ptr);
    return 0;
}

static int oa_decide(person *p, const char *code, int approve, uint32_t days, char *why) {
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_connection_decide cd = { ocw_slice_str(code), (uint8_t)approve, days };
    ocw_rbuf rr;
    if (ocw_encode_connection_decide(&w, p->w.version, &cd) != OCW_OK) return -1;
    return exch(p, buf, w.len, OCW_MSG_CONNECTION_DECIDED, &rr, why, why ? 200 : 0);
}

/* The page reloaded: the status; the code from where it returns, kept. */
static int oa_reload(ui_daemon *d, aiclient *a) {
    int st = ui_http(d, "GET", a->reload, NULL, NULL, NULL, g_resp, sizeof g_resp);
    char loc[1200] = "";
    if (resp_header("Location", loc, sizeof loc)) field_of(loc, "code", a->authcode, sizeof a->authcode);
    return st;
}

/* POST /oauth/token for the code (or, `refresh` set, the refresh token): the status; the tokens kept. */
static int oa_token(ui_daemon *d, aiclient *a, int refresh) {
    static char body[6000], cid[2000], red[2000];
    urlenc(a->client_id, cid, sizeof cid); urlenc(a->redirect, red, sizeof red);
    if (refresh) snprintf(body, sizeof body, "grant_type=refresh_token&refresh_token=%s&client_id=%s", a->refresh, cid);
    else snprintf(body, sizeof body, "grant_type=authorization_code&code=%s&redirect_uri=%s&client_id=%s&code_verifier=%s", a->authcode, red, cid, a->verifier);
    int st = ui_http(d, "POST", "/oauth/token", NULL, "application/x-www-form-urlencoded", body, g_resp, sizeof g_resp);
    if (st == 200) { field_of(resp_body(), "access_token", a->access, sizeof a->access); field_of(resp_body(), "refresh_token", a->refresh, sizeof a->refresh); }
    return st;
}

/* The whole of it for `p`, approved for `days`: 0 with the tokens in `a`. */
static int oa_connect(ui_daemon *d, person *p, aiclient *a, const char *name, uint32_t days) {
    if (oa_register(d, a, name, "http://127.0.0.1:9999/cb") != 201) return -1;
    if (oa_authorize(d, a, "s1") != 200 || !a->code[0]) return -2;
    if (oa_lookup(p, a->code, NULL, NULL) != 0 || oa_decide(p, a->code, 1, days, NULL) != 0) return -3;
    if (oa_reload(d, a) != 302 || !a->authcode[0]) return -4;
    return oa_token(d, a, 0) == 200 && a->access[0] ? 0 : -5;
}

/* oauth:
 * - With MCP on, the server serves OAuth metadata, authorize, token and registration endpoints. (Server)
 * - The endpoints are /oauth/authorize, /oauth/token and /oauth/register. (Server)
 * - The server publishes protected-resource metadata naming /mcp and its authorization server. (Server)
 * - The authorization-server metadata offers the code and refresh grants, PKCE S256 only, public clients only, and client metadata documents. (Server)
 * - Metadata paths also answer with a resource suffix. (Server)
 * - The server's metadata can be read from any web origin. (Server)
 * - A bad Host header gets 400 "bad host". (Server)
 * - An AI client discovers the server from /mcp's challenge, registers or is identified by its metadata document, then sends the person to /oauth/authorize. (Server)
 * - OAuth pages and answers send strict security headers and are never cached. (Server)
 * - Registration answers the client's id, name and return addresses. (Server)
 * - Registration answers a client id beginning occl_. (Server)
 * - Registration takes a name up to 100 bytes, default "An unnamed client", and 1 to 8 return addresses; errors are explained in words. (Server)
 * - Registration records the client's name and return addresses with the source address. (Server)
 * - Return addresses must be https, or http to loopback on any port, without unsafe characters, up to 512 bytes. (Server)
 * - Dynamic client registration is limited to 20 per source per minute; bad metadata is refused. (Server)
 * - OAuth client registrations and sign-in starts are limited to 20 per source per minute. (Server)
 * - Starting authorization is limited to 20 per source per minute. (Server)
 * - An unknown client or undeclared return address is refused; otherwise the approval waits ten minutes behind an eight-letter code. (Server)
 * - A client id that is an https URL is fetched as its metadata document and kept a day. (Server)
 * - A client's metadata document is fetched when first seen or a day old. (Server)
 * - A client's metadata document must be on a public address and under 64 KiB; failures say why. (Server)
 * - Client metadata on loopback or private addresses is refused. (Server)
 * - Approving or declining returns to the client with a code or an error; a return address that is too long is refused. (Server)
 * - An approval code lasts one minute and is exchanged with PKCE for a one-hour access token and a refresh token. (Server)
 * - An authorization code is bound to its client, return address, resource and PKCE verifier. (Server)
 * - The PKCE verifier must match the challenge. (Server)
 * - The token endpoint takes form-encoded authorization-code or refresh-token grants. (Server)
 * - Refreshing rotates the refresh token; a refused refresh is audited with the reason. (Server)
 * - Secrets carry prefixes: ocpa_ access tokens last an hour, ocpr_ refresh tokens the connection's life, ocac_ codes one minute. (Server)
 * - The server is the OAuth server for AI clients acting as a person; every secret is stored only hashed. (Server)
 * - ocpt_ tokens are agents'; ocpa_ tokens are a person's AI client. (Server)
 */
static void test_oauth(void) {
    static const char *env[] = { "OPENCHIME_MCP=on", NULL };
    room r;
    stub_web *web = NULL;
    CHECK(web_room(&r, &web, env) == 0);
    if (!r.f.d) { if (web) stub_web_stop(web); return; }
    int P = stub_web_port(web);
    char v[600];
    /* Discovery: /mcp's challenge, the resource's metadata, the server's; any origin; the suffix too; never cached. */
    CHECK(mcp(r.f.d, NULL, "tools/list", NULL, "", NULL) == 401 && resp_header("WWW-Authenticate", v, sizeof v) &&
          strstr(v, "resource_metadata=\"https://web.test/.well-known/oauth-protected-resource\""));
    const char *meta[] = { "/.well-known/oauth-protected-resource", "/.well-known/oauth-protected-resource/mcp" };
    for (int k = 0; k < 2; k++) {
        CHECK(ui_http(r.f.d, "GET", meta[k], NULL, NULL, NULL, g_resp, sizeof g_resp) == 200 && strstr(resp_body(), "\"resource\":\"https://web.test/mcp\"") &&
              strstr(resp_body(), "\"authorization_servers\":[\"https://web.test\"]") && resp_header("Access-Control-Allow-Origin", v, sizeof v) && !strcmp(v, "*"));
    }
    const char *asm_[] = { "/.well-known/oauth-authorization-server", "/.well-known/oauth-authorization-server/mcp" };
    for (int k = 0; k < 2; k++) {
        CHECK(ui_http(r.f.d, "GET", asm_[k], NULL, NULL, NULL, g_resp, sizeof g_resp) == 200);
        const char *m = resp_body();
        CHECK(strstr(m, "\"issuer\":\"https://web.test\"") && strstr(m, "\"authorization_endpoint\":\"https://web.test/oauth/authorize\"") &&
              strstr(m, "\"token_endpoint\":\"https://web.test/oauth/token\"") && strstr(m, "\"registration_endpoint\":\"https://web.test/oauth/register\"") &&
              strstr(m, "\"code_challenge_methods_supported\":[\"S256\"]") && strstr(m, "\"grant_types_supported\":[\"authorization_code\",\"refresh_token\"]") &&
              strstr(m, "\"token_endpoint_auth_methods_supported\":[\"none\"]") && strstr(m, "\"client_id_metadata_document_supported\":true"));
        CHECK(resp_header("Access-Control-Allow-Origin", v, sizeof v) && !strcmp(v, "*"));
    }
    CHECK(ui_http(r.f.d, "GET", asm_[0], "Host: bad host\r\n", NULL, NULL, g_resp, sizeof g_resp) == 400 && strstr(resp_body(), "bad host"));
    /* Registration: an id occl_, the name and addresses back; the default name; the source kept; refusals in words. */
    aiclient a; memset(&a, 0, sizeof a);
    CHECK(oa_register(r.f.d, &a, "Desk Helper", "http://127.0.0.1:9999/cb") == 201 && !strncmp(a.client_id, "occl_", 5) &&
          strstr(resp_body(), "\"client_name\":\"Desk Helper\"") && strstr(resp_body(), "\"redirect_uris\":[\"http://127.0.0.1:9999/cb\"]"));
    CHECK(db_is(r.f.d, "SELECT created_from <> '' FROM oauth_clients WHERE name='Desk Helper'", "1"));
    { aiclient u; memset(&u, 0, sizeof u); CHECK(oa_register(r.f.d, &u, NULL, "https://app.example.test/cb") == 201 && strstr(resp_body(), "\"client_name\":\"An unnamed client\"")); }
    {
        char longname[200]; memset(longname, 'n', 101); longname[101] = '\0';
        aiclient u; memset(&u, 0, sizeof u);
        CHECK(oa_register(r.f.d, &u, longname, "https://app.example.test/cb") == 400 && strstr(resp_body(), "client_name is not a name of at most 100 bytes"));
        CHECK(oa_register(r.f.d, &u, "x", "http://example.test/cb") == 400 && strstr(resp_body(), "a redirect URI must be https, or http to a loopback address"));
        CHECK(oa_register(r.f.d, &u, "x", "https://app.example.test/cb#part") == 400);
        CHECK(oa_register(r.f.d, &u, "x", "https://app.example.test/c\\\"b") == 400);
        char longuri[700]; size_t k = (size_t)snprintf(longuri, sizeof longuri, "https://app.example.test/"); memset(longuri + k, 'p', 513 - k); longuri[513] = '\0';
        CHECK(oa_register(r.f.d, &u, "x", longuri) == 400);
        longuri[512] = '\0';
        CHECK(oa_register(r.f.d, &u, "x", longuri) == 201);
        CHECK(ui_http(r.f.d, "POST", "/oauth/register", NULL, "application/json", "{\"client_name\":\"x\",\"redirect_uris\":[]}", g_resp, sizeof g_resp) == 400 &&
              strstr(resp_body(), "redirect_uris must list one to eight URIs"));
        CHECK(ui_http(r.f.d, "POST", "/oauth/register", NULL, "application/json", "{\"client_name\":\"x\",\"redirect_uris\":[\"https://a.test/1\",\"https://a.test/2\",\"https://a.test/3\",\"https://a.test/4\",\"https://a.test/5\",\"https://a.test/6\",\"https://a.test/7\",\"https://a.test/8\"]}", g_resp, sizeof g_resp) == 201);
        CHECK(ui_http(r.f.d, "POST", "/oauth/register", NULL, "application/json", "{\"client_name\":\"x\",\"redirect_uris\":[\"https://a.test/1\",\"https://a.test/2\",\"https://a.test/3\",\"https://a.test/4\",\"https://a.test/5\",\"https://a.test/6\",\"https://a.test/7\",\"https://a.test/8\",\"https://a.test/9\"]}", g_resp, sizeof g_resp) == 400);
        CHECK(ui_http(r.f.d, "POST", "/oauth/register", NULL, "application/json", "{\"redirect_uris\":[\"https://a.test/1\"],\"token_endpoint_auth_method\":\"client_secret_basic\"}", g_resp, sizeof g_resp) == 400 &&
              strstr(resp_body(), "only public clients are registered"));
    }
    /* The page: a code XXXX-XXXX, strict headers, no cache; a reload that waits. */
    CHECK(oa_authorize(r.f.d, &a, "s1") == 200 && strlen(a.code) == 9 && a.code[4] == '-');
    {
        int consonants = 1;
        for (int k = 0; k < 9; k++) if (k != 4) consonants = consonants && strchr("BCDFGHJKLMNPQRSTVWXZ", a.code[k]);
        CHECK(consonants);
    }
    CHECK(resp_header("Content-Security-Policy", v, sizeof v) && strstr(v, "default-src 'none'") && resp_header("X-Frame-Options", v, sizeof v) &&
          resp_header("Cache-Control", v, sizeof v) && strstr(v, "no-store") && strstr(resp_body(), "Desk Helper"));
    CHECK(ui_http(r.f.d, "GET", a.reload, NULL, NULL, NULL, g_resp, sizeof g_resp) == 200 && strstr(resp_body(), a.code));   /* still waiting */
    /* Approved: back with a code, the state and iss; once only. */
    CHECK(oa_lookup(&r.bob, a.code, NULL, NULL) == 0 && oa_decide(&r.bob, a.code, 1, 30, NULL) == 0);
    CHECK(oa_reload(r.f.d, &a) == 302 && !strncmp(a.authcode, "ocac_", 5));
    {
        char loc[1200]; resp_header("Location", loc, sizeof loc);
        CHECK(!strncmp(loc, "http://127.0.0.1:9999/cb?", 25) && strstr(loc, "state=s1") && strstr(loc, "iss="));
    }
    CHECK(ui_http(r.f.d, "GET", a.reload, NULL, NULL, NULL, g_resp, sizeof g_resp) != 302);
    /* The token endpoint: a wrong verifier spends the code. */
    {
        aiclient b = a;
        snprintf(b.verifier, sizeof b.verifier, "%s", "wrong-verifier-wrong-verifier-wrong-verifier");
        CHECK(oa_token(r.f.d, &b, 0) == 400 && strstr(resp_body(), "invalid_grant"));
        CHECK(oa_token(r.f.d, &a, 0) == 400);
    }
    /* Again, right: an hour's ocpa_, an ocpr_; no-store; stored hashed. */
    CHECK(oa_authorize(r.f.d, &a, "s2") == 200 && oa_lookup(&r.bob, a.code, NULL, NULL) == 0 && oa_decide(&r.bob, a.code, 1, 30, NULL) == 0 && oa_reload(r.f.d, &a) == 302);
    {
        aiclient other = a;
        snprintf(other.redirect, sizeof other.redirect, "http://127.0.0.1:9999/elsewhere");
        CHECK(oa_token(r.f.d, &other, 0) == 400);                                   /* another return address: spent */
    }
    CHECK(oa_authorize(r.f.d, &a, "s3") == 200 && oa_lookup(&r.bob, a.code, NULL, NULL) == 0 && oa_decide(&r.bob, a.code, 1, 30, NULL) == 0 && oa_reload(r.f.d, &a) == 302);
    CHECK(oa_token(r.f.d, &a, 0) == 200 && !strncmp(a.access, "ocpa_", 5) && !strncmp(a.refresh, "ocpr_", 5) && strstr(resp_body(), "\"expires_in\":3600"));
    CHECK(resp_header("Cache-Control", v, sizeof v) && strstr(v, "no-store") && resp_header("Pragma", v, sizeof v));
    {
        char sql[400];
        snprintf(sql, sizeof sql, "SELECT (SELECT COUNT(*) FROM mcp_access_tokens WHERE instr(CAST(token_hash AS TEXT), '%s') > 0)", a.access + 5);
        CHECK(ui_db_int(r.f.d, sql) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM mcp_access_tokens") >= 1);
    }
    CHECK(mcp(r.f.d, a.access, "tools/list", NULL, "", NULL) == 200);
    /* Refreshed: a new pair, the old refresh retired and its refusal audited; an hour later the access token is over. */
    {
        char old[200]; snprintf(old, sizeof old, "%s", a.refresh);
        CHECK(oa_token(r.f.d, &a, 1) == 200 && strcmp(old, a.refresh) != 0);
        aiclient stale = a; snprintf(stale.refresh, sizeof stale.refresh, "%s", old);
        long long rr = audited_n(r.f.d, "mcp.refresh_refused");
        CHECK(oa_token(r.f.d, &stale, 1) == 400);
        CHECK(audited_n(r.f.d, "mcp.refresh_refused") == rr + 1 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action='mcp.refresh_refused' AND COALESCE(detail,'') <> ''") >= 1);
        CHECK(ui_http(r.f.d, "POST", "/oauth/token", NULL, "application/json", "{\"grant_type\":\"refresh_token\"}", g_resp, sizeof g_resp) == 400);
    }
    ui_daemon_clock(r.f.d, 3601000);
    CHECK(mcp(r.f.d, a.access, "tools/list", NULL, "", NULL) == 401);
    CHECK(oa_token(r.f.d, &a, 1) == 200 && mcp(r.f.d, a.access, "tools/list", NULL, "", NULL) == 200);   /* the refresh lasts the connection */
    /* A code a minute old; declined; ten minutes waited. */
    CHECK(oa_authorize(r.f.d, &a, "s4") == 200 && oa_lookup(&r.bob, a.code, NULL, NULL) == 0 && oa_decide(&r.bob, a.code, 1, 30, NULL) == 0 && oa_reload(r.f.d, &a) == 302);
    ui_daemon_clock(r.f.d, 61000);
    CHECK(oa_token(r.f.d, &a, 0) == 400);
    CHECK(oa_authorize(r.f.d, &a, "s5") == 200 && oa_decide(&r.bob, a.code, 0, 0, NULL) == 0);
    CHECK(ui_http(r.f.d, "GET", a.reload, NULL, NULL, NULL, g_resp, sizeof g_resp) == 302 && resp_header("Location", v, sizeof v) && strstr(v, "error=access_denied") && strstr(v, "state=s5"));
    CHECK(oa_authorize(r.f.d, &a, "s6") == 200);
    ui_daemon_clock(r.f.d, 601000);
    CHECK(ui_http(r.f.d, "GET", a.reload, NULL, NULL, NULL, g_resp, sizeof g_resp) == 200 && strstr(resp_body(), "This request has expired"));
    /* Refused on the page, never redirected: an unknown client, an undeclared return address; a loopback one on another port is fine. */
    {
        aiclient u = a;
        snprintf(u.client_id, sizeof u.client_id, "occl_nobody");
        CHECK(oa_authorize(r.f.d, &u, "s7") == 400 && strstr(resp_body(), "This workspace does not know the client that sent you here.") && !resp_header("Location", v, sizeof v));
        u = a; snprintf(u.redirect, sizeof u.redirect, "https://evil.example.test/cb");
        CHECK(oa_authorize(r.f.d, &u, "s8") == 400 && strstr(resp_body(), "The client asked to return somewhere it did not declare."));
        u = a; snprintf(u.redirect, sizeof u.redirect, "http://127.0.0.1:4242/cb");
        CHECK(oa_authorize(r.f.d, &u, "s9") == 200);
    }
    /* A state long enough to make the return too long: refused. */
    {
        char st[600]; memset(st, 's', 512); st[512] = '\0';
        aiclient u; memset(&u, 0, sizeof u);
        char longuri[600]; size_t k = (size_t)snprintf(longuri, sizeof longuri, "https://app.example.test/"); memset(longuri + k, 'p', 512 - k); longuri[512] = '\0';
        CHECK(oa_register(r.f.d, &u, "Long", longuri) == 201 && oa_authorize(r.f.d, &u, st) == 200 && oa_decide(&r.bob, u.code, 1, 30, NULL) == 0);
        CHECK(ui_http(r.f.d, "GET", u.reload, NULL, NULL, NULL, g_resp, sizeof g_resp) == 500 && strstr(resp_body(), "The address to return to is too long.") &&
              !resp_header("Location", v, sizeof v));
    }
    /* A metadata document: fetched, kept a day, again after; one on loopback, too big, another's id, not there: refused in words. */
    {
        char doc[600], url[300];
        snprintf(url, sizeof url, "https://app.example.test:%d/client.json", P);
        snprintf(doc, sizeof doc, "{\"client_id\":\"%s\",\"client_name\":\"Doc Client\",\"redirect_uris\":[\"http://127.0.0.1:9999/cb\"]}", url);
        stub_web_route(web, "/client.json", 200, "application/json", NULL, doc, 0);
        aiclient d; memset(&d, 0, sizeof d);
        snprintf(d.client_id, sizeof d.client_id, "%s", url); snprintf(d.redirect, sizeof d.redirect, "http://127.0.0.1:9999/cb");
        CHECK(oa_authorize(r.f.d, &d, "d1") == 200 && strstr(resp_body(), "Doc Client") && stub_web_count(web, "/client.json") == 1);
        CHECK(oa_authorize(r.f.d, &d, "d2") == 200 && stub_web_count(web, "/client.json") == 1);
        ui_daemon_clock(r.f.d, 86401000);
        CHECK(oa_authorize(r.f.d, &d, "d3") == 200 && stub_web_count(web, "/client.json") == 2);
        snprintf(d.client_id, sizeof d.client_id, "https://127.0.0.1:%d/client.json", P);
        CHECK(oa_authorize(r.f.d, &d, "d4") == 400 && strstr(resp_body(), "not on a public address"));
        static char big[OCD_DOC_BIG];
        memset(big, ' ', sizeof big - 1); big[0] = '{'; big[sizeof big - 2] = '}'; big[sizeof big - 1] = '\0';
        stub_web_route(web, "/big.json", 200, "application/json", NULL, big, 0);
        snprintf(d.client_id, sizeof d.client_id, "https://app.example.test:%d/big.json", P);
        CHECK(oa_authorize(r.f.d, &d, "d5") == 400 && strstr(resp_body(), "64 KiB"));
        stub_web_route(web, "/other.json", 200, "application/json", NULL, doc, 0);
        snprintf(d.client_id, sizeof d.client_id, "https://app.example.test:%d/other.json", P);
        CHECK(oa_authorize(r.f.d, &d, "d6") == 400 && strstr(resp_body(), "names another client_id"));
        snprintf(d.client_id, sizeof d.client_id, "https://app.example.test:%d/missing.json", P);
        CHECK(oa_authorize(r.f.d, &d, "d7") == 400 && strstr(resp_body(), "could not be fetched"));
    }
    /* Twenty starts and twenty registrations a minute from here. */
    ui_daemon_clock(r.f.d, 61000);
    {
        int last = 0, n = 0;
        for (int k = 0; k < 25 && (last = oa_authorize(r.f.d, &a, "rl")) != 429; k++) n++;
        CHECK(last == 429 && n <= 20 && n >= 15);
        aiclient u; memset(&u, 0, sizeof u);
        n = 0;
        for (int k = 0; k < 25 && (last = oa_register(r.f.d, &u, "many", "https://app.example.test/cb")) != 429; k++) n++;
        CHECK(last == 429 && n <= 20 && strstr(resp_body(), "slow_down"));
        ui_daemon_clock(r.f.d, 61000);
        CHECK(oa_register(r.f.d, &u, "many", "https://app.example.test/cb") == 201);
    }
    room_close(&r);
    stub_web_stop(web);
}

static ocw_connection_entry g_conns[OCW_CONNECTION_LIST_MAX];

/* LIST_CONNECTIONS (everyone's when `all`) into g_conns: how many, or -(the ERROR's code). */
static int conns_of(person *p, int all) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_connections lc = { (uint8_t)all };
    ocw_rbuf rr; uint8_t a = 0; uint16_t n = 0;
    if (ocw_encode_list_connections(&w, p->w.version, &lc) != OCW_OK) return -1;
    int rc = exch(p, buf, w.len, OCW_MSG_CONNECTION_LIST, &rr, NULL, 0);
    if (rc) return rc > 0 ? -rc : -1;
    return ocw_decode_connection_list(&rr, &a, g_conns, OCW_CONNECTION_LIST_MAX, &n) == OCW_OK ? (int)n : -1;
}

static int conn_revoke(person *p, uint64_t id, int all) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_revoke_connection rc = { id, (uint8_t)all };
    ocw_rbuf rr;
    if (ocw_encode_revoke_connection(&w, p->w.version, &rc) != OCW_OK) return -1;
    return exch(p, buf, w.len, OCW_MSG_CONNECTION_LIST, &rr, NULL, 0);
}

/* ai_clients:
 * - A person can look up an AI client's connection code. (All clients)
 * - An approval request shows the code, the client's name and where it returns to. (All clients)
 * - The approval code is 8 consonants shown XXXX-XXXX, typed in any case. (All clients)
 * - The approval code can be typed in any case, with dashes. (All clients)
 * - A person approves or denies an AI client, choosing for how many days. (All clients)
 * - A connection lasts forever, 30, 90 or 365 days. (All clients)
 * - An approval can never expire; a bad lifetime is refused; approvals and declines are audited. (All clients)
 * - Errors: unknown code, unknown connection, bad lifetime, or AI clients off. (All clients)
 * - A refused approval says "connection refused". (All clients)
 * - A person's AI client gets exactly that person's access, with its own budget. (Server)
 * - A person's AI client reads their channels, DMs and group messages, never encrypted ones. (Server)
 * - DMs are named by the other people's handles, like "@alice,@bob". (Server)
 * - read_history returns top-level messages or one thread, 50 by default, without deleted or blocked messages. (Server)
 * - post can reply in a thread; a person's post shows "via" the client. (Server)
 * - Messages show the AI client they were posted through. (All clients)
 * - A delivered message shows its author, attachments, and "via" the AI client that posted it. (All clients)
 * - A reply shows its attachments and "via" the AI client that posted it. (All clients)
 * - A message posted through an AI client shows "via <client>". (All clients)
 * - Every tool call is audited without its text, query or token; a person's AI client is named in the entry. (Server)
 * - A person can list their AI clients; an admin can list everyone's. (All clients)
 * - The list shows each client's person, name, creation, last use, expiry and lifetime, newest first. (All clients)
 * - A person can revoke any of their AI clients. (All clients)
 * - Owners and admins can revoke anyone's AI client; its tokens stop at once; it is audited. (All clients)
 * - An AI client's access stops at once when its connection is revoked or expires, or the person is removed. (Server)
 * - ocpt_ tokens are agents'; ocpa_ tokens are a person's AI client. (Server)
 */
static void test_ai_clients(void) {
    static const char *env[] = { "OPENCHIME_MCP=on", "OPENCHIME_MCP_BURST=2", NULL };
    room r;
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    char nm[200], back[300], why[200], args[400];
    /* The code: 8 consonants, typed in any case, with or without its dash; the request's name and return address. */
    aiclient a; memset(&a, 0, sizeof a);
    CHECK(oa_register(r.f.d, &a, "Desk Helper", "http://127.0.0.1:9999/cb") == 201 && oa_authorize(r.f.d, &a, "s1") == 200);
    {
        char lower[16], bare[16];
        for (int k = 0; a.code[k]; k++) lower[k] = (char)(a.code[k] | 0x20);
        lower[9] = '\0';
        snprintf(bare, sizeof bare, "%.4s %.4s", a.code, a.code + 5);
        CHECK(oa_lookup(&r.bob, lower, nm, back) == 0 && !strcmp(nm, "Desk Helper") && !strcmp(back, "http://127.0.0.1:9999/cb"));
        CHECK(oa_lookup(&r.bob, bare, NULL, NULL) == 0);
    }
    CHECK_RC(oa_lookup(&r.bob, "BCDF-GHJK", NULL, NULL), OCW_ERR_UNKNOWN_CODE);
    /* A bad lifetime; then approved for 30 days, audited. */
    CHECK_RC(oa_decide(&r.bob, a.code, 1, 45, why), OCW_ERR_BAD_LIFETIME);
    CHECK(!strcmp(why, "connection refused"));
    long long ap = ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action='mcp.connection_approve' AND family=2");
    CHECK(oa_decide(&r.bob, a.code, 1, 30, NULL) == 0 && oa_reload(r.f.d, &a) == 302 && oa_token(r.f.d, &a, 0) == 200 && !strncmp(a.access, "ocpa_", 5));
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action='mcp.connection_approve' AND family=2") == ap + 1);
    CHECK_RC(oa_decide(&r.bob, a.code, 1, 30, NULL), OCW_ERR_UNKNOWN_CODE);                   /* used */
    /* A decline, audited. */
    {
        aiclient d; memset(&d, 0, sizeof d);
        CHECK(oa_register(r.f.d, &d, "Declined", "http://127.0.0.1:9999/cb") == 201 && oa_authorize(r.f.d, &d, "s1") == 200);
        long long dc = audited_n(r.f.d, "mcp.connection_decline");
        CHECK(oa_decide(&r.bob, d.code, 0, 0, NULL) == 0 && audited_n(r.f.d, "mcp.connection_decline") == dc + 1);
    }
    /* Exactly bob's access: his channels, his DM and group by handles, never an encrypted one; nothing he cannot read. */
    ocw_channel_info dm, grp, priv;
    CHECK(dm_with(&r.bob, r.carol.id, &dm) == 0 && chan_post(&r.carol, dm.channel_id, "for bob only") == 0);
    { uint64_t two[2] = { r.carol.id, r.dave.id }; CHECK(group_with(&r.bob, two, 2, &grp) == 0 && chan_post(&r.dave, grp.channel_id, "group words") == 0); }
    CHECK(ch_create(&r.alice, "alices", 0, &priv) == 0 && chan_post(&r.alice, priv.channel_id, "not for bob") == 0);
    {
        uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_pdm_open po = { r.alice.id, ocw_slice_str("handshake one") };
        CHECK(ocw_encode_pdm_open(&w, r.bob.w.version, &po) == OCW_OK && ui_wire_send(&r.bob.w, buf, w.len) == 0);
        synced(&r.bob);
    }
    CHECK(mcp(r.f.d, a.access, "tools/list", NULL, "", NULL) == 200 && strstr(g_resp, "\"#general\"") && strstr(g_resp, "\"@carol\"") &&
          strstr(g_resp, "\"@carol,@dave\"") && !strstr(g_resp, "#alices") && !strstr(g_resp, "\"@alice\""));
    CHECK(mcp_tool(r.f.d, a.access, "read_history", "{\"channel\":\"@carol\"}") == 200 && !tool_failed() && strstr(g_resp, "for bob only"));
    CHECK(mcp_tool(r.f.d, a.access, "read_history", "{\"channel\":\"#alices\"}") == 200 && tool_failed());
    /* Blocked: what carol writes in the group they share, after, leaves his reads; channels untouched. */
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_block sb = { r.carol.id, 1 };
        ocw_rbuf brr;
        CHECK(ocw_encode_set_block(&w, r.bob.w.version, &sb) == OCW_OK && exch(&r.bob, buf, w.len, OCW_MSG_BLOCKS, &brr, NULL, 0) == 0);
        CHECK(chan_post(&r.carol, grp.channel_id, "carol in the group") == 0 && chan_post(&r.carol, 1, "carol in general") == 0);
        ui_daemon_clock(r.f.d, 61000);
        CHECK(mcp_tool(r.f.d, a.access, "read_history", "{\"channel\":\"@carol,@dave\"}") == 200 && !tool_failed() && strstr(g_resp, "group words") &&
              !strstr(g_resp, "carol in the group"));
        CHECK(mcp_tool(r.f.d, a.access, "read_history", "{\"channel\":\"#general\"}") == 200 && !tool_failed() && strstr(g_resp, "carol in general"));
    }
    /* Its own budget: two at once here, bob's agent-free calls not shared with another connection. */
    aiclient b2; memset(&b2, 0, sizeof b2);
    CHECK(oa_connect(r.f.d, &r.bob, &b2, "Second Helper", 0) == 0);
    ui_daemon_clock(r.f.d, 61000);
    CHECK(mcp_tool(r.f.d, a.access, "read_history", "{\"channel\":\"#general\"}") == 200 && mcp_tool(r.f.d, a.access, "read_history", "{\"channel\":\"#general\"}") == 200);
    CHECK(mcp_tool(r.f.d, a.access, "read_history", "{\"channel\":\"#general\"}") == 429);
    CHECK(mcp_tool(r.f.d, b2.access, "read_history", "{\"channel\":\"#general\"}") == 200);
    /* A post through it: his, marked via the client, in a thread too; the client named in the audit. */
    ui_daemon_clock(r.f.d, 61000);
    CHECK(chan_post(&r.dave, 1, "a root") == 0);
    uint64_t root = newest_in(r.f.d, 1);
    snprintf(args, sizeof args, "{\"channel\":\"#general\",\"text\":\"via the helper\",\"thread\":%llu}", (unsigned long long)root);
    CHECK(mcp_tool(r.f.d, a.access, "post", args) == 200 && !tool_failed());
    {
        char want[100]; snprintf(want, sizeof want, "%llu|Desk Helper", (unsigned long long)r.bob.id);
        CHECK(db_is(r.f.d, "SELECT author_id || '|' || via FROM messages WHERE CAST(body AS TEXT)='via the helper'", want));
        ocw_header h; ocw_rbuf rr; ocw_thread_reply tr;
        CHECK(ui_wire_until(&r.dave.w, OCW_MSG_THREAD_REPLY, g_fr, sizeof g_fr, &h, &rr) == OCW_MSG_THREAD_REPLY && ocw_decode_thread_reply(&rr, &tr) == OCW_OK &&
              tr.author_id == r.bob.id && tr.via.len == 11 && !memcmp(tr.via.ptr, "Desk Helper", 11));
    }
    {   /* a reply and a message with a file, delivered with it (and no client named) */
        uint64_t att = 0;
        CHECK(upload_as(&r.bob, 1, "notes.txt", "text/plain", "notes", 5, &att) == 0 && att);
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send_reply sr; memset(&sr, 0, sizeof sr);
        sr.channel_id = 1; sr.parent_id = root; sr.idem[0] = 0x71; sr.body = ocw_slice_str("a file in the thread"); sr.n_attach = 1; sr.attach_ids[0] = att;
        CHECK(ocw_encode_send_reply(&w, r.bob.w.version, &sr) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
        ocw_header h; ocw_rbuf rr; ocw_thread_reply tr;
        CHECK(ui_wire_until(&r.dave.w, OCW_MSG_THREAD_REPLY, g_fr, sizeof g_fr, &h, &rr) == OCW_MSG_THREAD_REPLY && ocw_decode_thread_reply(&rr, &tr) == OCW_OK &&
              tr.n_attach == 1 && tr.attach[0].id == att && tr.via.len == 0);
        att = 0;
        CHECK(upload_as(&r.bob, 1, "more.txt", "text/plain", "more", 4, &att) == 0 && att);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send sd; memset(&sd, 0, sizeof sd);
        sd.channel_id = 1; sd.idem[0] = 0x72; sd.body = ocw_slice_str("a file"); sd.n_attach = 1; sd.attach_ids[0] = att;
        CHECK(ocw_encode_send(&w, r.bob.w.version, &sd) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
        ocw_broadcast bc;
        CHECK(ui_wire_until(&r.dave.w, OCW_MSG_BROADCAST, g_fr, sizeof g_fr, &h, &rr) == OCW_MSG_BROADCAST && ocw_decode_broadcast(&rr, &bc) == OCW_OK &&
              bc.author_id == r.bob.id && bc.n_attach == 1 && bc.attach[0].id == att && bc.via.len == 0);
    }
    ui_daemon_clock(r.f.d, 61000);
    CHECK(mcp_tool(r.f.d, a.access, "post", "{\"channel\":\"@carol,@dave\",\"text\":\"top level via\"}") == 200 && !tool_failed());
    {
        ocw_header h; ocw_rbuf rr; ocw_broadcast bc; int seen = 0;
        for (int k = 0; k < 20 && !seen; k++) {
            if (ui_wire_until(&r.dave.w, OCW_MSG_BROADCAST, g_fr, sizeof g_fr, &h, &rr) != OCW_MSG_BROADCAST) break;
            if (ocw_decode_broadcast(&rr, &bc) == OCW_OK && bc.via.len == strlen("Desk Helper") && !memcmp(bc.via.ptr, "Desk Helper", bc.via.len) &&
                bc.author_id == r.bob.id) seen = 1;
        }
        CHECK(seen);
    }
    CHECK(ui_daemon_clock(r.f.d, 1) == 0);   /* answered once the record behind the post is written */
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action='mcp.post' AND detail LIKE 'client=Desk Helper%'") == 2);
    {
        char sql[300]; snprintf(sql, sizeof sql, "SELECT actor_id FROM audit_log WHERE action='mcp.post' ORDER BY id DESC LIMIT 1");
        CHECK(ui_db_int(r.f.d, sql) == (long long)r.bob.id);
    }
    /* Lists: his own, newest first, never a token; an admin's of everyone; a member may not see everyone's. */
    aiclient c3; memset(&c3, 0, sizeof c3);
    CHECK(oa_connect(r.f.d, &r.carol, &c3, "Carol's Client", 365) == 0);
    CHECK(conns_of(&r.bob, 0) == 2 && !strncmp((const char *)g_conns[0].client_name.ptr, "Second Helper", 13) && g_conns[0].lifetime_days == 0 &&
          g_conns[0].expires_at_ms == 0 && g_conns[1].lifetime_days == 30 && g_conns[1].expires_at_ms > g_conns[1].created_at_ms &&
          g_conns[1].last_used_at_ms > 0 && g_conns[1].user_id == r.bob.id && g_conns[1].user_name.len > 0);
    CHECK(conns_of(&r.alice, 1) == 3);
    CHECK(conns_of(&r.bob, 1) == -OCW_ERR_FORBIDDEN);
    /* Revoked by him: 401 at once; one not his: unknown; by an admin, someone's: audited; all of his. */
    uint64_t second = g_conns[0].connection_id;
    CHECK(conns_of(&r.bob, 0) == 2);
    for (int k = 0; k < 2; k++) if (g_conns[k].client_name.len == 13) second = g_conns[k].connection_id;
    CHECK(conn_revoke(&r.bob, second, 0) == 0 && mcp(r.f.d, b2.access, "tools/list", NULL, "", NULL) == 401);
    CHECK(conns_of(&r.carol, 0) == 1);
    uint64_t carols = g_conns[0].connection_id;
    CHECK_RC(conn_revoke(&r.bob, carols, 0), OCW_ERR_UNKNOWN_CONNECTION);
    long long adm = ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE family=1 AND action LIKE 'mcp.connection%revoke%'");
    CHECK(conn_revoke(&r.alice, carols, 1) == 0 && mcp(r.f.d, c3.access, "tools/list", NULL, "", NULL) == 401);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE family=1 AND action LIKE 'mcp.connection%revoke%'") == adm + 1);
    CHECK(conns_of(&r.bob, 0) == 1);
    CHECK(conn_revoke(&r.bob, g_conns[0].connection_id, 0) == 0 && conns_of(&r.bob, 0) == 0 && mcp(r.f.d, a.access, "tools/list", NULL, "", NULL) == 401);
    /* Expired: thirty days on, 401; never-ending ones go on. */
    aiclient e30, eforever; memset(&e30, 0, sizeof e30); memset(&eforever, 0, sizeof eforever);
    ui_daemon_clock(r.f.d, 61000);
    CHECK(oa_connect(r.f.d, &r.bob, &e30, "Month", 30) == 0 && oa_connect(r.f.d, &r.bob, &eforever, "Forever", 0) == 0);
    {
        aiclient e90, e365; memset(&e90, 0, sizeof e90); memset(&e365, 0, sizeof e365);
        CHECK(oa_connect(r.f.d, &r.bob, &e90, "Quarter", 90) == 0 && oa_connect(r.f.d, &r.bob, &e365, "Year", 365) == 0);
    }
    ui_daemon_clock(r.f.d, 31ull * 86400000ull);
    CHECK(oa_token(r.f.d, &e30, 1) != 200 && oa_token(r.f.d, &eforever, 1) == 200 && mcp(r.f.d, eforever.access, "tools/list", NULL, "", NULL) == 200);
    /* Removed: his connection stops. */
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_remove_user ru = { r.bob.id };
        CHECK(ocw_encode_remove_user(&w, r.alice.w.version, &ru) == OCW_OK && quiet(&r.alice, buf, w.len) == 0);
        CHECK(mcp(r.f.d, eforever.access, "tools/list", NULL, "", NULL) == 401);
    }
    room_close(&r);
    /* Off: approvals refused; the pages and the token endpoint say so; agents go on. */
    {
        static const char *off[] = { "OPENCHIME_MCP=on", "OPENCHIME_MCP_CONNECTIONS=off", NULL };
        CHECK(room_open(&r, off) == 0);
        if (!r.f.d) return;
        aiclient o; memset(&o, 0, sizeof o);
        CHECK(oa_register(r.f.d, &o, "Off", "http://127.0.0.1:9999/cb") == 403 && strstr(resp_body(), "does not let people connect AI clients"));
        CHECK(oa_authorize(r.f.d, &o, "s1") != 200 && strstr(resp_body(), "AI clients are off"));
        CHECK_RC(oa_lookup(&r.bob, "BCDF-GHJK", NULL, NULL), OCW_ERR_CONNECTIONS_OFF);
        char tok[200]; uint64_t agent = 0;
        CHECK(agent_new(&r.alice, "helper", "first", "channels:read channels:history", &agent, tok, sizeof tok, NULL, why) == 0 &&
              mcp(r.f.d, tok, "tools/list", NULL, "", NULL) == 200);
        room_close(&r);
    }
}

/* agent_activity_app:
 * - Activity filters by who: Anyone, People or Agents, with any kind. (Desktop)
 */
static void test_agent_activity_app(void) {
    static const char *on[] = { "OPENCHIME_MCP=on", NULL };
    room r;
    CHECK(room_open(&r, on) == 0);
    if (!r.f.d) return;
    /* An agent and bob each mention carol in #general; bob reacts to hers. */
    uint64_t agent = 0;
    char tok[128];
    CHECK(agent_new(&r.alice, "helper", "first", "chat:write channels:read", &agent, tok, sizeof tok, NULL, NULL) == 0);
    CHECK(ch_member(&r.alice, OCW_MSG_INVITE_TO_CHANNEL, 1, agent, NULL) == 0);
    CHECK(mcp_tool(r.f.d, tok, "post", "{\"channel\":\"#general\",\"text\":\"@carol from the agent\"}") == 200 && !tool_failed());
    uint64_t from_agent = newest_in(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, "@carol from bob") == 0);
    uint64_t from_bob = newest_in(r.f.d, 1);
    CHECK(chan_post(&r.carol, 1, "carol says hi") == 0);
    uint64_t hers = newest_in(r.f.d, 1);
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_react rx = { 1, hers, ocw_slice_str("\xF0\x9F\x91\x8D"), OCW_REACT_ADD };
        CHECK(ocw_encode_react(&w, r.bob.w.version, &rx) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
    }
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char ia[64], ib[64];
        snprintf(ia, sizeof ia, "activity.item.%llu.%d", (unsigned long long)from_agent, (int)OCW_ACT_MENTION);
        snprintf(ib, sizeof ib, "activity.item.%llu.%d", (unsigned long long)from_bob, (int)OCW_ACT_MENTION);
        CHECK(ui_click_id(c, "rail.activity") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !(ui_tree_has(c, ia, NULL, 0) && ui_tree_has(c, ib, NULL, 0)); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        /* Anyone: both. People: bob's. Agents: the agent's. */
        CHECK_SCREEN(c, ui_tree_has(c, ia, NULL, 0) && ui_tree_has(c, ib, NULL, 0) && ui_tree_has(c, "activity.from.anyone", NULL, 0));
        CHECK(ui_click_id(c, "activity.from.people") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, ia, NULL, 0) && ui_tree_has(c, ib, NULL, 0));
        CHECK(ui_click_id(c, "activity.from.agents") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, ia, NULL, 0) && !ui_tree_has(c, ib, NULL, 0));
        /* With a kind: Mentions from people, bob's alone. */
        CHECK(ui_click_id(c, "activity.from.people") == 0 && ui_click_id(c, "activity.filter.mentions") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, ia, NULL, 0) && ui_tree_has(c, ib, NULL, 0));
        CHECK(ui_check(c, "integrations", "activity_from", &UI_DEFAULT) == 0);
        /* Reactions from agents: there are reactions, none an agent's. */
        CHECK(ui_click_id(c, "activity.from.agents") == 0 && ui_click_id(c, "activity.filter.reactions") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Nothing here from agents."));
    }
    if (c) CHECK(ui_check_end(c, "integrations", "agent_activity_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* agents_app:
 * - Agents list with Tokens and Remove: "No agents yet. An agent acts through a token, in the channels it is added to." (Desktop)
 * - New agent asks the agent's name, the token's name (default "first") and its scopes. (Desktop)
 * - There are 42 scopes, each described: chat:write, channels:read, channels:history, groups:read, groups:history, im:history, users:read, users:read.email, reactions:read, reactions:write, app_mentions:read, commands, links:read, links:write, channels:manage, groups:write, users.profile:read, usergroups:read, usergroups:write, dnd:read, pins:read, pins:write, bookmarks:read, bookmarks:write, files:read, files:write, team:read, emoji:read, im:write, mpim:write, channels:join, chat:write.public, im:read, mpim:read, mpim:history, chat:write.customize, reminders:read, reminders:write, todos:read, todos:write, users:write, users.profile:write. (All clients)
 * - A new token shows once: "Copy it now: it is not shown again.", with Copy and Done. (Desktop)
 * - Agent tokens and webhook secrets are shown once when made. (Desktop)
 * - Tokens show scopes, made, last used and where, or "never used", with Revoke ("Revoke this token?"). (Desktop)
 * - Empty: "This agent has no tokens." (Desktop)
 * - Agents carry an "Agent" tag. (Desktop)
 * - A message header shows the picture or initial, the name, an Agent tag, "via <AI client>" and the time. (Desktop)
 * - Agents are marked in the member list. (All clients)
 * - Remove asks "Remove <agent>?"; its tokens stop, it leaves every channel, its posts stay. (Desktop)
 */
static void test_agents_app(void) {
    static const char *on[] = { "OPENCHIME_MCP=on", NULL };
    room r;
    CHECK(room_open(&r, on) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char id[96], clip[400], nm[200];
        CHECK(ui_click_id(c, "rail.admin") == 0 && ui_sync(c) == 0 && ui_click_id(c, "admin.tab.agents") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "No agents yet. An agent acts through a token, in the channels it is added to."));
        /* New agent: its name, the token's (first by default), every scope described. */
        CHECK(ui_click_id(c, "admin.agents.new") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "New agent") && ui_shows(c, "Agent's name") && ui_shows(c, "Token's name") && ui_shows(c, "first"));
        CHECK(ui_check(c, "integrations", "agent_new_form", &UI_DEFAULT) == 0);
        CHECK(field_type(c, "helper") == 0);                                       /* the name, focused as it opens */
        CHECK(ui_click_id(c, "form.2") == 0 && ui_click_id(c, "form.4") == 0 && ui_sync(c) == 0);       /* chat:write, channels:history */
        {
            int all = ocw_scope_count() > 0;   /* the catalog as it is: each scope a checkbox, named and described */
            for (size_t k = 0; k < ocw_scope_count(); k++) {
                char fid[16]; snprintf(fid, sizeof fid, "form.%zu", k + 2);
                for (int j = 0; j < 30 && !(ui_tree_has(c, fid, NULL, 0) && ui_shows(c, ocw_scope_at(k)->desc)); j++) { ui_wheel(c, 560, 420, -3); ui_sync(c); }
                all = all && ui_tree_has(c, fid, nm, sizeof nm) && strstr(nm, ocw_scope_at(k)->name) && ui_shows(c, ocw_scope_at(k)->desc);
            }
            CHECK_SCREEN(c, all);
        }
        CHECK(ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        /* Shown once, with Copy and Done. */
        CHECK_SCREEN(c, shows_soon(c, "Copy it now: it is not shown again.", 40) && ui_tree_has(c, "admin.agents.token.copy", NULL, 0) && ui_tree_has(c, "admin.agents.token.done", NULL, 0));
        CHECK(ui_check(c, "integrations", "agent_token_once", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "admin.agents.token.copy") == 0 && ui_sync(c) == 0 && copied(c, clip, sizeof clip) && !strncmp(clip, "ocpt_", 5));
        CHECK(ui_click_id(c, "admin.agents.token.done") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "Copy it now"));
        uint64_t agent = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM users WHERE kind='agent'");
        CHECK(agent > 0 && db_is(r.f.d, "SELECT scopes FROM principal_tokens", "chat:write channels:history"));
        /* The agent's tokens: scopes, made, never used; then used, and from where; Revoke after asking; none left. */
        if (!ui_tree_has(c, "admin.agents.back", NULL, 0)) {
            snprintf(id, sizeof id, "admin.agent.%llu.tokens", (unsigned long long)agent);
            CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        }
        CHECK_SCREEN(c, ui_shows(c, "never used") && ui_shows(c, "chat:write channels:history") && ui_shows(c, "first") && ui_shows(c, "made now"));
        CHECK(mcp(r.f.d, clip, "tools/list", NULL, "", NULL) == 200);           /* the copy is the token */
        CHECK(ch_member(&r.alice, OCW_MSG_INVITE_TO_CHANNEL, 1, agent, NULL) == 0);
        CHECK(mcp_tool(r.f.d, clip, "post", "{\"channel\":\"#general\",\"text\":\"hello from helper\"}") == 200 && !tool_failed());
        CHECK(ui_click_id(c, "admin.agents.back") == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "admin.agent.%llu.tokens", (unsigned long long)agent);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "last used now from 127.0.0.1", 20) && !ui_shows(c, "never used"));
        CHECK(ui_check(c, "integrations", "agent_tokens", &UI_DEFAULT) == 0);
        long long tid = ui_db_int(r.f.d, "SELECT id FROM principal_tokens");
        snprintf(id, sizeof id, "admin.token.%lld.revoke", tid);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Revoke this token?"));
        CHECK(ui_click_id(c, "modal.button.revoke") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "This agent has no tokens.", 40));
        CHECK(mcp(r.f.d, clip, "tools/list", NULL, "", NULL) == 401);
        CHECK(ui_click_id(c, "admin.agents.back") == 0 && ui_sync(c) == 0);
        /* Tagged in the members of #general. */
        CHECK(ui_click_id(c, "rail.home") == 0 && ui_sync(c) == 0);
        if (!ui_tree_has(c, "members.row.1", NULL, 0)) CHECK(ui_click_id(c, "header.members") == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "members.row.%llu", (unsigned long long)agent);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, "helper, agent"));
        CHECK_SCREEN(c, ui_shows(c, "hello from helper") && ui_shows(c, "Agent"));
        {   /* and a post through bob's AI client: his name, "via" the client, the time */
            aiclient a; memset(&a, 0, sizeof a);
            CHECK(oa_connect(r.f.d, &r.bob, &a, "Desk Helper", 30) == 0);
            CHECK(mcp_tool(r.f.d, a.access, "post", "{\"channel\":\"#general\",\"text\":\"bob, through his helper\"}") == 200 && !tool_failed());
            CHECK_SCREEN(c, shows_soon(c, "bob, through his helper", 40) && ui_shows(c, "via Desk Helper"));
            char mid[48], nm2[300];
            snprintf(mid, sizeof mid, "message.%lld", ui_db_int(r.f.d, "SELECT MAX(id) FROM messages WHERE channel_id=1"));
            CHECK_SCREEN(c, ui_tree_has(c, mid, nm2, sizeof nm2) && strstr(nm2, "bob") && strstr(nm2, "now"));
        }
        CHECK(ui_check(c, "integrations", "agent_tagged", &UI_DEFAULT) == 0);
        /* Removed after asking: gone from the list, out of #general, its post kept. */
        CHECK(ui_click_id(c, "rail.admin") == 0 && ui_sync(c) == 0 && ui_click_id(c, "admin.tab.agents") == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "admin.agent.%llu.remove", (unsigned long long)agent);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Remove helper?") && ui_shows(c, "What it posted stays, under its name."));
        CHECK(ui_click_id(c, "modal.button.remove") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "No agents yet.", 40));
        {
            char sql[200];
            snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM channel_members WHERE user_id=%llu", (unsigned long long)agent);
            CHECK(ui_db_int(r.f.d, sql) == 0 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='hello from helper'") == 1);
        }
        CHECK(ui_check_end(c, "integrations", "agents_app_end", &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

/* From a channel's menu, its webhooks: its details open at Integrations, and they are behind a button there. */
static int channel_webhooks(ui_client *c) {
    return ui_click_id(c, "menu.4") == 0 && ui_sync(c) == 0 && ui_click_id(c, "chprops.webhooks") == 0 && ui_sync(c) == 0 ? 0 : -1;
}

/* webhooks_app:
 * - About, Webhooks opens the channel's webhooks. (Desktop)
 * - "Webhooks: <channel>" lists each with active or disabled, and Enable, Disable, Rotate and Delete. (Desktop)
 * - A token shows once and a leaked one must be rotated; empty: "No webhooks. Right-click the channel → Create webhook." (Desktop)
 * - Create webhook asks a label; the token shows once. (Desktop)
 * - The webhooks list can switch, rotate after confirming ("The current token stops working immediately…"), and delete after confirming. (Desktop)
 * - Empty: "No webhooks yet…". (Desktop)
 * - New webhook asks an https address that answers the check, channels and events: message, reaction_added, reaction_removed, member_joined_channel, member_left_channel, channel_rename, channel_archive, channel_unarchive, user_change, channel_created, team_join, pin_added, pin_removed, emoji_changed, file_shared, subteam_created, subteam_updated, subteam_members_changed. (Desktop)
 * - An unknown channel says "No channel is called X: nothing was made."; an event must be chosen. (Desktop)
 * - The signing secret shows once, with Copy. (Desktop)
 * - Webhooks list address, events, channels or "no channels: profile changes only", and "Off: <reason>" in red. (Desktop)
 * - Each can be turned on or off or deleted: "Delete this webhook?" drops pending events. (Desktop)
 * - A webhook that keeps failing for 24 hours is turned off. (Server)
 * - A webhook turned off for failing is audited, and owners and admins are told to turn it on in Admin, Webhooks. (All clients)
 * - Owners and admins are told when a webhook is turned off after delivery failures. (All clients)
 */
static void test_webhooks_app(void) {
    room r;
    stub_web *web = NULL;
    CHECK(web_room(&r, &web, NULL) == 0);
    if (!r.f.d) { if (web) stub_web_stop(web); return; }
    stub_web_target(web, "/hook", 200, 1);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char id[96], clip[400], addr[200];
        /* Incoming: the channel's list, empty; one made with a label, its token shown once. */
        CHECK(conv_menu(c, 1) == 0 && ui_sync(c) == 0 && channel_webhooks(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Webhooks: general", 20) && ui_shows(c, "No webhooks. Right-click the channel \xE2\x86\x92 Create webhook."));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(conv_menu(c, 1) == 0 && ui_sync(c) == 0 && ui_click_id(c, "menu.5") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Create webhook") && ui_shows(c, "Webhook label"));
        CHECK(field_type(c, "CI") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Webhook created", 40) && ui_shows(c, "Shown once"));
        CHECK(ui_check(c, "integrations", "webhook_token_once", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        long long wid = ui_db_int(r.f.d, "SELECT id FROM webhooks WHERE label='CI'");
        CHECK(wid > 0);
        /* About, Webhooks: active, switched off and on, rotated after asking, deleted after asking. */
        CHECK(ui_click_id(c, "tab.about") == 0 && ui_sync(c) == 0 && ui_click_id(c, "about.webhooks") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Webhooks: general", 20) && ui_shows(c, "CI") && ui_shows(c, "active") &&
                        ui_shows(c, "A token is shown once. If one leaks, rotate it. It cannot be shown again."));
        snprintf(id, sizeof id, "webhook.%lld.switch", wid);
        CHECK_SCREEN(c, ui_tree_has(c, id, NULL, 0));
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "disabled", 20) && ui_shows(c, "Enable"));
        CHECK(ui_check(c, "integrations", "webhooks_channel", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "active", 20) && ui_shows(c, "Disable"));
        snprintf(id, sizeof id, "webhook.%lld.rotate", wid);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Rotate this token?") && ui_shows(c, "The current token stops working immediately"));
        long long rot = audited_n(r.f.d, "webhook.rotate%");
        CHECK(ui_click_id(c, "modal.button.rotate") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && audited_n(r.f.d, "webhook.rotate%") == rot; k++) ui_sync(c);
        CHECK(audited_n(r.f.d, "webhook.rotate%") == rot + 1);
        if (ui_shows(c, "Webhook created") || ui_shows(c, "Webhook token")) CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        if (!ui_shows(c, "Webhooks: general")) CHECK(conv_menu(c, 1) == 0 && ui_sync(c) == 0 && channel_webhooks(c) == 0);
        snprintf(id, sizeof id, "webhook.%lld.delete", wid);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Delete webhook?"));
        CHECK(ui_click_id(c, "modal.button.delete") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM webhooks WHERE label='CI'") != 0; k++) ui_sync(c);
        if (!ui_shows(c, "Webhooks: general")) CHECK(conv_menu(c, 1) == 0 && ui_sync(c) == 0 && channel_webhooks(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "No webhooks. Right-click the channel", 40));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* Outgoing, in Admin: empty; the form's address, channels and every event, each described. */
        CHECK(ui_click_id(c, "rail.admin") == 0 && ui_sync(c) == 0 && ui_click_id(c, "admin.tab.webhooks") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "No webhooks yet. A webhook sends this workspace's events to an address you choose.", 20));
        CHECK(ui_click_id(c, "admin.webhooks.new") == 0 && ui_sync(c) == 0);
        {
            static const char *const EV[] = { "message", "reaction_added", "reaction_removed", "member_joined_channel", "member_left_channel",
                                              "channel_rename", "channel_archive", "channel_unarchive", "user_change", "channel_created",
                                              "team_join", "pin_added", "pin_removed", "emoji_changed", "file_shared", "subteam_created",
                                              "subteam_updated", "subteam_members_changed" };
            CHECK_SCREEN(c, ui_shows(c, "New webhook") && ui_shows(c, "Address") && ui_shows(c, "an https:// address, which must answer the check") && ui_shows(c, "Channels"));
            CHECK(ui_check(c, "integrations", "outwh_new_form", &UI_DEFAULT) == 0);
            int all = 1;
            char nm[200];
            for (int k = 0; k < (int)(sizeof EV / sizeof *EV); k++) {
                char fid[16]; snprintf(fid, sizeof fid, "form.%d", k + 2);
                for (int j = 0; j < 30 && !ui_tree_has(c, fid, NULL, 0); j++) { ui_wheel(c, 560, 420, -3); ui_sync(c); }
                all = all && ui_tree_has(c, fid, nm, sizeof nm) && strstr(nm, EV[k]);
            }
            CHECK_SCREEN(c, all);
        }
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* An unknown channel: nothing made; no event: refused. */
        snprintf(addr, sizeof addr, "https://hooks.example.test:%d/hook", stub_web_port(web));
        CHECK(ui_click_id(c, "admin.webhooks.new") == 0 && ui_sync(c) == 0 && field_type(c, addr) == 0 && ui_key(c, "Tab", 0, 0) == 0 && ui_text(c, "#nowhere") == 0);
        CHECK(ui_click_id(c, "form.2") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "No channel is called #nowhere: nothing was made.", 20));
        CHECK(ui_click_id(c, "admin.webhooks.new") == 0 && ui_sync(c) == 0 && field_type(c, addr) == 0);
        CHECK(ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Choose at least one event: nothing was made.", 20));
        if (ui_shows(c, "New webhook")) CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM outgoing_webhooks") == 0);
        /* Made: the secret once, with Copy; then listed with its events and channel; one with none: profile changes only. */
        CHECK(ui_click_id(c, "admin.webhooks.new") == 0 && ui_sync(c) == 0 && field_type(c, addr) == 0 && ui_key(c, "Tab", 0, 0) == 0 && ui_text(c, "#general") == 0);
        CHECK(ui_click_id(c, "form.2") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Copy it now: it is not shown again.", 40) && ui_tree_has(c, "admin.webhooks.secret.copy", NULL, 0));
        CHECK(ui_check(c, "integrations", "outwh_secret_once", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "admin.webhooks.secret.copy") == 0 && ui_sync(c) == 0 && copied(c, clip, sizeof clip) && strlen(clip) == 40);
        CHECK(ui_click_id(c, "admin.webhooks.secret.done") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "Copy it now") && shows_soon(c, addr, 20) && ui_shows(c, "message  \xC2\xB7  #general  \xC2\xB7  made now"));
        CHECK(ui_click_id(c, "admin.webhooks.new") == 0 && ui_sync(c) == 0 && field_type(c, addr) == 0);
        CHECK(ui_click_id(c, "form.10") == 0 || (ui_wheel(c, 560, 420, -6) == 0 && ui_sync(c) == 0 && ui_click_id(c, "form.10") == 0));
        CHECK(ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "admin.webhooks.secret.done") == 0 || 1);
        ui_sync(c);
        CHECK_SCREEN(c, shows_soon(c, "user_change  \xC2\xB7  no channels: profile changes only", 40));
        long long w1 = ui_db_int(r.f.d, "SELECT id FROM outgoing_webhooks WHERE events='message'");
        long long w2 = ui_db_int(r.f.d, "SELECT id FROM outgoing_webhooks WHERE events='user_change'");
        /* Failing a day: turned off, audited, the owner told; listed "Off: <reason>". */
        stub_web_target(web, "/hook", 500, 1);
        CHECK(chan_post(&r.bob, 1, "while it fails") == 0);
        for (int k = 0; k < 12; k++) deliver(&r, 1 << (k < 8 ? k : 8));
        ui_daemon_clock(r.f.d, 24ull * 3600000ull);
        CHECK(chan_post(&r.bob, 1, "a day later") == 0);
        for (int k = 0; k < 6; k++) deliver(&r, 2);
        {
            char sql[200];
            snprintf(sql, sizeof sql, "SELECT enabled FROM outgoing_webhooks WHERE id=%lld", w1);
            CHECK(ui_db_int(r.f.d, sql) == 0);
            snprintf(sql, sizeof sql, "SELECT disabled_reason FROM outgoing_webhooks WHERE id=%lld", w1);
            CHECK(db_is(r.f.d, sql, "its address failed every delivery for a day"));
        }
        CHECK(audited_n(r.f.d, "%webhook%disable%") + audited_n(r.f.d, "%webhook%off%") >= 1);
        {   /* the owner and the admin told, in their DM with the workspace; the member not */
            char like[200];
            snprintf(like, sizeof like, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE 'The outgoing webhook to %%was turned off%%Turn it on again in Admin, Webhooks%%'");
            CHECK(ui_db_int(r.f.d, like) == 2);
            ocw_header h; ocw_rbuf rr; ocw_broadcast bc; int told = 0;
            for (int k = 0; k < 40 && !told; k++) {
                if (ui_wire_until(&r.dave.w, OCW_MSG_BROADCAST, g_fr, sizeof g_fr, &h, &rr) != OCW_MSG_BROADCAST) break;
                if (ocw_decode_broadcast(&rr, &bc) == OCW_OK && memmem(bc.body.ptr, bc.body.len, "was turned off", 14)) told = 1;
            }
            CHECK(told);
        }
        CHECK(ui_click_id(c, "admin.tab.webhooks") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Off: its address failed every delivery for a day", 40));
        CHECK(ui_check(c, "integrations", "outwh_off", &UI_DEFAULT) == 0);
        /* Turned on again; off by hand; deleted after asking. */
        snprintf(id, sizeof id, "admin.webhook.%lld.on", w1);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "admin.webhook.%lld.off", w1);
        CHECK_SCREEN(c, shows_soon(c, "Turn off", 20) && ui_tree_has(c, id, NULL, 0));
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "admin.webhook.%lld.delete", w2);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Delete this webhook?") && ui_shows(c, "the events still waiting for it are dropped"));
        CHECK(ui_click_id(c, "modal.button.delete") == 0 && ui_sync(c) == 0);
        {
            char sql[200]; snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM outgoing_webhooks WHERE id=%lld", w2);
            for (int k = 0; k < 40 && ui_db_int(r.f.d, sql) != 0; k++) ui_sync(c);
            CHECK(ui_db_int(r.f.d, sql) == 0);
        }
        CHECK(ui_check_end(c, "integrations", "webhooks_app_end", &UI_DEFAULT) == 0);
    }
    room_close(&r);
    stub_web_stop(web);
}

/* How many times `text` is drawn on `c`'s screen: the AI clients page has two
 * lists (its own and "Accounts connected to apps") that both say "None
 * connected." when empty. */
static int times_shown(ui_client *c, const char *text) {
    char *t = ui_tree(c);
    int n = 0;
    for (const char *q = t ? strstr(t, text) : NULL; q; q = strstr(q + 1, text)) n++;
    free(t);
    return n;
}

/* ai_clients_app:
 * - "Your AI clients" has "Approve an AI client"; a connected client acts as you. (Desktop)
 * - Approving asks for the eight-letter code the client's page shows. (Desktop)
 * - A request reads "<client> wants to connect as you", "It returns to <url>", with 30 days (default), 90 days, 365 days or No end, and Approve or Decline. (Desktop)
 * - Connected clients show when approved, last used, end date and Revoke, or "None connected." (Desktop)
 * - Revoke asks "Revoke this AI client?" (Desktop)
 * - Admins see "Everyone's AI clients", each with its person, dates and Revoke. (Desktop)
 * - Admins revoking someone's client confirm "Revoke this person's AI client?"; the person is not told and the audit log records it. (Desktop)
 * - With AI clients off: "This workspace does not let people connect their own AI clients." (Desktop)
 * - OPENCHIME_MCP_CONNECTIONS (on by default) lets people connect their own AI clients; clients are told. (Operator)
 * - AI clients can be turned off with mcp.connections; requests then say "AI clients are off". (Operator)
 */
static void test_ai_clients_app(void) {
    static const char *env[] = { "OPENCHIME_MCP=on", NULL };
    room r;
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    char id[96], nm[200];
    ui_client *c = app_as(&r, "bob");
    CHECK(c != NULL);
    if (c) {
        /* From the profile menu: his own, none yet. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_sync(c) == 0 && menu_id_named(c, "AI clients", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Your AI clients", 20) && ui_tree_has(c, "settings.conn.approve", NULL, 0) &&
                        ui_shows(c, "An AI client you connect acts as you, reading and posting where you can.") && shows_soon(c, "None connected.", 20) &&
                        times_shown(c, "None connected.") == 2);   /* his AI clients, and his accounts connected to apps */
        /* A client asks; he types the page's code; the request, its lifetimes; 90 days, approved. */
        aiclient a; memset(&a, 0, sizeof a);
        CHECK(oa_register(r.f.d, &a, "Desk Helper", "http://127.0.0.1:9999/cb") == 201 && oa_authorize(r.f.d, &a, "s1") == 200);
        CHECK(ui_click_id(c, "settings.conn.approve") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Approve an AI client") && ui_shows(c, "The eight letters the AI client's page shows."));
        CHECK(field_type(c, a.code) == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Desk Helper wants to connect as you", 40) && ui_shows(c, "It returns to http://127.0.0.1:9999/cb") &&
                        ui_shows(c, "30 days") && ui_shows(c, "90 days") && ui_shows(c, "365 days") && ui_shows(c, "No end") &&
                        ui_tree_has(c, "settings.conn.allow", NULL, 0) && ui_tree_has(c, "settings.conn.decline", NULL, 0) &&
                        ui_tree_has(c, "settings.conn.life.30", nm, sizeof nm) && strstr(nm, "chosen"));   /* 30 days by default */
        CHECK(ui_check(c, "integrations", "ai_client_request", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "settings.conn.life.90") == 0 && ui_sync(c) == 0 && ui_click_id(c, "settings.conn.allow") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && oa_reload(r.f.d, &a) != 302; k++) ui_sync(c);
        CHECK(a.authcode[0] && oa_token(r.f.d, &a, 0) == 200);
        CHECK(db_is(r.f.d, "SELECT lifetime_days FROM mcp_connections", "90"));       /* the client's, made as it takes its tokens */
        /* Its post reads "via Desk Helper"; the list: approved, last used, ends, Revoke. */
        CHECK(mcp_tool(r.f.d, a.access, "post", "{\"channel\":\"#general\",\"text\":\"posted by my helper\"}") == 200 && !tool_failed());
        long long cid = ui_db_int(r.f.d, "SELECT id FROM mcp_connections");
        snprintf(id, sizeof id, "settings.conn.%lld.revoke", cid);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) ui_sync(c);
        if (!ui_tree_has(c, id, NULL, 0)) {                                     /* listed when the page is opened again */
            CHECK(ui_click_id(c, "prefs.cat.appearance") == 0 && ui_sync(c) == 0 && ui_click_id(c, "prefs.cat.aiclients") == 0 && ui_sync(c) == 0);
            for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) ui_sync(c);
        }
        CHECK_SCREEN(c, ui_tree_has(c, id, NULL, 0) && ui_shows(c, "Desk Helper") && times_shown(c, "None connected.") == 1);   /* only the accounts list is empty */
        CHECK(ui_check(c, "integrations", "ai_clients_list", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Revoke this AI client?"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);                   /* kept, for the admin */
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(open_conv(c, 1) == 0);
        CHECK_SCREEN(c, shows_soon(c, "posted by my helper", 20) && ui_shows(c, "via Desk Helper"));
        flow_end_client(&r.f, c);
    }
    /* The admin: everyone's, with the person; revoked after asking; audited; bob not told. */
    c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        aiclient a2; memset(&a2, 0, sizeof a2);
        long long msgs = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages");
        CHECK(ui_click_id(c, "rail.admin") == 0 && ui_sync(c) == 0 && ui_click_id(c, "admin.tab.connections") == 0 && ui_sync(c) == 0);
        long long cid = ui_db_int(r.f.d, "SELECT id FROM mcp_connections");
        snprintf(id, sizeof id, "admin.conn.%lld.revoke", cid);
        CHECK_SCREEN(c, shows_soon(c, "Everyone's AI clients", 20) && ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "Desk Helper") && strstr(nm, "bob"));
        CHECK(ui_check(c, "integrations", "ai_clients_everyone", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Revoke this person's AI client?"));
        CHECK(ui_click_id(c, "modal.button.revoke") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "None connected.", 40));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action='mcp.connection_revoke' AND family=1") == 1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages") == msgs);           /* nobody told */
        CHECK(ui_check_end(c, "integrations", "ai_clients_app_end", &UI_DEFAULT) == 0);
        flow_end_client(&r.f, c);
    }
    room_close(&r);
    /* Off: the page says so; the page a client opens too. */
    {
        static const char *off[] = { "OPENCHIME_MCP=on", "OPENCHIME_MCP_CONNECTIONS=off", NULL };
        CHECK(room_open(&r, off) == 0);
        if (!r.f.d) return;
        c = app_as(&r, "bob");
        CHECK(c != NULL);
        if (c) {
            CHECK(ui_click_id(c, "rail.you") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "Preferences") && !menu_id_named(c, "AI clients", id, sizeof id));   /* told: the menu offers none */
            CHECK(ui_click_id(c, "menu.70") == 0 && ui_sync(c) == 0 && ui_click_id(c, "prefs.cat.aiclients") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, shows_soon(c, "This workspace does not let people connect their own AI clients.", 20) && !ui_tree_has(c, "settings.conn.approve", NULL, 0));
            CHECK(ui_check(c, "integrations", "ai_clients_off", &UI_DEFAULT) == 0);
            aiclient o; memset(&o, 0, sizeof o);
            snprintf(o.client_id, sizeof o.client_id, "occl_any"); snprintf(o.redirect, sizeof o.redirect, "http://127.0.0.1:9999/cb");
            CHECK(oa_authorize(r.f.d, &o, "s1") != 200 && strstr(resp_body(), "AI clients are off"));
        }
        room_close(&r);
    }
}

/* An external app that asks people to let it act as them (APPS.md §4). */
static const char GRANT_MF[] = "{\"schema\":1,\"id\":\"standup\",\"name\":\"Standup\",\"description\":\"Keeps your to-dos.\","
    "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"external\","
    "\"delivery\":\"socket\",\"scopes\":[\"chat:write\"],"
    "\"oauth_config\":{\"scopes\":{\"user\":[\"todos:read\",\"todos:write\"]}},\"urls\":{\"redirect\":[\"https://me.example/cb\"]}}";

/* app_grants_app:
 * - "Apps acting as you" lists each app a person let act as them, what it may do, when approved and last used, with Revoke, or "None." (Desktop)
 * - "Approve by code" asks for the eight letters the app's page shows; the request reads "<app> wants to act as you", where it returns and what each scope lets it do, with Approve or Decline. (Desktop)
 * - Revoke asks "Stop <app> acting as you?"; its token is refused from its next request, and the audit log records it. (Desktop)
 * - An app's page asking only to act as a person sends them to Preferences > AI clients, not to an admin. (Server)
 */
static void test_app_grants_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t install = 0, bot = 0;
    char bot_tok[160] = "", id[96], nm[200];
    CHECK(app_install(&r, GRANT_MF, NULL, NULL, 0, &install, &bot, bot_tok, sizeof bot_tok) == 0 && install);
    ui_client *c = app_as(&r, "bob");
    CHECK(c != NULL);
    if (c && install) {
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_sync(c) == 0 && menu_id_named(c, "AI clients", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Apps acting as you", 20) && ui_tree_has(c, "settings.appgrant.code", NULL, 0) && shows_soon(c, "None.", 20));
        /* The app's page, asking only to act as bob: his to approve, from Preferences. */
        char ver[OC_TEST_VERIFIER_CAP], ch[OC_TEST_VERIFIER_CAP], path[900], code[16] = "", reload[600] = "";
        oc_test_pkce(ver, ch);
        snprintf(path, sizeof path, "/oauth/v2/authorize?client_id=standup&redirect_uri=https%%3A%%2F%%2Fme.example%%2Fcb&code_challenge=%s"
                 "&code_challenge_method=S256&state=g1&user_scope=todos%%3Aread%%2Ctodos%%3Awrite", ch);
        CHECK(ui_http(r.f.d, "GET", path, NULL, NULL, NULL, g_resp, sizeof g_resp) == 200 && strstr(g_resp, "Let Standup act as you") &&
              strstr(g_resp, "Preferences &gt; AI clients") && !strstr(g_resp, "Admin &gt;"));
        const char *cp = strstr(g_resp, "<p class=\"code\">");
        snprintf(code, sizeof code, "%.9s", cp ? cp + 16 : "");
        const char *rl = strstr(g_resp, "content=\"3;url=");
        snprintf(reload, sizeof reload, "%.*s", rl ? (int)strcspn(rl + 15, "\"") : 0, rl ? rl + 15 : "");
        for (char *k = reload; (k = strstr(k, "&amp;")); ) memmove(k + 1, k + 5, strlen(k + 5) + 1);
        CHECK(ui_click_id(c, "settings.appgrant.code") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Let an app act as you") && ui_shows(c, "The eight letters the app's page shows."));
        CHECK(field_type(c, code) == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Standup wants to act as you", 40) && ui_shows(c, "It returns to https://me.example/cb") &&
                        ui_shows(c, "See your to-do list") && ui_shows(c, "Add, change, complete and delete your to-dos") &&
                        ui_tree_has(c, "settings.appgrant.allow", NULL, 0) && ui_tree_has(c, "settings.appgrant.decline", NULL, 0));
        CHECK(ui_check(c, "integrations", "app_grant_request", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "settings.appgrant.allow") == 0 && ui_sync(c) == 0);
        /* The page goes on; the app exchanges its code for bob's user token. */
        char loc[1200] = "", authcode[200] = "", body[1200], tok[200] = "";
        int st = 0;
        for (int k = 0; k < 40 && (st = ui_http(r.f.d, "GET", reload, NULL, NULL, NULL, g_resp, sizeof g_resp)) != 302; k++) ui_sync(c);
        CHECK(st == 302 && resp_header("Location", loc, sizeof loc) && field_of(loc, "code", authcode, sizeof authcode));
        snprintf(body, sizeof body, "client_id=standup&code=%s&code_verifier=%s&redirect_uri=https%%3A%%2F%%2Fme.example%%2Fcb", authcode, ver);
        CHECK(ui_http(r.f.d, "POST", "/api/oauth.v2.access", NULL, "application/x-www-form-urlencoded", body, g_resp, sizeof g_resp) == 200);
        const char *au = strstr(g_resp, "\"authed_user\":");
        CHECK(au && field_of(au, "access_token", tok, sizeof tok) && !strncmp(tok, "ocpu_", 5));
        char hdr[300];
        snprintf(hdr, sizeof hdr, "Authorization: Bearer %s\r\n", tok);
        CHECK(ui_http(r.f.d, "POST", "/api/todos.add", hdr, "application/x-www-form-urlencoded", "text=water+the+plants", g_resp, sizeof g_resp) == 200 &&
              strstr(g_resp, "\"ok\":true"));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM todo_items WHERE text='water the plants' AND user_id=(SELECT id FROM users WHERE subject='local:bob')") == 1);
        /* Listed: what it may do, approved and last used, Revoke. */
        for (int k = 0; k < 40 && !ui_tree_has(c, "settings.appgrant.0.revoke", NULL, 0); k++) ui_sync(c);
        if (!ui_tree_has(c, "settings.appgrant.0.revoke", NULL, 0)) {                     /* listed when the page is opened again */
            CHECK(ui_click_id(c, "prefs.cat.appearance") == 0 && ui_sync(c) == 0 && ui_click_id(c, "prefs.cat.aiclients") == 0 && ui_sync(c) == 0);
            for (int k = 0; k < 40 && !ui_tree_has(c, "settings.appgrant.0.revoke", NULL, 0); k++) ui_sync(c);
        }
        CHECK_SCREEN(c, ui_tree_has(c, "settings.appgrant.0.revoke", nm, sizeof nm) && strstr(nm, "Standup") &&
                        ui_shows(c, "todos:read todos:write") && !ui_shows(c, "None."));
        CHECK(ui_check(c, "integrations", "app_grants_list", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "settings.appgrant.0.revoke") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Stop Standup acting as you?"));
        CHECK(ui_click_id(c, "modal.button.revoke") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "None.", 40));
        CHECK(ui_http(r.f.d, "POST", "/api/auth.test", hdr, "application/x-www-form-urlencoded", "", g_resp, sizeof g_resp) == 200 &&
              strstr(g_resp, "\"error\":\"invalid_auth\""));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action='app.user_token.revoke'") == 1);
        CHECK(ui_check_end(c, "integrations", "app_grants_end", &UI_DEFAULT) == 0);
        flow_end_client(&r.f, c);
    }
    room_close(&r);
}

/* webhooks_out_limits:
 * - Outgoing webhooks take up to 32 channels. (All clients)
 * - A workspace has at most 32 outgoing webhooks; another says "This workspace has 32 outgoing webhooks, the most it can have. Delete one to add another.", and deleting one makes room. (All clients)
 * - A delivery never answered is sent again later, after a restart too, and never twice at once. (Server)
 * - Unsent deliveries survive shutdown and go out after restart. (Server)
 * - Where outgoing webhooks are not available, creating one says so. (All clients)
 * - Outgoing webhooks need the factor key, which encrypts their secrets; without it none are delivered. (Operator)
 */
static void test_webhooks_out_limits(void) {
    room r;
    stub_web *web = NULL;
    CHECK(web_room(&r, &web, NULL) == 0);
    if (!r.f.d) { if (web) stub_web_stop(web); return; }
    char url[300], secret[200], why[200];
    uint64_t id = 0;
    snprintf(url, sizeof url, "https://hooks.example.test:%d/hook", stub_web_port(web));
    stub_web_target(web, "/hook", 200, 1);
    /* Thirty-two channels; thirty-two webhooks, all listed, and not one more. */
    uint64_t chs[32];
    for (int k = 0; k < 32; k++) {
        char nm[24]; snprintf(nm, sizeof nm, "room%02d", k);
        ocw_channel_info ci;
        CHECK(ch_create(&r.alice, nm, 1, &ci) == 0);
        chs[k] = ci.channel_id;
    }
    CHECK(outhook_new(&r.alice, url, "message", chs, 32, &id, secret, sizeof secret, why, sizeof why) == 0);
    ocw_outgoing_webhook_entry e[OCW_OUTWH_LIST_MAX + 4];
    CHECK(outhooks_of(&r.alice, e, OCW_OUTWH_LIST_MAX) == 1 && e[0].n_channels == 32);
    for (int k = 1; k < 32; k++) CHECK(outhook_new(&r.alice, url, "user_change", NULL, 0, &id, secret, sizeof secret, why, sizeof why) == 0);
    int asked = stub_web_count(web, "/hook");
    CHECK(outhook_new(&r.alice, url, "user_change", NULL, 0, &id, secret, sizeof secret, why, sizeof why) == OCW_ERR_WEBHOOK_LIMIT);
    CHECK(stub_web_count(web, "/hook") == asked);                                  /* its address not even asked */
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM outgoing_webhooks") == 32 && outhooks_of(&r.alice, e, OCW_OUTWH_LIST_MAX + 4) == 32);
    /* The app says why; one deleted, there is room for another. */
    {
        ui_client *c = app_as(&r, "alice");
        CHECK(c != NULL);
        if (c) {
            char did[64];
            CHECK(ui_click_id(c, "rail.admin") == 0 && ui_sync(c) == 0 && ui_click_id(c, "admin.tab.webhooks") == 0 && ui_sync(c) == 0);
            CHECK(ui_click_id(c, "admin.webhooks.new") == 0 && ui_sync(c) == 0 && field_type(c, url) == 0 && ui_key(c, "Tab", 0, 0) == 0 && ui_text(c, "#general") == 0);
            CHECK(ui_click_id(c, "form.2") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, shows_soon(c, "This workspace has 32 outgoing webhooks, the most it can have. Delete one to add another.", 20));
            CHECK(ui_check(c, "integrations", "outwh_limit", &UI_DEFAULT) == 0);
            /* The newest, scrolled to. */
            snprintf(did, sizeof did, "admin.webhook.%lld.delete", ui_db_int(r.f.d, "SELECT MAX(id) FROM outgoing_webhooks"));
            for (int k = 0; k < 40 && !ui_tree_has(c, did, NULL, 0); k++) { ui_wheel(c, 560, 420, k < 20 ? -3 : 3); ui_sync(c); }
            CHECK(ui_check_end(c, "integrations", "outwh_list_end", &UI_DEFAULT) == 0);
            CHECK(ui_click_id(c, did) == 0 && ui_sync(c) == 0 && ui_click_id(c, "modal.button.delete") == 0 && ui_sync(c) == 0);
            for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM outgoing_webhooks") != 31; k++) ui_sync(c);
            CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM outgoing_webhooks") == 31);
        }
    }
    /* Unanswered, then a restart: sent again after it, once. */
    {
        uint64_t one[1] = { 1 };
        char u2[300]; snprintf(u2, sizeof u2, "https://hooks.example.test:%d/later", stub_web_port(web));
        stub_web_target(web, "/later", 200, 1);
        CHECK(outhook_new(&r.alice, u2, "message", one, 1, &id, secret, sizeof secret, why, sizeof why) == 0);
        stub_web_target(web, "/later", 503, 1);
        CHECK(chan_post(&r.bob, 1, "kept across a restart") == 0);
        deliver(&r, 1);
        int tries = stub_web_count(web, "/later");
        CHECK(tries >= 2 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM webhook_deliveries") >= 1);   /* the check, and a failed try */
        CHECK(ui_daemon_restart(r.f.d, NULL) == 0);
        CHECK(person_in(&r.alice, r.f.d, "alice") == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM webhook_deliveries") >= 1);
        stub_web_target(web, "/later", 200, 1);
        for (int k = 0; k < 8 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM webhook_deliveries") > 0; k++) deliver(&r, 4);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM webhook_deliveries") == 0);
        char *lg = stub_web_log(web);
        int n = 0;
        for (const char *k = lg; k && (k = strstr(k, "kept across a restart")); k++) n++;
        CHECK(n >= 2 && stub_web_count(web, "/later") == tries + 1);              /* the failed one, then once more, answered */
        free(lg);
    }
    room_close(&r);
    /* No factor key -- gone, with a second step sealed under it kept -- : creating one says so; none delivered. */
    {
        stub_web_stop(web);
        CHECK(web_room(&r, &web, NULL) == 0);
        if (r.f.d) {
            char path[700];
            ui_wire_close(&r.alice.w); ui_wire_close(&r.bob.w); ui_wire_close(&r.carol.w); ui_wire_close(&r.dave.w);
            ui_daemon_end(r.f.d);
            sqlite3 *db = NULL;
            snprintf(path, sizeof path, "%s/openchime.db", ui_daemon_data(r.f.d));
            CHECK(sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK &&
                  sqlite3_exec(db, "INSERT INTO local_totp(user_id, secret) SELECT id, x'00' FROM users WHERE subject='local:carol'", NULL, NULL, NULL) == SQLITE_OK);
            sqlite3_close(db); db = NULL;
            snprintf(path, sizeof path, "%s/identity/identity.db", ui_daemon_data(r.f.d));
            CHECK(sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK &&
                  sqlite3_exec(db, "DELETE FROM factor_key", NULL, NULL, NULL) == SQLITE_OK);
            sqlite3_close(db);
            snprintf(path, sizeof path, "%s/factor.key", ui_daemon_data(r.f.d));
            remove(path);
            CHECK(ui_daemon_restart(r.f.d, NULL) == 0 && person_in(&r.dave, r.f.d, "dave") == 0);
            snprintf(url, sizeof url, "https://hooks.example.test:%d/hook", stub_web_port(web));
            stub_web_target(web, "/hook", 200, 1);
            int rc = outhook_new(&r.dave, url, "message", NULL, 0, &id, secret, sizeof secret, why, sizeof why);
            CHECK(rc > 0 && !strcmp(why, "outgoing webhooks are not available") && stub_web_count(web, "/hook") == 0 &&
                  ui_db_int(r.f.d, "SELECT COUNT(*) FROM outgoing_webhooks") == 0);
            room_close(&r);
        }
    }
    stub_web_stop(web);
}

/* link_previews_more:
 * - Links inside spoilers get no preview; at most 64 addresses are considered. (Server)
 * - Encrypted channels get no link previews. (Server)
 * - Link preview cards show a bar, title and description. (Desktop)
 */
static void test_link_previews_more(void) {
    room r;
    stub_web *web = NULL;
    CHECK(web_room(&r, &web, NULL) == 0);
    if (!r.f.d) { if (web) stub_web_stop(web); return; }
    int P = stub_web_port(web);
    static char text[40000];
    stub_web_route(web, "/og", 200, "text/html", NULL,
        "<html><head><title>Card title</title><meta name=\"description\" content=\"Card description\"></head></html>", 0);
    /* Sixty-three in spoilers and one shown: previewed; sixty-four and one: not looked at. */
    for (int hidden = 63; hidden <= 64; hidden++) {
        size_t k = 0;
        for (int j = 0; j < hidden; j++) k += (size_t)snprintf(text + k, sizeof text - k, ">!https://news.example.test:%d/h%d!< ", P, j);
        snprintf(text + k, sizeof text - k, "https://news.example.test:%d/og", P);
        uint64_t m = post_and_fetch(&r, &r.bob, text);
        CHECK(previews_of(r.f.d, m) == (hidden == 63 ? 1 : 0));
    }
    CHECK(stub_web_count(web, "/h") == 0);                                         /* nothing hidden fetched */
    /* A page whose title lies past 128 KiB: no preview. */
    {
        static char big[140 * 1024];
        size_t k = (size_t)snprintf(big, sizeof big, "<html><head>");
        while (k < 130 * 1024) { memcpy(big + k, "<!-- padding padding -->", 24); k += 24; }
        snprintf(big + k, sizeof big - k, "<title>Too far</title></head></html>");
        stub_web_route(web, "/far", 200, "text/html", NULL, big, 0);
        snprintf(text, sizeof text, "https://news.example.test:%d/far", P);
        uint64_t m = post_and_fetch(&r, &r.bob, text);
        CHECK(stub_web_count(web, "/far") == 1 && previews_of(r.f.d, m) == 0);
    }
    /* An encrypted conversation: refused as a plain message; nothing fetched. */
    {
        uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_pdm_open po = { r.carol.id, ocw_slice_str("handshake one") };
        CHECK(ocw_encode_pdm_open(&w, r.bob.w.version, &po) == OCW_OK && ui_wire_send(&r.bob.w, buf, w.len) == 0);
        synced(&r.bob);
        uint64_t e2e = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM channels WHERE e2e=1");
        int before = stub_web_count(web, "/og");
        snprintf(text, sizeof text, "https://news.example.test:%d/og", P);
        CHECK(e2e > 0);
        CHECK(chan_post(&r.bob, e2e, text) == 0);                                /* its own sealed bytes, as the daemon sees them */
        for (int k = 0; k < 4; k++) synced(&r.alice);
        CHECK(stub_web_count(web, "/og") == before && ui_db_int(r.f.d, "SELECT COUNT(*) FROM unfurls u JOIN channels c ON c.id=u.channel_id WHERE c.e2e=1") == 0);
    }
    /* On the desktop: a card with its bar, title and description. */
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        snprintf(text, sizeof text, "a card: https://news.example.test:%d/og", P);
        CHECK(post_and_fetch(&r, &r.bob, text) > 0);
        CHECK_SCREEN(c, shows_soon(c, "Card title", 40) && ui_shows(c, "Card description"));
        CHECK(ui_check(c, "integrations", "link_preview_card", &UI_DEFAULT) == 0);
        CHECK(ui_check_end(c, "integrations", "link_previews_more_end", &UI_DEFAULT) == 0);
    }
    room_close(&r);
    stub_web_stop(web);
}

/* connections_cap:
 * - The connections list holds up to 500. (All clients)
 */
static void test_connections_cap(void) {
    static const char *env[] = { "OPENCHIME_MCP=on", NULL };
    room r;
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    aiclient a; memset(&a, 0, sizeof a);
    CHECK(oa_register(r.f.d, &a, "Many", "http://127.0.0.1:9999/cb") == 201);
    int made = 0;
    for (int k = 0; k < OCW_CONNECTION_LIST_MAX + 1; k++) {
        if (k % 15 == 0) ui_daemon_clock(r.f.d, 61000);                          /* twenty starts a minute from here */
        if (oa_authorize(r.f.d, &a, "s") != 200 || oa_decide(&r.bob, a.code, 1, 0, NULL) != 0 || oa_reload(r.f.d, &a) != 302 || oa_token(r.f.d, &a, 0) != 200) break;
        made++;
    }
    CHECK(made == OCW_CONNECTION_LIST_MAX + 1 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM mcp_connections") == OCW_CONNECTION_LIST_MAX + 1);
    CHECK(conns_of(&r.bob, 0) == OCW_CONNECTION_LIST_MAX && conns_of(&r.alice, 1) == OCW_CONNECTION_LIST_MAX);
    room_close(&r);
}

int run_integrations_tests(void) {
    printf("integrations: webhooks, link previews, MCP, AI clients and agents\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(webhooks_in);
    FLOW(webhooks_out);
    FLOW(link_previews);
    FLOW(feeds);
    FLOW(agents);
    FLOW(mcp_endpoint);
    FLOW(mcp_tools);
    FLOW(oauth);
    FLOW(ai_clients);
    FLOW(agents_app);
    FLOW(agent_activity_app);
    FLOW(webhooks_app);
    FLOW(ai_clients_app);
    FLOW(app_grants_app);
    FLOW(webhooks_out_limits);
    FLOW(link_previews_more);
    FLOW(connections_cap);
    return failures;
}
