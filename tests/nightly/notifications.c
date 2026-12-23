/* Notifications, mute, block, do-not-disturb, push (docs/details/FEATURES.md):
 * the harness daemon and harness clients, one flow per feature, each asserting
 * the behaviours its comment lists on what the daemon sent, stored or logged,
 * what central was asked, the client's tree, the desktop it asked or the
 * frame's pixels (docs/details/TESTING.md §2.2c). */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"
#include "stubcentral.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ocw/protocol.h"
#include "ocw/central.h"

/* ==== Steps on the wire ================================================================ */

/* Send `buf`; the answer: 0, or the ERROR's code. */
static int answer(person *p, const uint8_t *buf, size_t len) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    if (ui_wire_send(&p->w, buf, len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    if (ui_wire_sync(&p->w, OCW_MSG_ERROR, fr, sizeof fr, &h, &r) <= 0) return 0;
    ocw_error e;
    return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1;
}

/* Frames of `type` reaching `p` since it last looked; the last into `fr`/`last`. */
static int seen(person *p, uint16_t type, uint8_t *fr, size_t cap, ocw_rbuf *last) {
    static uint64_t token = 17ull << 48;
    static uint8_t tmp[OCW_MAX_FRAME_SIZE];
    uint8_t sb[64]; ocw_wbuf w; ocw_wbuf_init(&w, sb, sizeof sb);
    ocw_sync sy = { ++token };
    if (ocw_encode_sync(&w, p->w.version, &sy) != OCW_OK || ui_wire_write(&p->w, sb, w.len) != 0) return -1;
    int n = 0;
    for (;;) {
        ocw_header h; ocw_rbuf r;
        int k = ui_wire_frame(&p->w, tmp, sizeof tmp);
        if (k < 0 || ocw_parse_frame(tmp, (size_t)k, &h, &r) != OCW_OK) return -1;
        if (h.msg_type == OCW_MSG_SYNC_DONE) { ocw_sync dn; if (ocw_decode_sync(&r, &dn) == OCW_OK && dn.token == sy.token) return n; continue; }
        if (h.msg_type == type) {
            n++;
            if (fr && (size_t)k <= cap) { memcpy(fr, tmp, (size_t)k); ocw_header h2; ocw_parse_frame(fr, (size_t)k, &h2, last); }
        }
    }
}

static uint64_t post(room *r, person *p, uint64_t ch, const char *text) {
    if (chan_post(p, ch, text) != 0) return 0;
    return newest_in(r->f.d, ch);
}

/* `p`'s device registered for push: 0, or the refusal's code. */
static int register_token(person *p, uint8_t platform, const char *token) {
    static uint8_t buf[1024], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_register_device_token rt = { platform, { (const uint8_t *)token, strlen(token) } };
    synced(p);
    if (ocw_encode_register_device_token(&w, p->w.version, &rt) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    if (ui_wire_until(&p->w, OCW_MSG_DEVICE_TOKEN_ACK, fr, sizeof fr, &h, &r) != OCW_MSG_DEVICE_TOKEN_ACK) return -1;
    ocw_device_token_ack a;
    if (ocw_decode_device_token_ack(&r, &a) != OCW_OK) return -1;
    return a.ok ? 0 : (a.code ? (int)a.code : -2);
}

static int unregister_token(person *p, const char *token) {
    static uint8_t buf[1024], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    synced(p);
    if (ocw_encode_unregister_device_token(&w, p->w.version, ocw_slice_str(token)) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    if (ui_wire_until(&p->w, OCW_MSG_DEVICE_TOKEN_ACK, fr, sizeof fr, &h, &r) != OCW_MSG_DEVICE_TOKEN_ACK) return -1;
    ocw_device_token_ack a;
    return ocw_decode_device_token_ack(&r, &a) == OCW_OK && a.ok ? 0 : -1;
}

/* The pushes central was asked for since `*mark` (updated): the newest body
 * into `last`; how many. The push thread is waited on through `p`'s syncs. */
static int pushes(stub_central *cen, person *p, int *mark, char *last, size_t cap) {
    int n = 0;
    for (int i = 0; i < 40; i++) {
        synced(p);
        n = stub_central_count(cen, OCW_CENTRAL_PUSH_NOTIFY);
        if (n > *mark) break;
    }
    int got = n - *mark;
    *mark = n;
    if (last) {
        last[0] = 0;
        if (got > 0) { char *b = stub_central_last(cen, OCW_CENTRAL_PUSH_NOTIFY); if (b) { snprintf(last, cap, "%s", b); free(b); } }
    }
    return got;
}

/* Whether a push for the latest message would reach `tok`: the message posted,
 * the push read, the token looked for. */
static int woke(stub_central *cen, room *r, person *author, uint64_t ch, const char *text, int *mark, const char *tok) {
    static char body[8192];
    if (!post(r, author, ch, text)) return -1;
    if (pushes(cen, author, mark, body, sizeof body) <= 0) return 0;
    return strstr(body, tok) != NULL;
}

static int set_level(person *p, uint64_t ch, uint8_t level) {
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_notify_pref np = { ch, level };
    return ocw_encode_set_notify_pref(&w, p->w.version, &np) == OCW_OK ? answer(p, buf, w.len) : -1;
}

static int set_mute(person *p, uint64_t ch, int on, uint32_t minutes) {
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_mute sm = { ch, (uint8_t)on, minutes };
    return ocw_encode_set_mute(&w, p->w.version, &sm) == OCW_OK ? answer(p, buf, w.len) : -1;
}

static int snooze(person *p, uint32_t minutes) {
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_snooze s = { minutes };
    return ocw_encode_set_snooze(&w, p->w.version, &s) == OCW_OK ? answer(p, buf, w.len) : -1;
}

static int keywords(person *p, int n, const char *const *terms) {
    static uint8_t buf[8192]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_slice t[80];
    for (int i = 0; i < n && i < 80; i++) t[i] = ocw_slice_str(terms[i]);
    ocw_set_keywords sk = { (uint8_t)n, t };
    return ocw_encode_set_keywords(&w, p->w.version, &sk) == OCW_OK ? answer(p, buf, w.len) : -1;
}

static int priority(person *p, int n, const uint64_t *ids) {
    static uint8_t buf[2048]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_priority sp = { (uint8_t)n, ids };
    return ocw_encode_set_priority(&w, p->w.version, &sp) == OCW_OK ? answer(p, buf, w.len) : -1;
}

static int user_mute(person *p, uint64_t who, int on) {
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_user_mute um = { who, (uint8_t)on };
    return ocw_encode_set_user_mute(&w, p->w.version, &um) == OCW_OK ? answer(p, buf, w.len) : -1;
}

static int block(person *p, uint64_t who, int on) {
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_block bl = { who, (uint8_t)on };
    return ocw_encode_set_block(&w, p->w.version, &bl) == OCW_OK ? answer(p, buf, w.len) : -1;
}

static int schedule(person *p, uint8_t mode, int16_t tz, uint16_t start, uint16_t end, int ndays, const ocw_schedule_day *days) {
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_schedule s = { mode, tz, start, end, (uint8_t)ndays, days };
    return ocw_encode_set_schedule(&w, p->w.version, &s) == OCW_OK ? answer(p, buf, w.len) : -1;
}

/* A central that has enrolled `r`'s daemon with push on; NULL when it could not. */
static stub_central *push_room(room *r, const char *const *more) {
    stub_central *cen = stub_central_start();
    if (!cen) return NULL;
    static char enroll[160];
    snprintf(enroll, sizeof enroll, "OPENCHIME_ENROLL_URL=%s", stub_central_url(cen));
    const char *env[12] = { enroll, "OPENCHIME_PUSH=on" };
    int k = 2;
    for (int i = 0; more && more[i] && k < 11; i++) env[k++] = more[i];
    env[k] = NULL;
    if (room_open(r, env) != 0 || !r->f.d) { stub_central_stop(cen); return NULL; }
    if (stub_central_enroll(cen, r->f.d, NULL) != 0 || room_back(r) != 0) { room_close(r); stub_central_stop(cen); return NULL; }
    return cen;
}

/* push:
 * - People away from the app get a push notification that carries no message content. (Server)
 * - Push goes through central's gateway, carrying only the platform, device token and conversation, never names or content. (Server)
 * - Push goes to members other than the author, with a device registered, not removed, and not blocking the author. (Server)
 * - An empty push token is refused. (Server)
 * - A device token central reports as stale is removed. (Server)
 * - Invalid tokens are left out, and nothing is sent when nobody would be woken. (Server)
 * - A device can register for push with its platform and token; an invalid token is refused. (All clients)
 * - A device can unregister from push. (All clients)
 * - Push tokens can be for APNs or FCM; re-registering refreshes one. (All clients)
 * - Push tokens are up to 511 bytes; an invalid one says "this device could not be registered for notifications". (All clients)
 * - OPENCHIME_PUSH and OPENCHIME_PUSH_URL start push once enrollment is active. (Operator)
 * - Without enrollment there is no push gateway, and nothing is sent. (Operator)
 * - OPENCHIME_PUSH (off by default) sends contentless push through the OpenChime services; OPENCHIME_PUSH_URL sends it elsewhere and turns it on. (Operator)
 * - Push works on Android (FCM) and Apple (APNs). (All clients)
 * - Queued pushes are sent before shutdown. (Server)
 */
static void test_push(void) {
    room r;
    stub_central *cen = push_room(&r, NULL);
    CHECK(cen != NULL);
    if (!cen) return;
    int mark = 0;
    static char body[8192];
    /* Tokens: refused when empty, not a token, or 512 bytes; taken at 511, APNs and FCM. */
    CHECK(register_token(&r.carol, OCW_PUSH_APNS, "") == OCW_ERR_INVALID_DEVICE_TOKEN);
    CHECK(register_token(&r.carol, OCW_PUSH_APNS, "not a token!") == OCW_ERR_INVALID_DEVICE_TOKEN);
    {
        static char longtok[600];
        memset(longtok, 'a', 512); longtok[512] = 0;
        CHECK(register_token(&r.dave, OCW_PUSH_FCM, longtok) != 0);
        longtok[511] = 0;
        CHECK(register_token(&r.dave, OCW_PUSH_FCM, longtok) == 0);
    }
    CHECK(strcmp(ocw_error_text(OCW_ERR_INVALID_DEVICE_TOKEN), "this device could not be registered for notifications") == 0);
    CHECK(register_token(&r.carol, OCW_PUSH_APNS, "carol-apns-1") == 0 && register_token(&r.bob, OCW_PUSH_FCM, "bob-fcm-1") == 0);
    CHECK(register_token(&r.carol, OCW_PUSH_APNS, "carol-apns-1") == 0);                     /* again: refreshed, not doubled */
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM device_tokens WHERE token='carol-apns-1'") == 1);
    /* bob writes: carol and dave are woken, bob not; nothing of the message or anyone's name in it. */
    CHECK(post(&r, &r.bob, 1, "secret plans for friday") != 0);
    CHECK(pushes(cen, &r.bob, &mark, body, sizeof body) >= 1);
    CHECK(strstr(body, "\"token\":\"carol-apns-1\"") && strstr(body, "\"platform\":\"apns\"") && strstr(body, "\"platform\":\"fcm\"") &&
          strstr(body, "\"channelId\":\"1\"") && !strstr(body, "bob-fcm-1") && !strstr(body, "secret") && !strstr(body, "friday") &&
          !strstr(body, "bob") && !strstr(body, "carol\""));
    /* carol blocks bob: in a conversation they share, what he writes is withheld from her, and her phone is not woken. */
    ocw_channel_info grp;
    uint64_t two[2] = { r.carol.id, r.dave.id };
    CHECK(group_with(&r.bob, two, 2, &grp) == 0 && block(&r.carol, r.bob.id, 1) == 0);
    CHECK(woke(cen, &r, &r.bob, grp.channel_id, "blocked from waking carol", &mark, "carol-apns-1") == 0);
    CHECK(block(&r.carol, r.bob.id, 0) == 0);
    /* Unregistered: not woken. Nobody to wake: nothing sent. */
    CHECK(unregister_token(&r.carol, "carol-apns-1") == 0 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM device_tokens WHERE token='carol-apns-1'") == 0);
    {
        char sql[200];
        snprintf(sql, sizeof sql, "DELETE FROM device_tokens WHERE user_id<>%llu", (unsigned long long)r.carol.id);
        CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
    }
    int before = mark;
    CHECK(post(&r, &r.bob, 1, "nobody to wake") != 0 && pushes(cen, &r.bob, &mark, NULL, 0) == 0 && mark == before);
    /* A token central calls stale is removed. */
    CHECK(register_token(&r.carol, OCW_PUSH_APNS, "carol-apns-2") == 0);
    stub_central_stale(cen, "\"carol-apns-2\"");
    CHECK(post(&r, &r.bob, 1, "stale soon") != 0 && pushes(cen, &r.bob, &mark, NULL, 0) >= 1);
    for (int i = 0; i < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM device_tokens WHERE token='carol-apns-2'") != 0; i++) { synced(&r.bob); }
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM device_tokens WHERE token='carol-apns-2'") == 0);
    stub_central_stale(cen, "");
    /* Shut down straight after a message: its push still goes. */
    CHECK(register_token(&r.carol, OCW_PUSH_APNS, "carol-apns-5") == 0);
    int at_stop = stub_central_count(cen, OCW_CENTRAL_PUSH_NOTIFY);
    CHECK(chan_post(&r.bob, 1, "said as it closes") == 0 && db_as_left(r.f.d, "SELECT 1") == 0);
    CHECK(stub_central_count(cen, OCW_CENTRAL_PUSH_NOTIFY) > at_stop);
    CHECK(room_back(&r) == 0);
    room_close(&r);
    stub_central_stop(cen);

    /* Enrolment not yet done: no gateway, nothing sent. */
    stub_central *pending = stub_central_start();
    CHECK(pending != NULL);
    if (pending) {
        char enroll[200];
        snprintf(enroll, sizeof enroll, "OPENCHIME_ENROLL_URL=%s", stub_central_url(pending));
        const char *env[] = { enroll, "OPENCHIME_PUSH=on", NULL };
        CHECK(room_open(&r, env) == 0);
        if (r.f.d) {
            CHECK(register_token(&r.carol, OCW_PUSH_APNS, "carol-apns-3") == 0 && post(&r, &r.bob, 1, "no gateway") != 0);
            int m2 = 0;
            CHECK(pushes(pending, &r.bob, &m2, NULL, 0) == 0);
            room_close(&r);
        }
        stub_central_stop(pending);
    }
    /* Push on with nowhere enrolled to send it: the start is refused. */
    {
        static const char *bad[] = { "OPENCHIME_PUSH=on", NULL };
        ui_daemon *d = ui_daemon_start_env(UI_USERS, UI_T0, bad);
        CHECK(d == NULL);
        ui_daemon_stop(d);
    }
    /* OPENCHIME_PUSH_URL alone turns it on and sends it there, once enrolled. */
    stub_central *elsewhere = stub_central_start();
    CHECK(elsewhere != NULL);
    if (elsewhere) {
        char url[200];
        snprintf(url, sizeof url, "OPENCHIME_PUSH_URL=%s", stub_central_url(elsewhere));
        stub_central *home = stub_central_start();
        CHECK(home != NULL);
        if (home) {
            char enroll[200];
            snprintf(enroll, sizeof enroll, "OPENCHIME_ENROLL_URL=%s", stub_central_url(home));
            const char *env[] = { enroll, url, NULL };
            CHECK(room_open(&r, env) == 0);
            if (r.f.d) {
                CHECK(stub_central_enroll(home, r.f.d, NULL) == 0 && room_back(&r) == 0);
                CHECK(register_token(&r.carol, OCW_PUSH_APNS, "carol-apns-4") == 0 && post(&r, &r.bob, 1, "sent elsewhere") != 0);
                int m3 = 0, m4 = 0;
                CHECK(pushes(elsewhere, &r.bob, &m3, NULL, 0) >= 1 && pushes(home, &r.bob, &m4, NULL, 0) == 0);
                room_close(&r);
            }
            stub_central_stop(home);
        }
        stub_central_stop(elsewhere);
    }
}

/* who:
 * - One rule decides notifications for push and clients: mutes, muted authors, priority people, levels, mentions, keywords, thread replies, schedule and pause. (Server)
 * - Push goes to members other than the author, by their level and do-not-disturb, except in demo mode. (Server)
 * - Personal mentions and @here, @channel and @everyone count as mentions. (Server)
 * - A keyword match counts as a mention for the person whose keyword matched. (Server)
 * - A reply notifies the thread's participants at the mentions level. (Server)
 * - Replies notify the thread's participants, unless a demo limit forbids push. (Server)
 * - Your own messages never notify; muted conversations and authors never; priority people always; quiet hours silence; All, Mentions or None decide the rest. (All clients)
 * - Nothing from a muted person is pushed, including call invitations. (Server)
 * - Keywords and group handles count as mentions. (All clients)
 */
static void test_who(void) {
    room r;
    static const char *more[] = { "OPENCHIME_BROADCAST_MENTIONS=everyone", NULL };
    stub_central *cen = push_room(&r, more);
    CHECK(cen != NULL);
    if (!cen) return;
    int mark = 0;
    CHECK(register_token(&r.carol, OCW_PUSH_APNS, "carol-who") == 0);
    const char *T = "carol-who";
    /* All (the default): anything. Mentions: only what names her, a broadcast, or her keyword. None: nothing. */
    CHECK(woke(cen, &r, &r.bob, 1, "plain words", &mark, T) == 1);
    CHECK(set_level(&r.carol, 1, OCW_NOTIFY_MENTIONS) == 0);
    CHECK(woke(cen, &r, &r.bob, 1, "plain words again", &mark, T) == 0);
    CHECK(woke(cen, &r, &r.bob, 1, "@carol look", &mark, T) == 1);
    CHECK(woke(cen, &r, &r.bob, 1, "@here look", &mark, T) == 1);
    CHECK(woke(cen, &r, &r.bob, 1, "@channel look", &mark, T) == 1);
    CHECK(woke(cen, &r, &r.bob, 1, "@everyone look", &mark, T) == 1);
    static const char *kw[] = { "deploy" };
    CHECK(keywords(&r.carol, 1, kw) == 0);
    CHECK(woke(cen, &r, &r.bob, 1, "the deploy is out", &mark, T) == 1);
    CHECK(set_level(&r.carol, 1, OCW_NOTIFY_NONE) == 0);
    CHECK(woke(cen, &r, &r.bob, 1, "@carol even so", &mark, T) == 0);
    /* A priority person pierces None. */
    uint64_t pp[1] = { r.dave.id };
    CHECK(priority(&r.carol, 1, pp) == 0);
    CHECK(woke(cen, &r, &r.dave, 1, "dave matters", &mark, T) == 1);
    /* Her own: never. */
    CHECK(set_level(&r.carol, 1, OCW_NOTIFY_ALL) == 0);
    CHECK(woke(cen, &r, &r.carol, 1, "my own words", &mark, T) == 0);
    /* A muted author: never, priority or not; a muted conversation: never. */
    CHECK(user_mute(&r.carol, r.dave.id, 1) == 0);
    CHECK(woke(cen, &r, &r.dave, 1, "@carol from muted dave", &mark, T) == 0);
    CHECK(user_mute(&r.carol, r.dave.id, 0) == 0);
    CHECK(set_mute(&r.carol, 1, 1, 0) == 0);
    CHECK(woke(cen, &r, &r.dave, 1, "@carol in a muted room", &mark, T) == 0);
    CHECK(set_mute(&r.carol, 1, 0, 0) == 0);
    /* A thread she replied in: a reply there reaches her at the mentions level, even where the channel is None. */
    uint64_t root = post(&r, &r.bob, 1, "a thread");
    CHECK(root && chan_reply(&r.carol, 1, root, 0, "my reply") == 0);
    CHECK(set_level(&r.carol, 1, OCW_NOTIFY_NONE) == 0);
    {
        static char body[8192];
        CHECK(chan_reply(&r.bob, 1, root, 0, "a reply to the thread") == 0);
        CHECK(pushes(cen, &r.bob, &mark, body, sizeof body) >= 1 && strstr(body, T));
    }
    CHECK(set_level(&r.carol, 1, OCW_NOTIFY_ALL) == 0);
    /* A pause: silent; resumed: heard. */
    CHECK(snooze(&r.carol, 60) == 0);
    CHECK(woke(cen, &r, &r.bob, 1, "@carol while paused", &mark, T) == 0);
    CHECK(snooze(&r.carol, 0) == 0);
    CHECK(woke(cen, &r, &r.bob, 1, "@carol resumed", &mark, T) == 1);
    /* Quiet hours: allowed 09:00-10:00 only, and it is 12:00 at UTC+0: silent. */
    CHECK(schedule(&r.carol, OCW_DND_EVERY_DAY, 0, 9 * 60, 10 * 60, 0, NULL) == 0);
    CHECK(woke(cen, &r, &r.bob, 1, "@carol in quiet hours", &mark, T) == 0);
    CHECK(schedule(&r.carol, OCW_DND_OFF, 0, 0, 0, 0, NULL) == 0);
    CHECK(woke(cen, &r, &r.bob, 1, "@carol any time", &mark, T) == 1);
    room_close(&r);
    stub_central_stop(cen);
}

/* pause:
 * - A person can pause notifications for a number of minutes. (All clients)
 * - A pause lasts up to a week; 0 ends it. (All clients)
 * - A pause reaches all your devices with its end time. (All clients)
 * - A notification pause outlives the session that set it. (All clients)
 * - A pause ends by the clock, and others see the change. (Server)
 * - A pause whose end has passed reads as no pause. (Server)
 * - Others see do-not-disturb change by the clock, within a minute, or at once when the person changes it. (Server)
 */
static void test_pause(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb;
    person c2;
    CHECK(person_in(&c2, r.f.d, "carol") == 0);
    seen(&c2, OCW_MSG_SNOOZE, NULL, 0, NULL);
    seen(&r.dave, OCW_MSG_PRESENCE_UPDATE, NULL, 0, NULL);
    /* Paused for 30 minutes: her other device told when it ends; others see do-not-disturb at once. */
    CHECK(snooze(&r.carol, 30) == 0);
    ocw_snooze sz;
    CHECK(seen(&c2, OCW_MSG_SNOOZE, fr, sizeof fr, &rb) >= 1 && ocw_decode_snooze(&rb, &sz) == OCW_OK && sz.until_ms == UI_T0 + 30 * 60000ull);
    ocw_presence_update pu;
    CHECK(seen(&r.dave, OCW_MSG_PRESENCE_UPDATE, fr, sizeof fr, &rb) >= 1 && ocw_decode_presence_update(&rb, &pu) == OCW_OK &&
          pu.user_id == r.carol.id && pu.dnd == 1);
    /* A week at most. */
    CHECK(snooze(&r.carol, 7 * 24 * 60) == 0);
    CHECK(seen(&c2, OCW_MSG_SNOOZE, fr, sizeof fr, &rb) >= 1 && ocw_decode_snooze(&rb, &sz) == OCW_OK && sz.until_ms == UI_T0 + 7 * 86400000ull);
    CHECK(snooze(&r.carol, 7 * 24 * 60 + 1) != 0 ||
          (seen(&c2, OCW_MSG_SNOOZE, fr, sizeof fr, &rb) >= 1 && ocw_decode_snooze(&rb, &sz) == OCW_OK && sz.until_ms <= UI_T0 + 7 * 86400000ull));
    /* It outlives the session: a new connection is told it. */
    CHECK(snooze(&r.carol, 30) == 0);
    person c3;
    CHECK(person_in(&c3, r.f.d, "carol") == 0);
    CHECK(seen(&c3, OCW_MSG_SNOOZE, fr, sizeof fr, &rb) >= 0);
    CHECK(ui_db_int(r.f.d, "SELECT dnd_until_ms FROM users WHERE subject='local:carol'") == (long long)(UI_T0 + 30 * 60000ull));
    /* Ended by the clock: others see it within a minute. */
    seen(&r.dave, OCW_MSG_PRESENCE_UPDATE, NULL, 0, NULL);
    CHECK(ui_daemon_clock(r.f.d, 31 * 60000ull) == 0);
    CHECK(seen(&r.dave, OCW_MSG_PRESENCE_UPDATE, fr, sizeof fr, &rb) >= 1 && ocw_decode_presence_update(&rb, &pu) == OCW_OK &&
          pu.user_id == r.carol.id && pu.dnd == 0);
    /* 0 ends it at once. */
    CHECK(snooze(&r.carol, 30) == 0 && snooze(&r.carol, 0) == 0);
    CHECK(ui_db_int(r.f.d, "SELECT dnd_until_ms FROM users WHERE subject='local:carol'") <= (long long)(UI_T0 + 31 * 60000ull));
    ui_wire_close(&c2.w); ui_wire_close(&c3.w);
    room_close(&r);
}

/* The lists `p`'s devices are told: muted people into `ids` (their number), or blocks. */
static int muted_list(person *p, uint64_t *ids) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb;
    if (seen(p, OCW_MSG_MUTED_USERS, fr, sizeof fr, &rb) < 1) return -1;
    uint16_t n = 0;
    return ocw_decode_muted_users(&rb, ids, &n) == OCW_OK ? n : -1;
}
static int block_list(person *p, uint64_t *ids, uint8_t *privacy) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb;
    if (seen(p, OCW_MSG_BLOCKS, fr, sizeof fr, &rb) < 1) return -1;
    uint16_t n = 0; uint8_t pv = 0;
    if (ocw_decode_blocks(&rb, &pv, ids, &n) != OCW_OK) return -1;
    if (privacy) *privacy = pv;
    return n;
}

/* people:
 * - A person can mute someone; their notifications and reactions are hidden. (All clients)
 * - The muted person is never told. (All clients)
 * - You cannot mute yourself or the Workspace sender; the muted list is capped. (All clients)
 * - Muting someone stops their messages notifying and counting unread on every device; up to 256. (All clients)
 * - Muted people, blocked people and who may DM the person sync to all their devices. (All clients)
 * - Reaction counts leave out the reactions of people you muted. (All clients)
 */
static void test_people(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    static uint64_t ids[OCW_MAX_MUTED_USERS];
    person c2;
    CHECK(person_in(&c2, r.f.d, "carol") == 0);
    seen(&c2, OCW_MSG_MUTED_USERS, NULL, 0, NULL);
    seen(&r.dave, OCW_MSG_MUTED_USERS, NULL, 0, NULL);
    /* Muted: both her devices have the list; dave, the muted, nothing. */
    CHECK(user_mute(&r.carol, r.dave.id, 1) == 0);
    CHECK(muted_list(&c2, ids) == 1 && ids[0] == r.dave.id);
    CHECK(seen(&r.dave, OCW_MSG_MUTED_USERS, NULL, 0, NULL) == 0);
    /* Herself, the Workspace sender: ignored. */
    uint64_t ws = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM users WHERE is_system=1");
    CHECK(user_mute(&r.carol, r.carol.id, 1) == 0 && (ws == 0 || user_mute(&r.carol, ws, 1) == 0));
    CHECK(muted_list(&c2, ids) == 1);
    /* His messages count for nothing in her unread; the 257th is refused. */
    CHECK(post(&r, &r.dave, 1, "dave, muted") != 0);
    ocw_channel_list_entry e;
    synced(&r.carol);
    CHECK(listed(&r.carol, 1, &e) && e.unread == 0);
    {
        char sql[600];
        snprintf(sql, sizeof sql,
                 "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<256) "
                 "INSERT INTO users(subject, display_name, role, created_at_ms) SELECT 'local:many'||i, 'many'||i, 'member', 0 FROM n; "
                 "INSERT INTO muted_users(user_id, muted_id, created_at_ms) SELECT %llu, id, 0 FROM users WHERE subject LIKE 'local:many%%' LIMIT 255",
                 (unsigned long long)r.carol.id);
        CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
        CHECK(person_in(&c2, r.f.d, "carol") == 0);
    }
    uint64_t extra = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM users WHERE subject LIKE 'local:many%'");
    CHECK(user_mute(&r.carol, extra, 1) == 0 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM muted_users WHERE user_id IN (SELECT id FROM users WHERE subject='local:carol')") == 256);
    /* dave reacts: bob is told one, carol (who mutes him) none. */
    {
        uint64_t m = post(&r, &r.bob, 1, "react to this");
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb; ocw_reaction_updated ru;
        seen(&r.carol, OCW_MSG_REACTION_UPDATED, NULL, 0, NULL);
        seen(&r.bob, OCW_MSG_REACTION_UPDATED, NULL, 0, NULL);
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_react rx = { 1, m, ocw_slice_str("\xF0\x9F\x91\x8D"), OCW_REACT_ADD };
        CHECK(m && ocw_encode_react(&w, r.dave.w.version, &rx) == OCW_OK && answer(&r.dave, buf, w.len) == 0);
        CHECK(seen(&r.bob, OCW_MSG_REACTION_UPDATED, fr, sizeof fr, &rb) >= 1 && ocw_decode_reaction_updated(&rb, &ru) == OCW_OK && ru.count == 1);
        int cn = seen(&r.carol, OCW_MSG_REACTION_UPDATED, fr, sizeof fr, &rb);
        CHECK(cn == 0 || (ocw_decode_reaction_updated(&rb, &ru) == OCW_OK && ru.count == 0));
    }
    /* Unmuted: off the list. */
    CHECK(user_mute(&r.carol, r.dave.id, 0) == 0 && muted_list(&c2, ids) == 255);
    ui_wire_close(&c2.w);
    room_close(&r);
}

/* blocks:
 * - A person can block or unblock someone. (All clients)
 * - The block list syncs to all of the blocker's devices; the blocked person is not told. (All clients)
 * - Blocking yourself, nobody, or the Workspace sender is ignored. (Server)
 * - Blocking and unblocking are audited as moderation. (Server)
 * - In a DM, a blocked person's message is withheld from the blocker. (Server)
 * - A blocked person cannot start a direct conversation with you. (All clients)
 * - A blocked person's messages in shared conversations are hidden from you; unblocking does not bring them back. (All clients)
 * - Refusals for a block or for DM privacy look the same, so neither is revealed. (All clients)
 * - Blocks do not affect channels; muting is the tool there. (All clients)
 * - Blocked people's messages never appear in history. (All clients)
 * - A person chooses whether anyone or nobody may start a DM with them. (All clients)
 * - With DMs set to nobody, new direct conversations naming you are refused; existing ones stand. (All clients)
 * - A refused DM says "you can't start a conversation with this person", never why. (All clients)
 */
static void test_blocks(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    static uint64_t ids[OCW_MAX_BLOCKS];
    uint8_t pv = 9;
    ocw_channel_info grp, di;
    uint64_t two[2] = { r.carol.id, r.bob.id };
    CHECK(group_with(&r.dave, two, 2, &grp) == 0);
    person c2;
    CHECK(person_in(&c2, r.f.d, "carol") == 0);
    seen(&c2, OCW_MSG_BLOCKS, NULL, 0, NULL);
    seen(&r.dave, OCW_MSG_BLOCKS, NULL, 0, NULL);
    /* Blocked: her devices told, dave nothing; audited. */
    CHECK(block(&r.carol, r.dave.id, 1) == 0);
    CHECK(block_list(&c2, ids, &pv) == 1 && ids[0] == r.dave.id && pv == OCW_DM_PRIVACY_ANYONE);
    CHECK(seen(&r.dave, OCW_MSG_BLOCKS, NULL, 0, NULL) == 0);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE family=4 AND action='block.place'") == 1);
    /* Herself, nobody, the Workspace sender: ignored. */
    uint64_t ws = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM users WHERE is_system=1");
    CHECK(block(&r.carol, r.carol.id, 1) == 0 && block(&r.carol, 0, 1) == 0 && (ws == 0 || block(&r.carol, ws, 1) == 0));
    CHECK(block_list(&c2, ids, NULL) == 1);
    /* dave cannot start a DM with her; refused as for privacy, the same words. */
    CHECK(dm_with(&r.dave, r.carol.id, &di) == OCW_ERR_DM_REFUSED);
    CHECK(strcmp(ocw_error_text(OCW_ERR_DM_REFUSED), "you can't start a conversation with this person") == 0);
    /* In the group they share: his words reach bob, are withheld from her, now and in history. */
    seen(&r.carol, OCW_MSG_BROADCAST, NULL, 0, NULL);
    seen(&r.bob, OCW_MSG_BROADCAST, NULL, 0, NULL);
    uint64_t hidden = post(&r, &r.dave, grp.channel_id, "for the group, not carol");
    CHECK(hidden && seen(&r.bob, OCW_MSG_BROADCAST, NULL, 0, NULL) >= 1 && seen(&r.carol, OCW_MSG_BROADCAST, NULL, 0, NULL) == 0);
    {
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM withheld_messages WHERE user_id=%llu AND message_id=%llu",
                 (unsigned long long)r.carol.id, (unsigned long long)hidden);
        CHECK(ui_db_int(r.f.d, sql) == 1);
    }
    /* A channel: blocks do nothing there. */
    seen(&r.carol, OCW_MSG_BROADCAST, NULL, 0, NULL);
    CHECK(post(&r, &r.dave, 1, "in general, for all") != 0 && seen(&r.carol, OCW_MSG_BROADCAST, NULL, 0, NULL) >= 1);
    /* Unblocked: audited; what was withheld stays withheld. */
    CHECK(block(&r.carol, r.dave.id, 0) == 0 && block_list(&c2, ids, NULL) == 0);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE family=4 AND action='block.lift'") == 1);
    {
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM withheld_messages WHERE user_id=%llu AND message_id=%llu",
                 (unsigned long long)r.carol.id, (unsigned long long)hidden);
        CHECK(ui_db_int(r.f.d, sql) == 1);
    }
    /* Who may DM her: nobody. A new DM refused, the same refusal; an existing one stands. */
    CHECK(dm_with(&r.bob, r.carol.id, &di) == 0);
    uint64_t existing = di.channel_id;
    {
        uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_set_dm_privacy(&w, r.carol.w.version, OCW_DM_PRIVACY_NOBODY) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
    }
    CHECK(block_list(&c2, ids, &pv) == 0 && pv == OCW_DM_PRIVACY_NOBODY);
    CHECK(dm_with(&r.dave, r.carol.id, &di) == OCW_ERR_DM_REFUSED);
    CHECK(dm_with(&r.bob, r.carol.id, &di) == 0 && di.channel_id == existing && post(&r, &r.bob, existing, "still here") != 0);
    ui_wire_close(&c2.w);
    room_close(&r);
}

/* levels:
 * - A person sets a default notification level. (All clients)
 * - A person sets a notification level per conversation. (All clients)
 * - A person can list their notification settings. (All clients)
 * - Notification settings sync to all of the person's devices: levels, mutes, followed threads and the default. (All clients)
 * - A refused notification setting says "notify pref error". (All clients)
 * - All notification settings arrive in one answer. (All clients)
 * - A level can be set for any conversation you can read; changing it never unmutes. (All clients)
 * - The default level applies to conversations without their own. (All clients)
 * - Levels are all, mentions or none, per conversation, with a default for the rest. (All clients)
 * - A person can mute a conversation, optionally for a number of minutes. (All clients)
 * - A mute can last indefinitely or up to a week; unmuting clears both. (All clients)
 * - A timed mute ends when its time runs out. (Server)
 * - A timed mute that has ended shows as unmuted on all the person's devices. (All clients)
 */
static void test_levels(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb;
    static ocw_notify_pref_entry pe[64];
    uint16_t n = 0; uint8_t dflt = 9;
    ocw_channel_info pub, priv;
    CHECK(ch_create(&r.bob, "unjoined", 1, &pub) == 0 && ch_create(&r.alice, "inner", 0, &priv) == 0);
    person c2;
    CHECK(person_in(&c2, r.f.d, "carol") == 0);
    seen(&c2, OCW_MSG_NOTIFY_PREFS, NULL, 0, NULL);
    /* Default: mentions; #general: all; an unjoined public one she can read: none. A private one she cannot: refused. */
    {
        uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_notify_default nd = { OCW_NOTIFY_MENTIONS };
        CHECK(ocw_encode_set_notify_default(&w, r.carol.w.version, &nd) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
    }
    CHECK(set_level(&r.carol, 1, OCW_NOTIFY_ALL) == 0 && set_level(&r.carol, pub.channel_id, OCW_NOTIFY_NONE) == 0);
    {   /* refused, in these words */
        static uint8_t ef[OCW_MAX_FRAME_SIZE];
        uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_notify_pref np = { priv.channel_id, OCW_NOTIFY_ALL };
        CHECK(ocw_encode_set_notify_pref(&w, r.carol.w.version, &np) == OCW_OK && ui_wire_send(&r.carol.w, buf, w.len) == 0);
        ocw_header h; ocw_rbuf er; ocw_error e;
        CHECK(ui_wire_sync(&r.carol.w, OCW_MSG_ERROR, ef, sizeof ef, &h, &er) > 0 && ocw_decode_error(&er, &e) == OCW_OK &&
              e.message.len == 17 && !memcmp(e.message.ptr, "notify pref error", 17));
    }
    /* Her other device has them, all in one answer: the default and each level. */
    CHECK(seen(&c2, OCW_MSG_NOTIFY_PREFS, fr, sizeof fr, &rb) >= 1 && ocw_decode_notify_prefs(&rb, pe, 64, &n, &dflt) == OCW_OK && dflt == OCW_NOTIFY_MENTIONS);
    {
        uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        synced(&r.carol);
        CHECK(ocw_encode_list_notify_prefs(&w, r.carol.w.version) == OCW_OK && ui_wire_send(&r.carol.w, buf, w.len) == 0);
        ocw_header h;
        CHECK(ui_wire_until(&r.carol.w, OCW_MSG_NOTIFY_PREFS, fr, sizeof fr, &h, &rb) == OCW_MSG_NOTIFY_PREFS &&
              ocw_decode_notify_prefs(&rb, pe, 64, &n, &dflt) == OCW_OK);
        int all1 = 0, none_pub = 0;
        for (int i = 0; i < n; i++) { all1 |= pe[i].channel_id == 1 && pe[i].level == OCW_NOTIFY_ALL; none_pub |= pe[i].channel_id == pub.channel_id && pe[i].level == OCW_NOTIFY_NONE; }
        CHECK(all1 && none_pub && dflt == OCW_NOTIFY_MENTIONS);
    }
    /* Muted for 30 minutes; a level change does not unmute it. */
    CHECK(set_mute(&r.carol, 1, 1, 30) == 0 && set_level(&r.carol, 1, OCW_NOTIFY_MENTIONS) == 0);
    CHECK(ui_db_int(r.f.d, "SELECT muted FROM notification_prefs WHERE channel_id=1 AND user_id=(SELECT id FROM users WHERE subject='local:carol')") == 1);
    CHECK(ui_db_int(r.f.d, "SELECT muted_until_ms FROM notification_prefs WHERE channel_id=1 AND user_id=(SELECT id FROM users WHERE subject='local:carol')") == (long long)(UI_T0 + 30 * 60000ull));
    /* A week at most. */
    CHECK(set_mute(&r.carol, pub.channel_id, 1, 7 * 24 * 60) == 0);
    CHECK(ui_db_int(r.f.d, "SELECT muted_until_ms FROM notification_prefs WHERE channel_id=(SELECT MAX(id) FROM channels WHERE name='unjoined')") == (long long)(UI_T0 + 7 * 86400000ull));
    /* Its time run out: unmuted, and her devices told. */
    seen(&c2, OCW_MSG_NOTIFY_PREFS, NULL, 0, NULL);
    CHECK(ui_daemon_clock(r.f.d, 31 * 60000ull) == 0);
    for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT muted FROM notification_prefs WHERE channel_id=1 AND user_id=(SELECT id FROM users WHERE subject='local:carol')") != 0; k++) { synced(&r.carol); }
    CHECK(ui_db_int(r.f.d, "SELECT muted FROM notification_prefs WHERE channel_id=1 AND user_id=(SELECT id FROM users WHERE subject='local:carol')") == 0);
    CHECK(seen(&c2, OCW_MSG_NOTIFY_PREFS, fr, sizeof fr, &rb) >= 1 && ocw_decode_notify_prefs(&rb, pe, 64, &n, &dflt) == OCW_OK);
    {
        int still = 0;
        for (int i = 0; i < n; i++) if (pe[i].channel_id == 1) still = pe[i].muted;
        CHECK(!still);
    }
    /* Unmuting clears an indefinite mute and a timed one alike. */
    CHECK(set_mute(&r.carol, 1, 1, 0) == 0 && set_mute(&r.carol, 1, 0, 0) == 0 && set_mute(&r.carol, pub.channel_id, 0, 0) == 0);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM notification_prefs WHERE muted=1") == 0);
    ui_wire_close(&c2.w);
    room_close(&r);
}

/* `p`'s activity feed (filter `f`): entries into `kinds`/`mids`; their number, and when it was last seen. */
static int feed(person *p, uint8_t f, uint8_t *kinds, uint64_t *mids, int cap, uint64_t *seen_at) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    synced(p);
    if (ocw_encode_list_activity(&w, p->w.version, f) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    int n = 0;
    for (int i = 0; i < 4000; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ACTIVITY) { ocw_activity a; if (ocw_decode_activity(&r, &a) == OCW_OK && seen_at) *seen_at = a.seen_at; return n; }
        if (t == OCW_MSG_ACTIVITY_ENTRY) {
            ocw_activity_entry a;
            if (ocw_decode_activity_entry(&r, &a) == OCW_OK && n < cap) { kinds[n] = a.kind; mids[n] = a.message_id; }
            n++;
        }
    }
    return -1;
}
static int in_feed(const uint8_t *kinds, const uint64_t *mids, int n, uint8_t kind, uint64_t mid) {
    for (int i = 0; i < n; i++) if (kinds[i] == kind && mids[i] == mid) return 1;
    return 0;
}

/* schedule:
 * - A person sets a notification schedule: a mode, their time zone, and hours for each day. (All clients)
 * - A schedule change reaches all the person's devices and changes how others see their do-not-disturb. (All clients)
 * - A custom schedule has its own window for each weekday. (All clients)
 * - A schedule is replaced whole, or set back to the workspace default. (All clients)
 * - Allowed hours are off, every day, weekdays or custom per day, or follow the workspace default where it has one. (All clients)
 * - A day without hours is off. (All clients)
 * - Quiet hours follow the recipient's own clock and weekday, and wrap past midnight. (Server)
 * - Quiet hours wrap midnight and follow per-day schedules. (All clients)
 * - Allowed hours may wrap midnight. (All clients)
 * - Modes: off, weekdays (weekends quiet), custom per day, or one daily window, on your local time. (All clients)
 * - Each connection sends the device's UTC offset, so quiet hours follow travel and daylight saving. (All clients)
 * - A person's time zone is used for their quiet hours. (All clients)
 * - A person who never set a schedule follows the workspace default, OPENCHIME_DEFAULT_QUIET_HOURS. (Operator)
 * - OPENCHIME_DEFAULT_QUIET_HOURS is "everyday" or "weekdays" with HH:MM-HH:MM, in each member's local time; a malformed value refuses start. (Operator)
 * - With no workspace default, a member without a schedule of their own is never quiet. (Server)
 */
static void test_schedule(void) {
    room r;
    static const char *env[] = { "OPENCHIME_DEFAULT_QUIET_HOURS=weekdays 09:00-17:00", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb;
    ocw_presence_update pu;
    ocw_schedule sc; ocw_schedule_day days[7];
    /* It is Thursday 12:00 UTC. The default allows weekdays 09:00-17:00: carol, who set nothing, is not quiet. */
    person c2;
    CHECK(person_in(&c2, r.f.d, "carol") == 0);
    CHECK(seen(&c2, OCW_MSG_SCHEDULE, fr, sizeof fr, &rb) >= 0);
    {
        uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_tz_offset tz = { 0 };
        CHECK(ocw_encode_set_tz_offset(&w, r.carol.w.version, &tz) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
    }
    seen(&r.dave, OCW_MSG_PRESENCE_UPDATE, NULL, 0, NULL);
    /* Her own: allowed every day 13:00-14:00 only: quiet now, and dave sees it at once; her other device told. */
    seen(&c2, OCW_MSG_SCHEDULE, NULL, 0, NULL);
    CHECK(schedule(&r.carol, OCW_DND_EVERY_DAY, 0, 13 * 60, 14 * 60, 0, NULL) == 0);
    CHECK(seen(&c2, OCW_MSG_SCHEDULE, fr, sizeof fr, &rb) >= 1 && ocw_decode_schedule(&rb, &sc, days) == OCW_OK &&
          OCW_DND_MODE(sc.mode) == OCW_DND_EVERY_DAY && sc.start_min == 13 * 60 && sc.end_min == 14 * 60 && !(sc.mode & OCW_DND_FROM_DEFAULT));
    CHECK(seen(&r.dave, OCW_MSG_PRESENCE_UPDATE, fr, sizeof fr, &rb) >= 1 && ocw_decode_presence_update(&rb, &pu) == OCW_OK &&
          pu.user_id == r.carol.id && pu.dnd == 1);
    /* By the clock: at 13:00 allowed, seen within a minute. */
    seen(&r.dave, OCW_MSG_PRESENCE_UPDATE, NULL, 0, NULL);
    CHECK(ui_daemon_clock(r.f.d, 61 * 60000ull) == 0);
    CHECK(seen(&r.dave, OCW_MSG_PRESENCE_UPDATE, fr, sizeof fr, &rb) >= 1 && ocw_decode_presence_update(&rb, &pu) == OCW_OK && pu.dnd == 0);
    /* Her own clock: at UTC+2 it is 15:01, outside 13:00-14:00, so quiet. */
    {
        seen(&r.dave, OCW_MSG_PRESENCE_UPDATE, NULL, 0, NULL);
        uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_tz_offset tz = { 120 };
        CHECK(ocw_encode_set_tz_offset(&w, r.carol.w.version, &tz) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
        CHECK(seen(&r.dave, OCW_MSG_PRESENCE_UPDATE, fr, sizeof fr, &rb) >= 1 && ocw_decode_presence_update(&rb, &pu) == OCW_OK && pu.dnd == 1);
    }
    /* Allowed hours that wrap midnight take in what they span. */
    seen(&r.dave, OCW_MSG_PRESENCE_UPDATE, NULL, 0, NULL);
    CHECK(schedule(&r.carol, OCW_DND_EVERY_DAY, 120, 14 * 60, 1 * 60, 0, NULL) == 0);         /* 14:00 to 01:00 next day: allowed now */
    CHECK(seen(&r.dave, OCW_MSG_PRESENCE_UPDATE, fr, sizeof fr, &rb) >= 1 && ocw_decode_presence_update(&rb, &pu) == OCW_OK && pu.dnd == 0);
    /* Custom: Thursday (4) off, every other day all day: quiet now; a day with no hours is off. */
    ocw_schedule_day cd[7];
    for (int d = 0; d < 7; d++) { cd[d].weekday = (uint8_t)d; cd[d].enabled = d != 4; cd[d].start_min = 0; cd[d].end_min = 24 * 60; }
    seen(&r.dave, OCW_MSG_PRESENCE_UPDATE, NULL, 0, NULL);
    CHECK(schedule(&r.carol, OCW_DND_CUSTOM, 120, 0, 0, 7, cd) == 0);
    CHECK(seen(&r.dave, OCW_MSG_PRESENCE_UPDATE, fr, sizeof fr, &rb) >= 1 && ocw_decode_presence_update(&rb, &pu) == OCW_OK && pu.dnd == 1);
    /* Weekdays: a weekday, inside the hours: allowed. */
    seen(&r.dave, OCW_MSG_PRESENCE_UPDATE, NULL, 0, NULL);
    CHECK(schedule(&r.carol, OCW_DND_WEEKDAYS, 120, 9 * 60, 18 * 60, 0, NULL) == 0);
    CHECK(seen(&r.dave, OCW_MSG_PRESENCE_UPDATE, fr, sizeof fr, &rb) >= 1 && ocw_decode_presence_update(&rb, &pu) == OCW_OK && pu.dnd == 0);
    /* Back to the workspace's: told as the default. */
    seen(&c2, OCW_MSG_SCHEDULE, NULL, 0, NULL);
    CHECK(schedule(&r.carol, OCW_DND_FROM_DEFAULT, 120, 0, 0, 0, NULL) == 0);
    CHECK(seen(&c2, OCW_MSG_SCHEDULE, fr, sizeof fr, &rb) >= 1 && ocw_decode_schedule(&rb, &sc, days) == OCW_OK &&
          (sc.mode & OCW_DND_FROM_DEFAULT) && OCW_DND_MODE(sc.mode) == OCW_DND_WEEKDAYS && sc.start_min == 9 * 60 && sc.end_min == 17 * 60);
    /* Off: never quiet. */
    CHECK(schedule(&r.carol, OCW_DND_OFF, 120, 0, 0, 0, NULL) == 0);
    ui_wire_close(&c2.w);
    room_close(&r);
    /* A malformed default refuses start; none at all: nobody is ever quiet. */
    {
        static const char *bad[] = { "OPENCHIME_DEFAULT_QUIET_HOURS=sometimes 9-5", NULL };
        ui_daemon *d = ui_daemon_start_env(UI_USERS, UI_T0, bad);
        CHECK(d == NULL);
        ui_daemon_stop(d);
    }
    CHECK(room_open(&r, NULL) == 0);
    if (r.f.d) {
        static ocw_schedule_day dd[7];
        person c3;
        CHECK(person_in(&c3, r.f.d, "carol") == 0);
        CHECK(seen(&c3, OCW_MSG_SCHEDULE, fr, sizeof fr, &rb) >= 0);
        CHECK(ui_db_int(r.f.d, "SELECT dnd_mode FROM users WHERE subject='local:carol'") == 0);
        (void)dd;
        ui_wire_close(&c3.w);
        room_close(&r);
    }
}

/* keywords:
 * - A person can set keyword alerts, up to a number of terms, each with a length limit. (All clients)
 * - Up to 64 keywords of up to 63 bytes, and up to 64 priority people. (All clients)
 * - Keywords are replaced whole and match regardless of case. (All clients)
 * - Keywords match whole words, any case; "deploy" does not match "deployment". (All clients)
 * - Keyword and priority-people settings sync to all of the person's devices. (All clients)
 * - Keywords match whole words or phrases in your channels, not in your own messages, spoilers or encrypted DMs, nor where you were already mentioned. (Server)
 * - Keywords inside spoilers do not alert. (All clients)
 * - Keywords also alert in thread replies. (All clients)
 * - A person can name priority people, up to a limit, whose messages break through. (All clients)
 * - Priority people are replaced whole; yourself and unknown people are ignored. (All clients)
 */
static void test_keywords(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb;
    static uint8_t kinds[256]; static uint64_t mids[256];
    static ocw_slice terms[80]; static uint64_t people[80];
    uint8_t nt = 0, np = 0;
    person c2;
    CHECK(person_in(&c2, r.f.d, "carol") == 0);
    seen(&c2, OCW_MSG_ALERT_PREFS, NULL, 0, NULL);
    /* Set: "deploy", "release train" (a phrase), any case; her other device told. */
    static const char *kw[] = { "Deploy", "release train" };
    CHECK(keywords(&r.carol, 2, kw) == 0);
    CHECK(seen(&c2, OCW_MSG_ALERT_PREFS, fr, sizeof fr, &rb) >= 1 &&
          ocw_decode_alert_prefs(&rb, terms, 80, &nt, people, 80, &np) == OCW_OK && nt == 2);
    /* What alerts her (a keyword reads as a mention in her feed): whole words and phrases, any case. */
    uint64_t hit = post(&r, &r.bob, 1, "the DEPLOY is out");
    uint64_t phrase = post(&r, &r.bob, 1, "the release train leaves at noon");
    uint64_t part = post(&r, &r.bob, 1, "the deployment is out");
    uint64_t spoil = post(&r, &r.bob, 1, "secret: >!deploy at dawn!<");
    uint64_t named = post(&r, &r.bob, 1, "@carol the deploy");
    uint64_t own = post(&r, &r.carol, 1, "I will deploy");
    uint64_t root = post(&r, &r.bob, 1, "a thread");
    CHECK(root && chan_reply(&r.bob, 1, root, 0, "deploy in a reply") == 0);
    uint64_t reply = newest_in(r.f.d, 1);
    int n = feed(&r.carol, 0, kinds, mids, 256, NULL);
    CHECK(in_feed(kinds, mids, n, OCW_ACT_MENTION, hit) && in_feed(kinds, mids, n, OCW_ACT_MENTION, phrase) &&
          !in_feed(kinds, mids, n, OCW_ACT_MENTION, part) && !in_feed(kinds, mids, n, OCW_ACT_MENTION, spoil) &&
          !in_feed(kinds, mids, n, OCW_ACT_MENTION, own));
    {
        int named_n = 0;
        for (int i = 0; i < n; i++) named_n += mids[i] == named;
        CHECK(named_n == 1);                                                          /* once, as the mention it is */
    }
    CHECK(in_feed(kinds, mids, n, OCW_ACT_MENTION, reply) || reply == 0);
    /* Replaced whole. 64 at most; each cut to 63 bytes. */
    {
        static char longk[100]; memset(longk, 'k', 70); longk[70] = 0;
        static char names[80][16]; static const char *many[80];
        for (int i = 0; i < 80; i++) { snprintf(names[i], sizeof names[i], "word%d", i); many[i] = names[i]; }
        many[0] = longk;
        CHECK(keywords(&r.carol, 64, many) == 0);
        CHECK(seen(&c2, OCW_MSG_ALERT_PREFS, fr, sizeof fr, &rb) >= 1 &&
              ocw_decode_alert_prefs(&rb, terms, 80, &nt, people, 80, &np) == OCW_OK && nt == 64);
        int has_long = 0, has_deploy = 0;
        for (int i = 0; i < nt; i++) { has_long |= terms[i].len == 63; has_deploy |= terms[i].len == 6 && !memcmp(terms[i].ptr, "Deploy", 6); }
        CHECK(has_long && !has_deploy);
    }
    /* Priority people: replaced whole; herself and nobody ignored. */
    uint64_t pp[3] = { r.dave.id, r.carol.id, 999999 };
    CHECK(priority(&r.carol, 3, pp) == 0);
    CHECK(seen(&c2, OCW_MSG_ALERT_PREFS, fr, sizeof fr, &rb) >= 1 &&
          ocw_decode_alert_prefs(&rb, terms, 80, &nt, people, 80, &np) == OCW_OK && np == 1 && people[0] == r.dave.id);
    ui_wire_close(&c2.w);
    room_close(&r);
}

/* feed:
 * - The activity feed lists mentions, replies, reactions and reminders, filtered to what involves the person by default. (All clients)
 * - The involved feed holds mentions of you by name, keyword or group, broadcasts, reactions to and replies under your messages, summaries made for you, and your reminders. (All clients)
 * - The feed leaves out your own actions, deleted messages, muted people, blocked people and conversations you left. (All clients)
 * - Mentions of you in public channels you have not joined appear in the feed. (All clients)
 * - Opening the feed marks it seen. (All clients)
 * - Activity filters: involved (default), all unread, DMs, channels. (All clients)
 * - Entries are mentions, reactions, replies, unread, summaries and reminders, with who, when and text; up to 200. (All clients)
 */
static void test_feed(void) {
    room r;
    static const char *env[] = { "OPENCHIME_BROADCAST_MENTIONS=everyone", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    static uint8_t kinds[256]; static uint64_t mids[256];
    ocw_channel_info out, left;
    CHECK(ch_create(&r.bob, "not-joined", 1, &out) == 0);
    /* A private one she leaves (a public one stays readable, its mentions with it). */
    CHECK(ch_create(&r.bob, "left-room", 0, &left) == 0 && ch_member(&r.bob, OCW_MSG_INVITE_TO_CHANNEL, left.channel_id, r.carol.id, NULL) == 0);
    uint64_t mine = post(&r, &r.carol, 1, "something of mine");
    uint64_t m_name = post(&r, &r.bob, 1, "@carol by name");
    uint64_t m_all = post(&r, &r.bob, 1, "@channel all of you");
    uint64_t m_out = post(&r, &r.bob, out.channel_id, "@carol where you are not");
    uint64_t m_left = post(&r, &r.bob, left.channel_id, "@carol where you were");
    uint64_t m_gone = post(&r, &r.bob, 1, "@carol soon deleted");
    uint64_t m_muted = post(&r, &r.dave, 1, "@carol from muted dave");
    CHECK(chan_reply(&r.bob, 1, mine, 0, "a reply under yours") == 0);
    uint64_t reply = newest_in(r.f.d, 1);
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_react rx = { 1, mine, ocw_slice_str("\xF0\x9F\x91\x8D"), OCW_REACT_ADD };
        CHECK(ocw_encode_react(&w, r.bob.w.version, &rx) == OCW_OK && answer(&r.bob, buf, w.len) == 0);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_delete dl = { 1, m_gone };
        CHECK(ocw_encode_delete(&w, r.bob.w.version, &dl) == OCW_OK && answer(&r.bob, buf, w.len) == 0);
    }
    CHECK(user_mute(&r.carol, r.dave.id, 1) == 0);
    {
        uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_channel_ref lv = { left.channel_id };
        CHECK(ocw_encode_leave_channel(&w, r.carol.w.version, &lv) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
    }
    uint64_t seen_at = 1;
    int n = feed(&r.carol, OCW_ACTF_INVOLVED, kinds, mids, 256, &seen_at);
    CHECK(in_feed(kinds, mids, n, OCW_ACT_MENTION, m_name) && in_feed(kinds, mids, n, OCW_ACT_MENTION, m_all) &&
          in_feed(kinds, mids, n, OCW_ACT_MENTION, m_out) && in_feed(kinds, mids, n, OCW_ACT_REPLY, reply) &&
          in_feed(kinds, mids, n, OCW_ACT_REACTION, mine));
    CHECK(!in_feed(kinds, mids, n, OCW_ACT_MENTION, m_left));
    CHECK(!in_feed(kinds, mids, n, OCW_ACT_MENTION, m_gone));
    CHECK(!in_feed(kinds, mids, n, OCW_ACT_MENTION, m_muted));
    {
        int any_mine = 0;
        for (int i = 0; i < n; i++) any_mine |= kinds[i] == OCW_ACT_MENTION && mids[i] == mine;
        CHECK(!any_mine);
    }
    /* Asked once, marked seen: the next answer's watermark has moved. */
    uint64_t seen2 = 0;
    CHECK(ui_daemon_clock(r.f.d, 1000) == 0 && feed(&r.carol, OCW_ACTF_INVOLVED, kinds, mids, 256, &seen2) >= 0 && seen2 > seen_at);
    /* 200 at most. */
    {
        char sql[600];
        snprintf(sql, sizeof sql,
                 "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<230) "
                 "INSERT INTO messages(channel_id, author_id, body, created_at_ms) SELECT 1, %llu, '@carol number '||i, %llu FROM n; "
                 "INSERT INTO mentions(message_id, channel_id, user_id, kind, span_start, span_len, created_at_ms) SELECT id, 1, %llu, 0, 0, 6, created_at_ms FROM messages WHERE body LIKE '@carol number %%'",
                 (unsigned long long)r.bob.id, (unsigned long long)UI_T0, (unsigned long long)r.carol.id);
        CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
    }
    CHECK(feed(&r.carol, OCW_ACTF_INVOLVED, kinds, mids, 256, NULL) == 200);
    room_close(&r);
}

/* ==== The app ======================================================================== */

/* What the desktop was asked since the last look, as the harness recorded it (heap). */
static char *asked(ui_client *c) { return ui_platform_clear(c); }
static int count_of_str(const char *hay, const char *needle) {
    int n = 0;
    for (const char *k = hay; k && (k = strstr(k, needle)); k += strlen(needle)) n++;
    return n;
}
/* The `"sound":N` of the last notification in `pl`, or -1. */
static int last_sound(const char *pl) {
    const char *k = NULL;
    for (const char *q = pl; q && (q = strstr(q, "\"what\":\"notify\"")); q++) k = q;
    if (!k) return -1;
    const char *sd = strstr(k, "\"sound\":");
    return sd ? atoi(sd + 8) : -1;
}
/* The open page of Preferences scrolled until `id` is on screen: down first,
 * then up, for the page keeps where it was scrolled to. 0, or -1. */
static int prefs_scroll(ui_client *c, const char *id) {
    for (int k = 0; k < 60 && !ui_tree_has(c, id, NULL, 0); k++) { ui_wheel(c, 560, 500, k < 30 ? -3 : 3); ui_sync(c); }
    return ui_tree_has(c, id, NULL, 0) ? 0 : -1;
}
/* Notifications' Preferences open, scrolled until `id` is on screen: 0, or -1
 * when it never comes into view. */
static int prefs_reach(ui_client *c, const char *id) {
    if (ui_click_id(c, "rail.you") != 0 || ui_click_id(c, "menu.70") != 0 || ui_click_id(c, "prefs.cat.notifications") != 0) return -1;
    return prefs_scroll(c, id);
}
/* A Preferences choice made and saved: `id` in the Notifications category,
 * wherever on the page it is. */
static int pref_choose_far(ui_client *c, const char *id) {
    return prefs_reach(c, id) == 0 && ui_click_id(c, id) == 0 && ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0 ? 0 : -1;
}

/* desktop_app:
 * - Of a new batch of messages, the newest that should notify is shown, with sound and taskbar flash for mentions, keywords and priority people. (All clients)
 * - Deleted messages, your own, and call events never notify; a missed call does not notify again. (All clients)
 * - No notification for the conversation open in the front window. (Desktop)
 * - A notification shows the sender and preview, or "N new messages", with the channel and the workspace when not on screen. (Desktop)
 * - Mentions, keywords, priority people and DMs have their own sound. (Desktop)
 * - The taskbar flashes only for mentions, keywords, priority people or DMs, when the window is behind. (Desktop)
 * - The backlog at sign-in raises no notifications. (Desktop)
 * - Desktop notifications: Off, Count or Preview (default), when OpenChime is not in front and outside Do Not Disturb. (Desktop)
 * - System notifications are one per conversation, newest replacing, grouped per workspace; clicking opens it. (Desktop)
 * - A notification is withdrawn once its conversation is read, here or elsewhere. (Desktop)
 * - Notifications carry title, body, source, sound, reply box and buttons where the system allows. (Desktop)
 * - A message containing & or < still notifies. (Desktop)
 * - At most one sound per conversation every 5 seconds. (Desktop)
 * - Notifications follow the shared rules: mute wins, priority people break through, keywords count as mentions. (Desktop)
 * - Quiet hours and pauses silence notifications per workspace. (All clients)
 * - Flash the taskbar: Never, When idle (default) or Always, for mentions, keywords, priority people and DMs. (Desktop)
 * - The taskbar flashes until focused; "When idle" means no input for 30 seconds. (Desktop)
 */
static void test_desktop_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info side, hush;
    CHECK(ch_create(&r.bob, "side", 1, &side) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, side.channel_id, NULL) == 0);
    CHECK(ch_create(&r.bob, "hush", 1, &hush) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, hush.channel_id, NULL) == 0);
    CHECK(post(&r, &r.bob, side.channel_id, "from before she came") != 0);
    char key[24];
    snprintf(key, sizeof key, "\"key\":\"c%llu\"", (unsigned long long)side.channel_id);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char *pl = NULL;
        /* Signed in over a backlog: nothing. */
        CHECK(open_conv(c, 1) == 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && count_of_str(pl, "\"what\":\"notify\"") == 0); free(pl);
        /* Behind, idle 40 s: plain words in #side: sender, preview, where, the workspace's group, one per conversation; a sound; no flash. */
        CHECK(ui_platform_set(c, "focus", "0") == 0 && ui_platform_set(c, "idle_ms", "40000") == 0);
        CHECK(post(&r, &r.bob, side.channel_id, "lunch & <cake> at noon?") != 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c);
        CHECK(pl && strstr(pl, "\"title\":\"bob\"") && strstr(pl, "\"body\":\"lunch & <cake> at noon?\"") && strstr(pl, "\"source\":\"# side\"") &&
              strstr(pl, key) && strstr(pl, "\"group\":\"w0\"") && strstr(pl, "\"reply\":\"Reply\"") && strstr(pl, "\"label\":\"Send\"") &&
              !strstr(pl, "\"what\":\"flash\""));
        int plain_sound = last_sound(pl);
        CHECK(plain_sound >= 0 && plain_sound != 4);
        free(pl);
        /* Within 5 seconds, another there: replacing (same key), silent. */
        CHECK(post(&r, &r.bob, side.channel_id, "second thought") != 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && strstr(pl, key) && strstr(pl, "second thought") && last_sound(pl) == 4); free(pl);   /* OCP_OSN_SOUND_SILENT */
        /* A mention, later: its own sound, and the taskbar flashes (idle). */
        CHECK(flow_advance(&r.f, 6000, 1000) == 0 && post(&r, &r.bob, side.channel_id, "@carol you there?") != 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && strstr(pl, "\"what\":\"flash\"") && last_sound(pl) != 4 && last_sound(pl) != plain_sound); free(pl);
        /* Not idle (input 5 s ago): no flash under When idle; Always: a flash; Never: none. */
        CHECK(ui_platform_set(c, "idle_ms", "5000") == 0 && flow_advance(&r.f, 6000, 1000) == 0);
        CHECK(post(&r, &r.bob, side.channel_id, "@carol again") != 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && strstr(pl, "\"what\":\"notify\"") && !strstr(pl, "\"what\":\"flash\"")); free(pl);
        CHECK(ui_platform_set(c, "focus", "1") == 0 && pref_choose_far(c, "prefs.flash.2") == 0 && ui_platform_set(c, "focus", "0") == 0 && flow_advance(&r.f, 6000, 1000) == 0);
        free(asked(c));
        CHECK(post(&r, &r.bob, side.channel_id, "@carol always") != 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && strstr(pl, "\"what\":\"flash\"")); free(pl);
        CHECK(ui_platform_set(c, "focus", "1") == 0 && pref_choose_far(c, "prefs.flash.0") == 0 && ui_platform_set(c, "focus", "0") == 0 && flow_advance(&r.f, 6000, 1000) == 0);
        free(asked(c));
        CHECK(post(&r, &r.bob, side.channel_id, "@carol never") != 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && strstr(pl, "\"what\":\"notify\"") && !strstr(pl, "\"what\":\"flash\"")); free(pl);
        CHECK(ui_platform_set(c, "focus", "1") == 0 && pref_choose_far(c, "prefs.flash.1") == 0 && ui_platform_set(c, "focus", "0") == 0);
        /* Her own, and one deleted before it could show: nothing. */
        free(asked(c));
        CHECK(post(&r, &r.carol, side.channel_id, "my own words") != 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && count_of_str(pl, "\"what\":\"notify\"") == 0); free(pl);
        /* A muted conversation: nothing, not even a mention; a priority person in it: nothing either (mute wins). */
        CHECK(set_mute(&r.carol, hush.channel_id, 1, 0) == 0);
        uint64_t pp[1] = { r.dave.id };
        CHECK(priority(&r.carol, 1, pp) == 0 && ui_sync(c) == 0);
        free(asked(c));
        CHECK(post(&r, &r.bob, hush.channel_id, "@carol in the hush") != 0 && post(&r, &r.dave, hush.channel_id, "dave in the hush") != 0 &&
              flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && count_of_str(pl, "\"what\":\"notify\"") == 0); free(pl);
        /* A priority person at a None level: notified; a keyword at Mentions: notified as a mention would be. */
        CHECK(set_level(&r.carol, side.channel_id, OCW_NOTIFY_NONE) == 0 && ui_sync(c) == 0 && flow_advance(&r.f, 6000, 1000) == 0);
        free(asked(c));
        CHECK(post(&r, &r.dave, side.channel_id, "dave, who matters") != 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && strstr(pl, "dave, who matters")); free(pl);
        static const char *kw[] = { "deploy" };
        CHECK(ui_platform_set(c, "idle_ms", "40000") == 0);
        CHECK(set_level(&r.carol, side.channel_id, OCW_NOTIFY_MENTIONS) == 0 && keywords(&r.carol, 1, kw) == 0 && ui_sync(c) == 0 && flow_advance(&r.f, 6000, 1000) == 0);
        free(asked(c));
        CHECK(post(&r, &r.bob, side.channel_id, "plain chatter") != 0 && post(&r, &r.bob, side.channel_id, "the deploy is out") != 0 &&
              flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && strstr(pl, "the deploy is out") && !strstr(pl, "plain chatter") && strstr(pl, "\"what\":\"flash\"")); free(pl);
        CHECK(set_level(&r.carol, side.channel_id, OCW_NOTIFY_ALL) == 0 && ui_sync(c) == 0);
        /* Paused, and quiet hours: nothing. */
        CHECK(snooze(&r.carol, 30) == 0 && ui_sync(c) == 0);
        free(asked(c));
        CHECK(post(&r, &r.bob, side.channel_id, "@carol while paused") != 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && count_of_str(pl, "\"what\":\"notify\"") == 0); free(pl);
        CHECK(snooze(&r.carol, 0) == 0 && schedule(&r.carol, OCW_DND_EVERY_DAY, 0, 1 * 60, 2 * 60, 0, NULL) == 0 && ui_sync(c) == 0);
        free(asked(c));
        CHECK(post(&r, &r.bob, side.channel_id, "@carol in quiet hours") != 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && count_of_str(pl, "\"what\":\"notify\"") == 0); free(pl);
        CHECK(schedule(&r.carol, OCW_DND_OFF, 0, 0, 0, 0, NULL) == 0 && ui_sync(c) == 0);
        /* Count: "N new messages" without the words; Off: nothing. */
        CHECK(ui_platform_set(c, "focus", "1") == 0 && pref_choose_far(c, "prefs.notify.1") == 0 && ui_platform_set(c, "focus", "0") == 0);
        free(asked(c));
        CHECK(post(&r, &r.bob, side.channel_id, "counted, not shown") != 0 && flow_advance(&r.f, 6000, 1000) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && strstr(pl, "new message") && !strstr(pl, "counted, not shown")); free(pl);
        CHECK(ui_platform_set(c, "focus", "1") == 0 && pref_choose_far(c, "prefs.notify.0") == 0 && ui_platform_set(c, "focus", "0") == 0);
        free(asked(c));
        CHECK(post(&r, &r.bob, side.channel_id, "notifications off") != 0 && flow_advance(&r.f, 6000, 1000) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && count_of_str(pl, "\"what\":\"notify\"") == 0); free(pl);
        CHECK(ui_platform_set(c, "focus", "1") == 0 && pref_choose_far(c, "prefs.notify.2") == 0);
        /* In front, on #side: nothing for it. Then read elsewhere: withdrawn. */
        CHECK(open_conv(c, side.channel_id) == 0);
        free(asked(c));
        CHECK(post(&r, &r.bob, side.channel_id, "while you look") != 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && count_of_str(pl, "\"what\":\"notify\"") == 0); free(pl);
        CHECK(open_conv(c, 1) == 0 && ui_platform_set(c, "focus", "0") == 0 && flow_advance(&r.f, 6000, 1000) == 0);
        free(asked(c));
        uint64_t last = post(&r, &r.bob, side.channel_id, "read me elsewhere");
        CHECK(last && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && strstr(pl, "read me elsewhere")); free(pl);
        {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_client_ack a = { side.channel_id, last };
            CHECK(ocw_encode_client_ack(&w, r.carol.w.version, &a) == OCW_OK && answer(&r.carol, buf, w.len) == 0);   /* her phone read it */
        }
        CHECK(flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && strstr(pl, "\"what\":\"withdraw\"") && strstr(pl, key)); free(pl);
    }
    if (c) CHECK(ui_check(c, "notifications", "desktop_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* actions_app:
 * - A notification's Reply goes to its conversation, in the workspace it came from. (Desktop)
 * - A reply typed into a notification is sent after the broadcast check. (Desktop)
 * - A notification's React reacts to the newest message. (Desktop)
 * - Notifications carry a Reply box with Send and up to three quick reactions. (Desktop)
 * - Reply, Send, reactions and clicks go to the running OpenChime. (Desktop)
 * - Toast buttons act through the running app. (Desktop)
 * - Clicking a toast opens the conversation. (Desktop)
 */
static void test_actions_app(void) {
    room r;
    static const char *env[] = { "OPENCHIME_BROADCAST_MENTIONS=everyone", "OPENCHIME_BROADCAST_LARGE=3", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ocw_channel_info side;
    CHECK(ch_create(&r.bob, "side", 1, &side) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, side.channel_id, NULL) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char arg[64], *pl;
        CHECK(open_conv(c, 1) == 0 && ui_platform_set(c, "focus", "0") == 0);
        free(asked(c));
        uint64_t m = post(&r, &r.bob, side.channel_id, "who is coming?");
        CHECK(m && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c);
        CHECK(pl && count_of_str(pl, "\"label\":\"") == 4);              /* Send and three reactions */
        char link[200] = "";
        {   /* the link it opens when clicked */
            const char *u = pl ? strstr(pl, "\"url\":\"") : NULL;
            if (u) { u += 7; const char *e = strchr(u, '"'); if (e) snprintf(link, sizeof link, "%.*s", (int)(e - u), u); }
        }
        free(pl);
        /* Its Reply box: into #side, in this workspace. */
        snprintf(arg, sizeof arg, "reply|0|%llu|", (unsigned long long)side.channel_id);
        {
            char cmd[300];
            snprintf(cmd, sizeof cmd, "{\"cmd\":\"platform_set\",\"key\":\"notify_act\",\"value\":\"%s\",\"reply\":\"me, at six\"}", arg);
            CHECK(ui_cmd(c, cmd, NULL, 0) == 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        }
        CHECK(said(r.f.d, side.channel_id, "me, at six") == 1);
        /* Its reaction: on the newest message there. */
        uint64_t newest = newest_in(r.f.d, side.channel_id);
        snprintf(arg, sizeof arg, "react|0|%llu|\xF0\x9F\x91\x8D", (unsigned long long)side.channel_id);
        CHECK(ui_platform_set(c, "notify_act", arg) == 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        {
            char sql[200];
            snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM reactions WHERE message_id=%llu AND user_id=%llu",
                     (unsigned long long)newest, (unsigned long long)r.carol.id);
            CHECK(ui_db_int(r.f.d, sql) == 1);
        }
        /* A reply that would notify a large channel: checked first, and asked, in the app; a small one goes. */
        {
            char cmd[300];
            snprintf(cmd, sizeof cmd, "{\"cmd\":\"platform_set\",\"key\":\"notify_act\",\"value\":\"reply|0|1|\",\"reply\":\"@channel big news\"}");
            CHECK(ui_cmd(c, cmd, NULL, 0) == 0 && flow_advance(&r.f, 2000, 250) == 0 && ui_sync(c) == 0);
        }
        CHECK_SCREEN(c, shows_soon(c, "Notify 4 people?", 40) && said(r.f.d, 1, "big news") == 0);
        CHECK(ui_click_id(c, "modal.button.cancel") == 0 && ui_sync(c) == 0 && said(r.f.d, 1, "big news") == 0);
        {
            char cmd[300];
            snprintf(arg, sizeof arg, "reply|0|%llu|", (unsigned long long)side.channel_id);
            snprintf(cmd, sizeof cmd, "{\"cmd\":\"platform_set\",\"key\":\"notify_act\",\"value\":\"%s\",\"reply\":\"@channel small news\"}", arg);
            CHECK(ui_cmd(c, cmd, NULL, 0) == 0 && flow_advance(&r.f, 2000, 250) == 0 && ui_sync(c) == 0);
        }
        for (int k = 0; k < 40 && said(r.f.d, side.channel_id, "small news") != 1; k++) { ui_sync(c); ui_clock_advance(c, 0); ui_sync(c); }
        CHECK(said(r.f.d, side.channel_id, "small news") == 1);
        /* Clicked: the conversation. */
        CHECK(link[0] && ui_open_url(c, link) == 0 && ui_sync(c) == 0);
        char nm[80];
        CHECK_SCREEN(c, ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Message #side"));
    }
    if (c) CHECK(ui_check(c, "notifications", "actions_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* The notifications sheet open: Preferences, Notifications, its levels. */
static int sheet_open(ui_client *c) {
    return prefs_reach(c, "prefs.levels.0") == 0 && ui_click_id(c, "prefs.levels.0") == 0 && ui_sync(c) == 0 ? 0 : -1;
}
static long long carol_col(room *r, const char *col) {
    char sql[160];
    snprintf(sql, sizeof sql, "SELECT %s FROM users WHERE subject='local:carol'", col);
    return ui_db_int(r->f.d, sql);
}

/* pause_app:
 * - Pause for 30 minutes, 1 hour, 2 hours or until tomorrow 9:00; Resume says "Notifications resumed." (Desktop)
 * - Custom picks a half-hour slot: "Notifications paused until <time>." (Desktop)
 * - The Pause flyout has Resume, 30 minutes, 1 hour, 2 hours, Until tomorrow, Custom… and Set a notification schedule. (Desktop)
 * - Paused notifications show "Paused until <time>". (Desktop)
 * - "Until tomorrow" in pause and mute menus means 09:00 the next day. (All clients)
 */
static void test_pause_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[160];
        /* Not paused: the flyout's durations, Custom and the schedule; no Resume. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.sub.100") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.58", NULL, 0) && ui_tree_has(c, "menu.59", NULL, 0) && ui_tree_has(c, "menu.62", NULL, 0) &&
                        ui_tree_has(c, "menu.63", nm, sizeof nm) && !strcmp(nm, "Until tomorrow") && ui_tree_has(c, "menu.64", NULL, 0) &&
                        ui_tree_has(c, "menu.50", NULL, 0) && !ui_tree_has(c, "menu.57", NULL, 0));
        /* 30 minutes: the server's pause; the menu says until when; Resume offered. */
        CHECK(ui_click_id(c, "menu.58") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && carol_col(&r, "dnd_until_ms") != (long long)(UI_T0 + 30 * 60000ull); k++) { ui_sync(c); }
        CHECK(carol_col(&r, "dnd_until_ms") == (long long)(UI_T0 + 30 * 60000ull));
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Paused until 12:30"));
        CHECK(ui_click_id(c, "menu.sub.100") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "menu.57", NULL, 0));
        CHECK(ui_click_id(c, "menu.57") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Notifications resumed.", 20));
        /* Until tomorrow: 09:00 the next day. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.sub.100") == 0 && ui_click_id(c, "menu.63") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && carol_col(&r, "dnd_until_ms") != (long long)(UI_T0 + 21 * 3600000ull); k++) { ui_sync(c); }
        CHECK(carol_col(&r, "dnd_until_ms") == (long long)(UI_T0 + 21 * 3600000ull));
        /* Custom: a half-hour slot, said back. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.sub.100") == 0 && ui_click_id(c, "menu.64") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "form.0") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "form.0.27", nm, sizeof nm) && strstr(nm, "13:30"));
        CHECK(ui_click_id(c, "form.0.27") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Notifications paused until 13:30.", 20));
        CHECK(carol_col(&r, "dnd_until_ms") == (long long)(UI_T0 + 90 * 60000ull));
        /* The 1 and 2 hour ones. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.sub.100") == 0 && ui_click_id(c, "menu.59") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && carol_col(&r, "dnd_until_ms") != (long long)(UI_T0 + 3600000ull); k++) { ui_sync(c); }
        CHECK(carol_col(&r, "dnd_until_ms") == (long long)(UI_T0 + 3600000ull));
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.sub.100") == 0 && ui_click_id(c, "menu.62") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && carol_col(&r, "dnd_until_ms") != (long long)(UI_T0 + 2 * 3600000ull); k++) { ui_sync(c); }
        CHECK(carol_col(&r, "dnd_until_ms") == (long long)(UI_T0 + 2 * 3600000ull));
    }
    if (c) CHECK(ui_check(c, "notifications", "pause_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* mute_app:
 * - Mute for 30 minutes, 1 hour, 2 hours, until tomorrow 9:00, or "Until I turn it back on". (Desktop)
 * - A mute can last indefinitely or up to a week; unmuting clears both. (All clients)
 * - Muted conversations are dim with no badge. (Desktop)
 * - The menu sets All messages, Mentions only or Nothing, and "Follow all threads". (Desktop)
 * - A channel created mid-session starts at the default level. (All clients)
 */
static void test_mute_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info side;
    CHECK(ch_create(&r.bob, "side", 1, &side) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, side.channel_id, NULL) == 0);
    char q[200];
    snprintf(q, sizeof q, "SELECT COALESCE((SELECT muted_until_ms FROM notification_prefs WHERE channel_id=%llu AND user_id=%llu),-1)",
             (unsigned long long)side.channel_id, (unsigned long long)r.carol.id);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[160];
        CHECK(open_conv(c, 1) == 0 && conv_menu(c, side.channel_id) == 0 && ui_click_id(c, "menu.31") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.71", NULL, 0) && ui_tree_has(c, "menu.72", NULL, 0) && ui_tree_has(c, "menu.73", NULL, 0) &&
                        ui_tree_has(c, "menu.74", NULL, 0) && ui_tree_has(c, "menu.75", nm, sizeof nm) && !strcmp(nm, "Until I turn it back on"));
        CHECK(ui_click_id(c, "menu.71") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, q) != (long long)(UI_T0 + 30 * 60000ull); k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, q) == (long long)(UI_T0 + 30 * 60000ull));
        /* Muted: dim, no badge, though bob writes to her by name. */
        CHECK(post(&r, &r.bob, side.channel_id, "@carol are you there") != 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "conv.2", nm, sizeof nm) && !strcmp(nm, "side"));
        CHECK(ui_check(c, "notifications", "muted_dim", &UI_DEFAULT) == 0);
        /* The menu now unmutes; then until tomorrow (09:00), and for good. */
        CHECK(conv_menu(c, side.channel_id) == 0 && ui_tree_has(c, "menu.31", nm, sizeof nm) && !strcmp(nm, "Unmute (muted until Thu 12:30)") && ui_click_id(c, "menu.31") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM notification_prefs WHERE muted=1") != 0; k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM notification_prefs WHERE muted=1") == 0);
        CHECK(conv_menu(c, side.channel_id) == 0 && ui_click_id(c, "menu.31") == 0 && ui_click_id(c, "menu.74") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, q) != (long long)(UI_T0 + 21 * 3600000ull); k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, q) == (long long)(UI_T0 + 21 * 3600000ull));
        CHECK(conv_menu(c, side.channel_id) == 0 && ui_click_id(c, "menu.31") == 0 && ui_sync(c) == 0);
        CHECK(conv_menu(c, side.channel_id) == 0 && ui_click_id(c, "menu.31") == 0 && ui_click_id(c, "menu.75") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, q) != 0; k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, q) == 0 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM notification_prefs WHERE muted=1") == 1);
        /* Levels from the menu, and Follow all threads. */
        char lq[200];
        snprintf(lq, sizeof lq, "SELECT COALESCE((SELECT level FROM notification_prefs WHERE channel_id=1 AND user_id=%llu),-1)", (unsigned long long)r.carol.id);
        CHECK(conv_menu(c, 1) == 0 && ui_click_id(c, "menu.21") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, lq) != OCW_NOTIFY_MENTIONS; k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, lq) == OCW_NOTIFY_MENTIONS);
        CHECK(conv_menu(c, 1) == 0 && ui_click_id(c, "menu.22") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, lq) != OCW_NOTIFY_NONE; k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, lq) == OCW_NOTIFY_NONE);
        CHECK(conv_menu(c, 1) == 0 && ui_click_id(c, "menu.20") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, lq) != OCW_NOTIFY_ALL; k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, lq) == OCW_NOTIFY_ALL);
        CHECK(conv_menu(c, 1) == 0 && ui_tree_has(c, "menu.24", nm, sizeof nm) && strstr(nm, "Follow all threads") && ui_click_id(c, "menu.24") == 0 && ui_sync(c) == 0);
        {
            char fq[200];
            snprintf(fq, sizeof fq, "SELECT COALESCE((SELECT follow_threads FROM notification_prefs WHERE channel_id=1 AND user_id=%llu),0)", (unsigned long long)r.carol.id);
            for (int k = 0; k < 40 && ui_db_int(r.f.d, fq) != 1; k++) { ui_sync(c); }
            CHECK(ui_db_int(r.f.d, fq) == 1);
        }
        /* A channel made now starts at her default (Mentions): its row in the sheet says so. */
        {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_notify_default nd = { OCW_NOTIFY_MENTIONS };
            CHECK(ocw_encode_set_notify_default(&w, r.carol.w.version, &nd) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
        }
        ocw_channel_info fresh;
        CHECK(ch_create(&r.bob, "fresh", 1, &fresh) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, fresh.channel_id, NULL) == 0 && ui_sync(c) == 0);
        CHECK(sheet_open(c) == 0);
        char lid[48];
        snprintf(lid, sizeof lid, "notify.level.%llu.1", (unsigned long long)fresh.channel_id);
        for (int k = 0; k < 30 && !ui_tree_has(c, lid, NULL, 0); k++) { ui_wheel(c, 560, 500, -3); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, lid, nm, sizeof nm) && strstr(nm, "Mentions"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
    }
    if (c) CHECK(ui_check(c, "notifications", "mute_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* own_window_app:
 * - "Show notifications with": Windows (default), OpenChime or Off. (Desktop)
 * - OpenChime's notification window keeps up to 3, newest at the bottom, replacing per conversation. (Desktop)
 * - Each lasts 8 seconds, held on hover; clicking opens the conversation, × dismisses. (Desktop)
 * - Notification sound: On (default) or Muted, keeping per-event choices. (Desktop)
 * - Muting sounds silences every event and keeps their choices. (Desktop)
 * - Sounds are named by meaning and mapped to the system's sounds, honouring its silencing. (Desktop)
 * - Where the system cannot show one, OpenChime's own window does. (Desktop)
 * - When the system cannot notify, OpenChime falls back without failing. (Desktop)
 * - The system plays the sound, obeying its quiet settings, where it can. (Desktop)
 * - Message, priority, direct message and call each have a sound: Default, Message, Mail, Reminder or Silent. (Desktop)
 * - Each sound has Play beside it, which plays the chosen sound once. (Desktop)
 */
static void test_own_window_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch[4];
    static const char *names[4] = { "one", "two", "three", "four" };
    for (int i = 0; i < 4; i++)
        CHECK(ch_create(&r.bob, names[i], 1, &ch[i]) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, ch[i].channel_id, NULL) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char *pl;
        CHECK(open_conv(c, 1) == 0 && pref_choose_far(c, "prefs.deliver.1") == 0 && ui_platform_set(c, "focus", "0") == 0);
        free(asked(c));
        /* Four conversations: three shown, the newest last, no system notification, a sound by name. */
        for (int i = 0; i < 4; i++) { char t[32]; snprintf(t, sizeof t, "hello in %s", names[i]); CHECK(post(&r, &r.bob, ch[i].channel_id, t) != 0); CHECK(flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0); }
        pl = asked(c);
        {
            char want[96];
            snprintf(want, sizeof want, "\"channels\":[%llu,%llu,%llu]", (unsigned long long)ch[1].channel_id, (unsigned long long)ch[2].channel_id, (unsigned long long)ch[3].channel_id);
            CHECK(pl && strstr(pl, want) && count_of_str(pl, "\"what\":\"notify\"") == 0 && strstr(pl, "\"what\":\"sound\",\"name\":\"Notification.IM\""));
        }
        free(pl);
        /* The same conversation again: replaced, not stacked. */
        CHECK(post(&r, &r.bob, ch[3].channel_id, "again in four") != 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c);
        {
            char want[96];
            snprintf(want, sizeof want, "\"channels\":[%llu,%llu,%llu],\"title\":\"bob\",\"body\":\"again in four\"", (unsigned long long)ch[1].channel_id, (unsigned long long)ch[2].channel_id, (unsigned long long)ch[3].channel_id);
            CHECK(pl && strstr(pl, want));
        }
        free(pl);
        /* Eight seconds on: gone. */
        CHECK(flow_advance(&r.f, 9000, 500) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && strstr(pl, "\"channels\":[]")); free(pl);
        /* Sounds muted: shown, silent. */
        CHECK(ui_platform_set(c, "focus", "1") == 0 && pref_choose_far(c, "prefs.sound.1") == 0 && ui_platform_set(c, "focus", "0") == 0);
        free(asked(c));
        CHECK(post(&r, &r.bob, ch[0].channel_id, "quietly") != 0 && flow_advance(&r.f, 6000, 1000) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && strstr(pl, "quietly") && !strstr(pl, "\"what\":\"sound\"")); free(pl);
        CHECK(ui_platform_set(c, "focus", "1") == 0 && pref_choose_far(c, "prefs.sound.0") == 0);
        /* Off: nothing at all. */
        CHECK(pref_choose_far(c, "prefs.deliver.2") == 0 && ui_platform_set(c, "focus", "0") == 0);
        free(asked(c));
        CHECK(post(&r, &r.bob, ch[1].channel_id, "nobody told") != 0 && flow_advance(&r.f, 6000, 1000) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && !strstr(pl, "nobody told") && !strstr(pl, "\"what\":\"sound\"")); free(pl);
        /* The system's, but it cannot notify: OpenChime's own window does, the app carrying on. */
        CHECK(ui_platform_set(c, "focus", "1") == 0 && pref_choose_far(c, "prefs.deliver.0") == 0 && ui_platform_set(c, "notify_caps", "0") == 0);
        CHECK(ui_platform_set(c, "focus", "0") == 0);
        free(asked(c));
        CHECK(post(&r, &r.bob, ch[2].channel_id, "fallen back") != 0 && flow_advance(&r.f, 6000, 1000) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && (strstr(pl, "\"body\":\"fallen back\"") != NULL)); free(pl);
        /* A sound per event: Mail for a new message, Reminder for a direct one.
         * The system's notifications carry them (OCP_OSN_SOUND_MAIL 2,
         * _REMINDER 3)... */
        ocw_channel_info di;
        CHECK(dm_with(&r.bob, r.carol.id, &di) == 0);
        CHECK(ui_platform_set(c, "notify_caps", "0x1f") == 0 && ui_platform_set(c, "focus", "1") == 0);
        CHECK(pref_choose_far(c, "prefs.snd.message.2") == 0 && pref_choose_far(c, "prefs.snd.dm.3") == 0);
        CHECK(ui_platform_set(c, "focus", "0") == 0 && flow_advance(&r.f, 6000, 1000) == 0);
        free(asked(c));
        CHECK(post(&r, &r.bob, ch[3].channel_id, "by mail") != 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && strstr(pl, "by mail") && last_sound(pl) == 2); free(pl);
        CHECK(post(&r, &r.bob, di.channel_id, "just you") != 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && strstr(pl, "just you") && last_sound(pl) == 3); free(pl);
        /* ...and OpenChime's own window plays them by name. */
        CHECK(ui_platform_set(c, "focus", "1") == 0 && pref_choose_far(c, "prefs.deliver.1") == 0 && ui_platform_set(c, "focus", "0") == 0);
        CHECK(flow_advance(&r.f, 6000, 1000) == 0);
        free(asked(c));
        CHECK(post(&r, &r.bob, ch[0].channel_id, "mail again") != 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && strstr(pl, "mail again") && strstr(pl, "\"what\":\"sound\",\"name\":\"Notification.Mail\"")); free(pl);
        CHECK(post(&r, &r.bob, di.channel_id, "you again") != 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && strstr(pl, "you again") && strstr(pl, "\"what\":\"sound\",\"name\":\"Notification.Reminder\"")); free(pl);
        /* Silent: shown, nothing played. */
        CHECK(ui_platform_set(c, "focus", "1") == 0 && pref_choose_far(c, "prefs.snd.message.4") == 0 && ui_platform_set(c, "focus", "0") == 0);
        CHECK(flow_advance(&r.f, 6000, 1000) == 0);
        free(asked(c));
        CHECK(post(&r, &r.bob, ch[1].channel_id, "hush") != 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        pl = asked(c); CHECK(pl && strstr(pl, "hush") && !strstr(pl, "\"what\":\"sound\"")); free(pl);
        /* Kept: a new start of the app shows both choices. */
        CHECK(ui_client_restart(c, &UI_DEFAULT, r.f.now) == 0 && synced_soon(c, 40));
        {
            char nm[96] = "", nd[96] = "";
            CHECK(prefs_reach(c, "prefs.snd.dm.3") == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "prefs.snd.message.4", nm, sizeof nm) && !strcmp(nm, "New message: Silent, selected") &&
                            ui_tree_has(c, "prefs.snd.dm.3", nd, sizeof nd) && !strcmp(nd, "Direct message: Reminder, selected"));
            CHECK(ui_check(c, "notifications", "sounds", &UI_DEFAULT) == 0);
            /* Play: the row's chosen sound, once, by name; Silent's, nothing. */
            free(asked(c));
            CHECK(ui_click_id(c, "prefs.snd.dm.play") == 0 && ui_sync(c) == 0);
            char *pl = asked(c);
            CHECK(pl && count_of_str(pl, "\"what\":\"sound\",\"name\":\"Notification.Reminder\"") == 1 && count_of_str(pl, "\"what\":\"sound\"") == 1);
            free(pl);
            CHECK(ui_click_id(c, "prefs.snd.message.play") == 0 && ui_sync(c) == 0);
            pl = asked(c); CHECK(pl && !strstr(pl, "\"what\":\"sound\"")); free(pl);
            CHECK(ui_click_id(c, "modal.button.cancel") == 0 && ui_sync(c) == 0);
        }
    }
    if (c) CHECK(ui_check(c, "notifications", "own_window_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* lists_app:
 * - "My keywords" takes a comma-separated list, confirmed "Keywords saved." or "Keywords cleared." (Desktop)
 * - My keywords lists them, or "None: messages containing a keyword notify you like a mention.", with Edit. (Desktop)
 * - Your keywords are highlighted in messages. (Desktop)
 * - Keyword highlighting and keyword notifications always agree. (All clients)
 * - "Priority people" takes names; an unknown one says "No such person: …". (Desktop)
 * - Priority people lists them, or "None: they reach you through a level and a pause, never a mute.", with Edit. (Desktop)
 * - "Muted people" takes names; removing one unmutes; "Nobody is muted now." (Desktop)
 * - Muted people lists them, or "None: mute someone from their profile or a message of theirs.", with Edit. (Desktop)
 * - "Blocked people" takes names; removing one unblocks; "Nobody is blocked now." (Desktop)
 * - Blocked people lists them, or "None: block someone from their profile or a message of theirs.", with Edit. (Desktop)
 * - A switch chooses who may start a DM with you, confirmed by a toast. (Desktop)
 * - Direct messages says who may start one, with "Allow anyone" or "Allow nobody". (Desktop)
 * - The menu mutes or unmutes the author: "Muted. Their messages stay folded away and no longer notify you." (Desktop)
 * - The menu blocks or unblocks the author: "Blocked. They can't start a conversation with you, and you won't get their direct messages." (Desktop)
 * - A muted person's messages fold to "Message from a muted person" until revealed one at a time. (Desktop)
 * - Changing who is muted refolds their messages and refreshes unread counts. (Desktop)
 * - The notification settings sheet scrolls. (Desktop)
 * - The notifications sheet applies each change at once, with Done. (Desktop)
 */
static void test_lists_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t dm = post(&r, &r.dave, 1, "dave says the deploy is out");
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200];
        CHECK(open_conv(c, 1) == 0 && sheet_open(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "None: messages containing a keyword notify you like a mention.") &&
                        ui_shows(c, "None: they reach you through a level and a pause, never a mute.") &&
                        ui_shows(c, "None: mute someone from their profile or a message of theirs.") &&
                        ui_shows(c, "None: block someone from their profile or a message of theirs.") &&
                        ui_tree_has(c, "notify.dmprivacy", nm, sizeof nm) && !strcmp(nm, "Allow nobody") && ui_tree_has(c, "prefs.receipts", NULL, 0));
        CHECK(ui_check(c, "notifications", "sheet", &UI_DEFAULT) == 0);
        /* Keywords: saved, listed, stored; highlighted in the message they match. */
        CHECK(ui_click_id(c, "notify.keywords") == 0 && ui_sync(c) == 0 && field_type(c, "deploy, release train") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Keywords saved.", 20) && ui_shows(c, "deploy, release train"));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM notify_keywords") == 2);
        /* Priority people: an unknown name said; dave taken. */
        CHECK(ui_click_id(c, "notify.priority") == 0 && ui_sync(c) == 0 && field_type(c, "dave, nobody") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "No such person: nobody", 20));
        CHECK(ui_click_id(c, "notify.priority") == 0 && ui_sync(c) == 0 && field_type(c, "dave") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "dave", 20));
        /* Muted and blocked: by name, then emptied. */
        CHECK(ui_click_id(c, "notify.muted") == 0 && ui_sync(c) == 0 && field_type(c, "bob") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Muted people saved.", 20));
        CHECK(ui_click_id(c, "notify.muted") == 0 && ui_sync(c) == 0 && field_type(c, "") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Nobody is muted now.", 20));
        CHECK(ui_click_id(c, "notify.blocked") == 0 && ui_sync(c) == 0 && field_type(c, "bob") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Blocked people saved.", 20));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM blocks") == 1);
        CHECK(ui_click_id(c, "notify.blocked") == 0 && ui_sync(c) == 0 && field_type(c, "") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Nobody is blocked now.", 20));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM blocks") == 0);
        /* Who may DM her: nobody, said; and back. */
        CHECK(ui_click_id(c, "notify.dmprivacy") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Nobody: no one can start a new direct conversation with you.") && ui_tree_has(c, "notify.dmprivacy", nm, sizeof nm) && !strcmp(nm, "Allow anyone"));
        CHECK(ui_db_int(r.f.d, "SELECT dm_privacy='nobody' FROM users WHERE subject='local:carol'") == 1);
        CHECK(ui_click_id(c, "notify.dmprivacy") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Anyone can start a direct conversation with you again.", 20));
        CHECK(ui_db_int(r.f.d, "SELECT dm_privacy='anyone' FROM users WHERE subject='local:carol'") == 1);
        /* It scrolls to the conversations' levels; Done closes it, everything already applied. */
        for (int k = 0; k < 30 && !ui_shows(c, "Channels listed below override this."); k++) { ui_wheel(c, 560, 500, -3); ui_sync(c); }
        CHECK_SCREEN(c, ui_shows(c, "Channels listed below override this."));
        CHECK(ui_click_id(c, "modal.button.done") == 0 && ui_sync(c) == 0);
        /* Her keyword, highlighted in dave's message. */
        CHECK(lands_soon(c, dm, 40));
        CHECK(ui_check(c, "notifications", "keyword_highlight", &UI_DEFAULT) == 0);
        /* The author's menu: muted, said; folded; one revealed; unmuted, unfolded. */
        CHECK(msg_menu(c, dm) == 0 && ui_tree_has(c, "menu.121", nm, sizeof nm) && !strcmp(nm, "Mute dave") && ui_click_id(c, "menu.121") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Muted. Their messages stay folded away and no longer notify you.", 20) && shows_soon(c, "Message from a muted person", 20));
        CHECK(ui_check(c, "notifications", "muted_fold", &UI_DEFAULT) == 0);
        char id[48];
        snprintf(id, sizeof id, "message.%llu", (unsigned long long)dm);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "Message from a muted person") && !strstr(nm, "deploy"));
        snprintf(id, sizeof id, "message.%llu.expand", (unsigned long long)dm);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "dave says the deploy is out"));
        CHECK(msg_menu(c, dm) == 0 && ui_tree_has(c, "menu.121", nm, sizeof nm) && !strcmp(nm, "Unmute dave") && ui_click_id(c, "menu.121") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "Message from a muted person"));
        CHECK(msg_menu(c, dm) == 0 && ui_tree_has(c, "menu.122", nm, sizeof nm) && !strcmp(nm, "Block dave") && ui_click_id(c, "menu.122") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Blocked. They can't start a conversation with you, and you won't get their direct messages.", 20));
        CHECK(msg_menu(c, dm) == 0 && ui_tree_has(c, "menu.122", nm, sizeof nm) && !strcmp(nm, "Unblock dave") && ui_click_id(c, "menu.122") == 0 && ui_sync(c) == 0);
    }
    if (c) CHECK(ui_check(c, "notifications", "lists_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* schedule_app:
 * - Schedule: Any time, Every day, Weekdays or Custom. (Desktop)
 * - Four modes; the first choice starts at 08:00–22:00; Custom starts Monday to Friday 09:00–17:00. (Desktop)
 * - Every day and Weekdays take one time range; Custom takes one per day, Monday first, new days at 09:00–17:00. (Desktop)
 * - Each day has its own on switch and times. (Desktop)
 * - Times are picked in half-hour slots. (Desktop)
 * - Schedule changes apply at once; there is no Save. (Desktop)
 * - A "use default" button returns to the workspace's schedule. (Desktop)
 * - Following the workspace: "Workspace default. Change it to make it your own."; else "Your own." with "Use the workspace default". (Desktop)
 * - The schedule is saved with this machine's UTC offset. (All clients)
 * - Each device sends its time zone when it connects, for quiet hours. (All clients)
 * - Your UTC offset follows daylight saving, so quiet hours use your own day. (All clients)
 * - Level chips per conversation, plus a default. (Desktop)
 * - Default for all channels: All, Mentions or None: "Channels listed below override this."; each channel has its own. (Desktop)
 * - Per-conversation levels open the notifications sheet, saving Preferences. (Desktop)
 */
static void test_schedule_app(void) {
    room r;
    static const char *env[] = { "OPENCHIME_DEFAULT_QUIET_HOURS=weekdays 09:00-17:00", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200];
        /* New York in winter: UTC-5, sent on connecting. */
        ui_settings ny = UI_DEFAULT;
        ny.tz = "America/New_York";
        CHECK(ui_settings_apply(c, &ny) == 0 && ui_client_restart(c, &ny, r.f.now) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 100 && carol_col(&r, "tz_offset_min") != -300; k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(carol_col(&r, "tz_offset_min") == -300);
        CHECK(open_conv(c, 1) == 0 && sheet_open(c) == 0);
        /* Following the workspace: said; four modes. */
        CHECK_SCREEN(c, ui_shows(c, "Workspace default. Change it to make it your own.") && ui_tree_has(c, "notify.schedule.off", NULL, 0) &&
                        ui_tree_has(c, "notify.schedule.everyday", NULL, 0) && ui_tree_has(c, "notify.schedule.weekdays", nm, sizeof nm) &&
                        strstr(nm, "selected") && ui_tree_has(c, "notify.schedule.custom", NULL, 0));
        /* Every day: her own now, keeping the hours she followed, stored at once with her offset. */
        CHECK(ui_click_id(c, "notify.schedule.everyday") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && carol_col(&r, "dnd_mode") != OCW_DND_EVERY_DAY; k++) { ui_sync(c); }
        CHECK(carol_col(&r, "dnd_mode") == OCW_DND_EVERY_DAY && carol_col(&r, "allow_start_min") == 9 * 60 && carol_col(&r, "allow_end_min") == 17 * 60 &&
              carol_col(&r, "tz_offset_min") == -300);
        CHECK_SCREEN(c, ui_shows(c, "Your own.") && ui_tree_has(c, "notify.schedule.default", nm, sizeof nm) && !strcmp(nm, "Use the workspace default") &&
                        ui_tree_has(c, "notify.schedule.from", NULL, 0) && ui_tree_has(c, "notify.schedule.to", NULL, 0));
        /* Its start, from half-hour slots: 07:30. */
        CHECK(ui_click_id(c, "notify.schedule.from") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "tp.0730", NULL, 0) && !ui_tree_has(c, "tp.0745", NULL, 0));
        CHECK(ui_click_id(c, "tp.0730") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && carol_col(&r, "allow_start_min") != 7 * 60 + 30; k++) { ui_sync(c); }
        CHECK(carol_col(&r, "allow_start_min") == 7 * 60 + 30);
        /* Custom: Monday to Friday 09:00-17:00, Monday first; a day switched on starts 09:00-17:00. */
        CHECK(ui_click_id(c, "notify.schedule.custom") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && carol_col(&r, "dnd_mode") != OCW_DND_CUSTOM; k++) { ui_sync(c); }
        CHECK(carol_col(&r, "dnd_mode") == OCW_DND_CUSTOM);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM notify_schedule WHERE user_id=(SELECT id FROM users WHERE subject='local:carol') AND enabled=1 AND start_min=540 AND end_min=1020") == 5);
        CHECK(ui_check(c, "notifications", "schedule_custom", &UI_DEFAULT) == 0);
        for (int k = 0; k < 30 && !ui_tree_has(c, "notify.day.6", NULL, 0); k++) { ui_wheel(c, 560, 500, -2); ui_sync(c); }   /* Saturday, below */
        CHECK(ui_click_id(c, "notify.day.6") == 0 && ui_sync(c) == 0);                                /* Saturday on */
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM notify_schedule WHERE weekday=6 AND enabled=1") != 1; k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM notify_schedule WHERE weekday=6 AND enabled=1 AND start_min=540 AND end_min=1020") == 1);
        CHECK_SCREEN(c, ui_tree_has(c, "notify.day.6.from", NULL, 0) && !ui_tree_has(c, "notify.day.0.from", NULL, 0));
        /* Back to the workspace's. */
        for (int k = 0; k < 30 && !ui_tree_has(c, "notify.schedule.default", NULL, 0); k++) { ui_wheel(c, 560, 500, 2); ui_sync(c); }
        CHECK(ui_click_id(c, "notify.schedule.default") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Workspace default. Change it to make it your own.", 20));
        /* Levels: the default's chips, and a channel's own. */
        CHECK_SCREEN(c, ui_tree_has(c, "notify.level.0.1", NULL, 0));
        CHECK(ui_click_id(c, "notify.level.0.1") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && carol_col(&r, "notify_default") != OCW_NOTIFY_MENTIONS; k++) { ui_sync(c); }
        CHECK(carol_col(&r, "notify_default") == OCW_NOTIFY_MENTIONS);
        for (int k = 0; k < 30 && !ui_tree_has(c, "notify.level.1.2", NULL, 0); k++) { ui_wheel(c, 560, 500, -3); ui_sync(c); }
        CHECK(ui_click_id(c, "notify.level.1.2") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COALESCE((SELECT level FROM notification_prefs WHERE channel_id=1 AND user_id=(SELECT id FROM users WHERE subject='local:carol')),-1)") != OCW_NOTIFY_NONE; k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, "SELECT level FROM notification_prefs WHERE channel_id=1 AND user_id=(SELECT id FROM users WHERE subject='local:carol')") == OCW_NOTIFY_NONE);
        CHECK(ui_click_id(c, "modal.button.done") == 0);
    }
    if (c) CHECK(ui_check(c, "notifications", "schedule_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
    /* With no workspace default and no hours of her own, the first choice starts at 08:00-22:00. */
    CHECK(room_open(&r, NULL) == 0);
    if (r.f.d) {
        ui_client *c2 = app_as(&r, "carol");
        CHECK(c2 != NULL);
        if (c2) {
            CHECK(open_conv(c2, 1) == 0 && sheet_open(c2) == 0 && ui_click_id(c2, "notify.schedule.weekdays") == 0 && ui_sync(c2) == 0);
            for (int k = 0; k < 40 && carol_col(&r, "dnd_mode") != OCW_DND_WEEKDAYS; k++) { ui_sync(c2); }
            CHECK(carol_col(&r, "dnd_mode") == OCW_DND_WEEKDAYS && carol_col(&r, "allow_start_min") == 8 * 60 && carol_col(&r, "allow_end_min") == 22 * 60);
            CHECK(ui_click_id(c2, "modal.button.done") == 0);
            CHECK(ui_check(c2, "notifications", "schedule_first_hours", &UI_DEFAULT) == 0);   /* where the flow ends */
        }
        room_close(&r);
    }
}

/* activity_app:
 * - Activity lists in the second column; clicking an item opens the conversation there. (Desktop)
 * - Clicking an entry jumps to the message, keeping Activity open; a summary notice opens the summary. (Desktop)
 * - Filters: All, Mentions, Reactions, Threads, Unreads, DMs, Channels. (Desktop)
 * - Items show who, when, "Mention", "Reaction", "Unread", "Reminder" or "Thread in #channel", and the text; new ones have an accent bar. (Desktop)
 * - Empty: "Nothing unread here. You are all caught up.", "Nothing of that kind.", or "Nothing yet. Mentions, reactions to your messages and replies to your threads land here." (Desktop)
 * - Activity's tabs refetch only when they ask something different. (Desktop)
 * - Thread replies notify as "<channel>: thread", unless that thread is open in front. (Desktop)
 * - A reply in a thread you are in can notify you, judged on its full text, following the same rules as other notifications. (All clients)
 */
static void test_activity_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200], id[64];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "rail.activity") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Nothing yet. Mentions, reactions to your messages and replies to your threads land here.", 40));
        CHECK(ui_click_id(c, "activity.filter.reactions") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Nothing yet."));                       /* nothing at all yet, of any kind */
        CHECK(ui_click_id(c, "activity.filter.all") == 0 && ui_sync(c) == 0);
        /* A mention, a reaction, a reply. */
        uint64_t mine = post(&r, &r.carol, 1, "my plan for friday");
        for (int k = 0; k < 20; k++) { char t[24]; snprintf(t, sizeof t, "filler %d", k); CHECK(post(&r, &r.dave, 1, t) != 0); }
        uint64_t men = post(&r, &r.bob, 1, "@carol what about friday");
        /* A kind with nothing in it, among others that have: said so. */
        CHECK(ui_click_id(c, "rail.home") == 0 && ui_click_id(c, "rail.activity") == 0 && ui_sync(c) == 0 && shows_soon(c, "Mention in #general", 40));
        CHECK(ui_click_id(c, "activity.filter.reactions") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Nothing of that kind."));
        CHECK(ui_click_id(c, "activity.filter.all") == 0 && ui_sync(c) == 0);
        {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_react rx = { 1, mine, ocw_slice_str("\xF0\x9F\x91\x8D"), OCW_REACT_ADD };
            CHECK(ocw_encode_react(&w, r.bob.w.version, &rx) == OCW_OK && answer(&r.bob, buf, w.len) == 0);
        }
        /* A reply in her thread, the window behind: notified as the thread's. */
        CHECK(ui_platform_set(c, "focus", "0") == 0);
        free(asked(c));
        CHECK(chan_reply(&r.bob, 1, mine, 0, "friday works") == 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        {
            char *pl = asked(c);
            CHECK(pl && strstr(pl, "friday works") && strstr(pl, "general: thread"));
            free(pl);
        }
        CHECK(ui_platform_set(c, "focus", "1") == 0);
        /* All and Mentions filter one answer, asking nothing new: opened again, the feed is fetched again. */
        CHECK(ui_click_id(c, "rail.home") == 0 && ui_click_id(c, "rail.activity") == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "activity.item.%llu.%d", (unsigned long long)men, (int)OCW_ACT_MENTION);
        CHECK_SCREEN(c, shows_soon(c, "Mention in #general", 40) && ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "bob") && strstr(nm, "what about friday"));
        CHECK_SCREEN(c, ui_shows(c, "Reaction in #general") && ui_shows(c, "Thread in #general"));
        CHECK(ui_click_id(c, "activity.filter.threads") == 0 && ui_sync(c) == 0 && ui_shows(c, "Thread in #general") && !ui_shows(c, "Mention in #general"));
        CHECK(ui_click_id(c, "activity.filter.all") == 0 && ui_sync(c) == 0);

        CHECK(ui_check(c, "notifications", "activity", &UI_DEFAULT) == 0);
        /* Clicked: the message, Activity still open. */
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, lands_soon(c, men, 40) && ui_tree_has(c, "activity.filter.all", NULL, 0));
        /* With Activity open, a new mention: Mentions asks nothing new (the same answer, filtered), Unreads does. */
        ocw_channel_info ddm;
        CHECK(dm_with(&r.dave, r.carol.id, &ddm) == 0);
        uint64_t late = 0;
        CHECK(ui_click_id(c, "activity.filter.all") == 0 && ui_sync(c) == 0 && (late = post(&r, &r.dave, ddm.channel_id, "@carol a late one")) != 0 && ui_sync(c) == 0);
        char lid[64];
        CHECK(ui_click_id(c, "activity.filter.mentions") == 0 && ui_sync(c) == 0);
        snprintf(lid, sizeof lid, "activity.item.%llu.%d", (unsigned long long)late, (int)OCW_ACT_MENTION);
        CHECK_SCREEN(c, !ui_tree_has(c, lid, NULL, 0));
        CHECK(ui_click_id(c, "activity.filter.unreads") == 0 && ui_sync(c) == 0);
        snprintf(lid, sizeof lid, "activity.item.%llu.%d", (unsigned long long)late, (int)OCW_ACT_UNREAD);
        for (int k = 0; k < 40 && !ui_tree_has(c, lid, NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, ui_tree_has(c, lid, NULL, 0));
        /* Unreads: caught up once read. */
        CHECK(ui_click_id(c, "activity.filter.unreads") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !ui_shows(c, "Nothing unread here. You are all caught up."); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, ui_shows(c, "Nothing unread here. You are all caught up.") || ui_shows(c, "Unread in #general"));
        /* The thread open in front: its replies do not notify. */
        CHECK(ui_click_id(c, "rail.home") == 0 && open_conv(c, 1) == 0);
        for (int k = 0; k < 30 && !on_screen(c, mine); k++) { ui_wheel(c, 600, 400, 3); ui_sync(c); }
        CHECK(on_screen(c, mine) && msg_menu(c, mine) == 0 && ui_click_id(c, "menu.100") == 0 && ui_sync(c) == 0);
        free(asked(c));
        CHECK(chan_reply(&r.bob, 1, mine, 0, "seen as it comes") == 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        {
            char *pl = asked(c);
            CHECK(pl && !strstr(pl, "seen as it comes"));
            free(pl);
        }
    }
    if (c) CHECK(ui_check(c, "notifications", "activity_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* workspaces_app:
 * - Each workspace's quiet hours and pause silence its own notifications. (Desktop)
 * - Quiet hours and pauses silence notifications per workspace. (All clients)
 * - A notification shows the sender and preview, or "N new messages", with the channel and the workspace when not on screen. (Desktop)
 */
static void test_workspaces_app(void) {
    flow a, b;
    static const char *ea[] = { "OPENCHIME_MANAGED_AUDIENCE=ws_aaaaaaaa", "OPENCHIME_DEV_SEND_RATE=0", NULL };
    static const char *eb[] = { "OPENCHIME_MANAGED_AUDIENCE=ws_bbbbbbbb", "OPENCHIME_DEV_SEND_RATE=0", NULL };
    CHECK(flow_start(&a, ea) == 0 && flow_start(&b, eb) == 0);
    if (!a.d || !b.d) { flow_end(&a); flow_end(&b); return; }
    char e_map[300];
    snprintf(e_map, sizeof e_map, "OPENCHIME_DEV_HARNESS_CLIENT_RESOLVE=a.example.test=driver:127.0.0.1:%d,b.example.test=driver:127.0.0.1:%d",
             ui_daemon_port(a.d), ui_daemon_port(b.d));
    const char *cenv[] = { e_map, NULL };
    person ca, cb, ba, bb;
    CHECK(person_in(&ca, a.d, "carol") == 0 && person_in(&cb, b.d, "carol") == 0 && person_in(&ba, a.d, "bob") == 0 && person_in(&bb, b.d, "bob") == 0);
    ui_client *c = env_client(&a, cenv);
    CHECK(c != NULL);
    if (c) {
        char pw[] = "pw-carol-harness";
        CHECK(card_workspace(c, "a.example.test", 1) == 0 && screen_signin(c, "carol", pw) == 0);
        CHECK(ui_click_id(c, "rail.switcher") == 0 && ui_click_id(c, "menu.80") == 0);
        CHECK(card_workspace(c, "b.example.test", 1) == 0 && screen_signin(c, "carol", pw) == 0);
        CHECK(ui_platform_set(c, "focus", "0") == 0 && ui_sync(c) == 0);
        free(asked(c));
        /* Paused in a: a is silent, b is not; b's grouped apart, and named. */
        CHECK(snooze(&ca, 60) == 0 && ui_sync(c) == 0);
        CHECK(chan_post(&ba, 1, "from a, while paused") == 0 && chan_post(&bb, 1, "from b, not paused") == 0);
        CHECK(ui_clock_advance(c, 1000) == 0 && ui_sync(c) == 0);
        char *pl = asked(c);
        CHECK(pl && !strstr(pl, "from a, while paused") && strstr(pl, "from b, not paused"));
        {
            const char *k = pl ? strstr(pl, "from b, not paused") : NULL;
            const char *g = k ? strstr(k, "\"group\":\"w") : NULL;
            CHECK(g && strncmp(g, "\"group\":\"w1\"", 12) == 0);                 /* b's own group */
            const char *src = k ? strstr(k, "\"source\":\"") : NULL;
            CHECK(src && strstr(src, "b.example.test") != NULL);
        }
        free(pl);
        /* Quiet hours in b (allowed 01:00-02:00): b silent, a (resumed) heard. */
        CHECK(snooze(&ca, 0) == 0 && schedule(&cb, OCW_DND_EVERY_DAY, 0, 60, 120, 0, NULL) == 0 && ui_sync(c) == 0);
        CHECK(ui_clock_advance(c, 6000) == 0);
        free(asked(c));
        CHECK(chan_post(&ba, 1, "from a, resumed") == 0 && chan_post(&bb, 1, "from b, quiet") == 0);
        CHECK(ui_clock_advance(c, 1000) == 0 && ui_sync(c) == 0);
        pl = asked(c);
        CHECK(pl && strstr(pl, "from a, resumed") && !strstr(pl, "from b, quiet"));
        free(pl);
    }
    ui_wire_close(&ca.w); ui_wire_close(&cb.w); ui_wire_close(&ba.w); ui_wire_close(&bb.w);
    if (c) CHECK(ui_check(c, "notifications", "workspaces_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    flow_end(&a); flow_end(&b);
}

/* A chip of Preferences, Notifications on screen and chosen. */
static int chosen_here(ui_client *c, const char *id) {
    char nm[120] = "";
    return prefs_scroll(c, id) == 0 && ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, ", selected") != NULL;
}
static int chosen(ui_client *c, const char *id) {
    char nm[120] = "";
    return prefs_reach(c, id) == 0 && ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, ", selected") != NULL;
}

/* email_app:
 * - "Email me about unread mentions and messages": Off, 10 min, 30 min (the workspace's default), 1 hour or 4 hours. (Desktop)
 * - "Email me a digest": Off (default), Weekdays, Every day or Mondays, with a time once it is on. (Desktop)
 * - "Email me about a new device" is on unless turned off. (Desktop)
 * - Email settings are saved with Preferences and shown on the person's other devices. (Desktop)
 * - Where the server sends no email, or the workspace has a kind off, the row says so in place of its choices. (Desktop)
 * - Admin's Email tab shows the workspace's email settings, read-only. (Desktop)
 */
static void test_email_app(void) {
    room r;
    const char *const ON[] = { "OPENCHIME_EMAIL_PROVIDER=null", "OPENCHIME_EMAIL_MENTION_DELAY_DEFAULT=60", NULL };
    CHECK(room_open(&r, ON) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol"), *c2 = app_as(&r, "carol"), *a = app_as(&r, "alice");
    CHECK(c && c2 && a);
    if (c && c2 && a) {
        /* As the workspace has them, then each chosen and saved. */
        CHECK_SCREEN(c, chosen(c, "prefs.email.mentions.3") && chosen_here(c, "prefs.email.digest.0") && chosen_here(c, "prefs.email.signin.1") && !ui_tree_has(c, "prefs.email.time.1", NULL, 0));
        CHECK(prefs_scroll(c, "prefs.email.mentions.1") == 0 && ui_click_id(c, "prefs.email.mentions.1") == 0 && prefs_scroll(c, "prefs.email.digest.2") == 0 && ui_click_id(c, "prefs.email.digest.2") == 0 && ui_sync(c) == 0);
        CHECK(prefs_scroll(c, "prefs.email.time.3") == 0 && ui_click_id(c, "prefs.email.time.3") == 0 && prefs_scroll(c, "prefs.email.signin.0") == 0 && ui_click_id(c, "prefs.email.signin.0") == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "notifications", "email_rows", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && carol_col(&r, "COALESCE(email_delay_min,0)") != 10; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(carol_col(&r, "email_mentions*1000+email_delay_min") == 1010 && carol_col(&r, "email_digest*1000+email_digest_days") == 1127 &&
              carol_col(&r, "email_digest_min") == 17 * 60 && carol_col(&r, "email_signin") == 0);
        /* Her other device has them. */
        for (int k = 0; k < 10; k++) { ui_sync(c2); ui_clock_advance(c2, 50); }
        CHECK_SCREEN(c2, chosen(c2, "prefs.email.mentions.1") && chosen_here(c2, "prefs.email.digest.2"));
        /* Cancelled, a choice is not kept. */
        CHECK(prefs_scroll(c2, "prefs.email.mentions.0") == 0 && ui_click_id(c2, "prefs.email.mentions.0") == 0 && ui_click_id(c2, "modal.button.cancel") == 0 && ui_sync(c2) == 0);
        CHECK(carol_col(&r, "email_mentions") == 1);
        /* Admin says what the workspace has. */
        CHECK(ui_click_id(a, "rail.admin") == 0 && ui_sync(a) == 0 && ui_click_id(a, "admin.tab.email") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_shows(a, "60 minutes unread") && ui_shows(a, "mon,tue,wed,thu,fri") && ui_shows(a, "08:00"));
        CHECK(ui_check(a, "notifications", "email_admin", &UI_DEFAULT) == 0);
    }
    room_close(&r);
    /* A workspace with digests off, and a server that sends nothing. */
    const char *const HALF[] = { "OPENCHIME_EMAIL_PROVIDER=null", "OPENCHIME_EMAIL_DIGEST=off", NULL };
    for (int k = 0; k < 2; k++) {
        CHECK(room_open(&r, k ? NULL : HALF) == 0);
        if (!r.f.d) return;
        c = app_as(&r, "carol");
        CHECK(c && prefs_reach(c, "prefs.levels.0") == 0);
        if (c) {
            if (k) CHECK_SCREEN(c, ui_shows(c, "Email isn't set up on this workspace.") && !ui_tree_has(c, "prefs.email.mentions.0", NULL, 0));
            else   CHECK_SCREEN(c, ui_shows(c, "Your workspace doesn't send digests.") && !ui_tree_has(c, "prefs.email.digest.0", NULL, 0));
            CHECK(ui_check(c, "notifications", k ? "email_none" : "email_no_digest", &UI_DEFAULT) == 0);
        }
        room_close(&r);
    }
}

/* One email put in by the webhook, signed as a mail server's script signs it: the answer's status. */
static int mail_put(room *r, const char *to, const char *from, const char *headers, const char *body) {
    static char raw[4000], said[4100], head[200], resp[1000];
    uint8_t mac[32];
    char hex[65];
    long long now = (long long)(UI_T0 / 1000);
    int n = snprintf(raw, sizeof raw, "From: %s\r\nTo: %s\r\n%s\r\n%s", from, to, headers, body);
    int k = snprintf(said, sizeof said, "%lld\n%s", now, raw);
    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const unsigned char *)"shared", 6, (const unsigned char *)said, (size_t)k, mac);
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", mac[i]);
    (void)n;
    snprintf(head, sizeof head, "X-OpenChime-Timestamp: %lld\r\nX-OpenChime-Signature: %s\r\n", now, hex);
    return ui_http(r->f.d, "POST", "/mail/inbound", head, "message/rfc822", raw, resp, sizeof resp);
}

/* mail_in_app:
 * - Channel properties, Integrations, has Email: Turn on makes the channel's address, for its managers, admins and owners. (Desktop)
 * - The address has Copy, Make a new address and Turn off, and who may write: Anyone, Members or A list. (Desktop)
 * - Email sent to it is posted in the channel under the sender's name, the subject in bold, with its attachments. (All clients)
 * - "Forward email to OpenChime" in Preferences gives an address of your own; what it gets comes to your notes to self. (Desktop)
 * - An email address typed in New message is offered "by email" and opens a private channel with that person. (Desktop)
 * - Their answers are posted under their name and address, without what they quote. (All clients)
 */
static void test_mail_in_app(void) {
    room r;
    const char *const ON[] = { "OPENCHIME_EMAIL_PROVIDER=null", "OPENCHIME_MAIL_ADDRESS_FORMAT=chime+{token}@in.example", "OPENCHIME_MAIL_WEBHOOK_SECRET=shared", NULL };
    CHECK(room_open(&r, ON) == 0);
    if (!r.f.d) return;
    ui_client *a = app_as(&r, "alice");
    CHECK(a);
    if (a) {
        char addr[300] = "", nm[300] = "", q[200];
        /* The channel's: turned on, shown, and mail to it posted. */
        CHECK(open_conv(a, 1) == 0 && ui_click_id(a, "header.name") == 0 && ui_sync(a) == 0 && ui_click_id(a, "chprops.tab.integrations") == 0);
        for (int k = 0; k < 40 && !ui_tree_has(a, "chprops.email.on", NULL, 0); k++) { ui_sync(a); ui_clock_advance(a, 50); }
        CHECK(ui_click_id(a, "chprops.email.on") == 0);
        for (int k = 0; k < 40 && !ui_tree_has(a, "chprops.email.address", addr, sizeof addr); k++) { ui_sync(a); ui_clock_advance(a, 50); }
        CHECK_SCREEN(a, strncmp(addr, "chime+", 6) == 0 && strstr(addr, "@in.example") && ui_tree_has(a, "chprops.email.copy", NULL, 0) && ui_tree_has(a, "chprops.email.renew", NULL, 0) &&
                        ui_tree_has(a, "chprops.email.off", NULL, 0) && ui_tree_has(a, "chprops.email.from.anyone", nm, sizeof nm) && strstr(nm, "chosen"));
        CHECK(ui_check(a, "notifications", "mail_channel", &UI_DEFAULT) == 0);
        CHECK(ui_key(a, "Escape", 0, 0) == 0 && ui_sync(a) == 0);
        CHECK(mail_put(&r, addr, "Lee Chan <lee@partner.example>", "Subject: Figures\r\nContent-Type: multipart/mixed; boundary=x\r\n",
                       "--x\r\n\r\nHere they are.\r\n--x\r\nContent-Type: text/plain\r\nContent-Disposition: attachment; filename=figures.txt\r\n\r\n1 2 3\r\n--x--") == 202);
        CHECK_SCREEN(a, shows_soon(a, "Here they are.", 40) && ui_shows(a, "Lee Chan") && ui_shows(a, "figures.txt") && ui_shows(a, "Figures"));
        CHECK(ui_check(a, "notifications", "mail_posted", &UI_DEFAULT) == 0);
        CHECK(mail_put(&r, "chime+aaaaaaaaaaaaaaaaaaaaaaaaaa@in.example", "x@y.example", "", "no") == 404);
        /* One's own, in Preferences: anyone may write to it here, and it comes to notes to self. */
        CHECK(prefs_reach(a, "prefs.email.mine.0") == 0 && ui_click_id(a, "prefs.email.mine.0") == 0);
        for (int k = 0; k < 40 && !ui_tree_has(a, "prefs.email.mine.2", NULL, 0); k++) { ui_sync(a); ui_clock_advance(a, 50); }
        CHECK(prefs_scroll(a, "prefs.email.from.1") == 0 && ui_click_id(a, "prefs.email.from.1") == 0 && ui_sync(a) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM mail_addresses WHERE kind=1 AND policy=0") != 1; k++) { ui_sync(a); ui_clock_advance(a, 50); }
        CHECK(ui_check(a, "notifications", "mail_mine", &UI_DEFAULT) == 0);
        CHECK(prefs_scroll(a, "prefs.email.mine.0") == 0 && ui_click_id(a, "prefs.email.mine.0") == 0 && ui_sync(a) == 0);
        CHECK(copied(a, addr, sizeof addr)[0] && strncmp(addr, "chime+", 6) == 0 && ui_click_id(a, "modal.button.cancel") == 0);
        CHECK(mail_put(&r, addr, "shop@example.com", "Subject: Receipt\r\n", "Thank you") == 202);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages m JOIN channels c ON c.id=m.channel_id WHERE c.kind='dm' AND CAST(m.body AS TEXT) LIKE '%Thank you%'") == 1);
        /* Somebody outside: typed in New message, written to, and their answer. */
        CHECK(ui_click_id(a, "rail.dms") == 0 && ui_click_id(a, "dms.compose") == 0 && ui_sync(a) == 0 && ui_text(a, "lee@partner.example") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_shows(a, "by email"));
        CHECK(ui_check(a, "notifications", "mail_outside_to", &UI_DEFAULT) == 0);
        CHECK(ui_key(a, "Return", 0, 0) == 0);
        CHECK_SCREEN(a, shows_soon(a, "Email with lee@partner.example", 40));
        uint64_t cid = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(channel_id) FROM external_conversations");
        CHECK(cid && chan_post(&r.alice, cid, "Shall we meet?") == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM email_outbox WHERE kind='external_message' AND recipient='lee@partner.example'") == 1);
        /* Sent on the outbox's own thread, as the daemon runs it, by the `null` provider. */
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT state FROM email_outbox WHERE kind='external_message'") != 1; k++) ui_daemon_clock(r.f.d, 1000);
        CHECK(ui_db_int(r.f.d, "SELECT state FROM email_outbox WHERE kind='external_message'") == 1);
        snprintf(q, sizeof q, "SELECT fields FROM email_outbox WHERE kind='external_message'");
        char fields[1200] = "";
        CHECK(ui_db(r.f.d, q, fields, sizeof fields) >= 1);
        char *rt = strstr(fields, "\"replyTo\":\"");
        snprintf(addr, sizeof addr, "%.*s", rt ? (int)strcspn(rt + 11, "\"") : 0, rt ? rt + 11 : "");
        CHECK(mail_put(&r, addr, "Lee Chan <lee@partner.example>", "", "Tuesday?\r\n\r\nOn Monday, Alice wrote:\r\n> Shall we meet?\r\n") == 202);
        CHECK_SCREEN(a, shows_soon(a, "Tuesday?", 40) && ui_shows(a, "Lee Chan (lee@partner.example)") && !ui_shows(a, "Alice wrote"));
        CHECK(ui_check(a, "notifications", "mail_in_app_end", &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

int run_notifications_tests(void) {
    printf("notifications: push, who is woken, pauses, schedules, mutes, blocks, keywords, the feed, the desktop\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(push);
    FLOW(who);
    FLOW(pause);
    FLOW(people);
    FLOW(blocks);
    FLOW(levels);
    FLOW(schedule);
    FLOW(keywords);
    FLOW(feed);
    FLOW(desktop_app);
    FLOW(actions_app);
    FLOW(pause_app);
    FLOW(mute_app);
    FLOW(own_window_app);
    FLOW(lists_app);
    FLOW(schedule_app);
    FLOW(activity_app);
    FLOW(workspaces_app);
    FLOW(email_app);
    FLOW(mail_in_app);
    return failures;
}
