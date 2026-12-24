/* Presence, status, typing (docs/details/FEATURES.md): the harness daemon and
 * harness clients, one flow per feature, each asserting the behaviours its
 * comment lists on what the daemon sent, stored or logged, the client's tree or
 * the frame's pixels (docs/details/TESTING.md §2.2c). */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ocw/protocol.h"

/* ==== Steps on the wire ================================================================ */

static int answer(person *p, const uint8_t *buf, size_t len) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    if (ui_wire_send(&p->w, buf, len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    if (ui_wire_sync(&p->w, OCW_MSG_ERROR, fr, sizeof fr, &h, &r) <= 0) return 0;
    ocw_error e;
    return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1;
}

/* What `p` was told of `who`'s presence since it last looked: how many
 * updates, and the last one's status and do-not-disturb into `st`/`dnd`. */
static int presence_seen(person *p, uint64_t who, uint8_t *st, uint8_t *dnd) {
    static uint64_t token = 18ull << 48;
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
        if (h.msg_type == OCW_MSG_PRESENCE_UPDATE) {
            ocw_presence_update pu;
            if (ocw_decode_presence_update(&r, &pu) == OCW_OK && pu.user_id == who) { n++; if (st) *st = pu.status; if (dnd) *dnd = pu.dnd; }
        }
    }
}

/* Typing updates `p` was told since it last looked; the last into `out`. */
static int typing_seen(person *p, ocw_typing_update *out) {
    static uint64_t token = 19ull << 48;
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
        if (h.msg_type == OCW_MSG_TYPING_UPDATE) { ocw_typing_update tu; if (ocw_decode_typing_update(&r, &tu) == OCW_OK) { n++; if (out) *out = tu; } }
    }
}

static int set_presence(person *p, uint8_t st) {
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_presence sp = { st };
    return ocw_encode_set_presence(&w, p->w.version, &sp) == OCW_OK ? answer(p, buf, w.len) : -1;
}

static int typing(person *p, uint64_t ch, uint64_t root) {
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_typing t = { ch, root };
    if (ocw_encode_typing(&w, p->w.version, &t) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    return synced(p) == 0 ? 0 : -1;                 /* the daemon has it, and has relayed it */
}

static int set_status(person *p, const char *emoji, const char *text, uint64_t expires) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_status ss = { ocw_slice_str(emoji), ocw_slice_str(text), expires };
    return ocw_encode_set_status(&w, p->w.version, &ss) == OCW_OK ? answer(p, buf, w.len) : -1;
}

static int set_ooo(person *p, uint64_t start, uint64_t end, const char *msg) {
    uint8_t buf[1024]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_out_of_office so = { start, end, ocw_slice_str(msg) };
    return ocw_encode_set_out_of_office(&w, p->w.version, &so) == OCW_OK ? answer(p, buf, w.len) : -1;
}

/* `who` as `p`'s roster has them, into `out` (strings copied to the buffers). */
typedef struct { char st_emoji[32], st_text[128], ooo_msg[400]; uint64_t st_expires, ooo_start, ooo_end; } shown_user;
static int roster_entry(person *p, uint64_t who, shown_user *out) {
    static ocw_user_list_entry ue[64];
    synced(p);
    int n = people_of(p, ue, 64);
    for (int i = 0; i < n; i++)
        if (ue[i].user_id == who) {
            snprintf(out->st_emoji, sizeof out->st_emoji, "%.*s", (int)ue[i].status_emoji.len, (const char *)ue[i].status_emoji.ptr);
            snprintf(out->st_text, sizeof out->st_text, "%.*s", (int)ue[i].status_text.len, (const char *)ue[i].status_text.ptr);
            snprintf(out->ooo_msg, sizeof out->ooo_msg, "%.*s", (int)ue[i].ooo_message.len, (const char *)ue[i].ooo_message.ptr);
            out->ooo_start = ue[i].ooo_start; out->ooo_end = ue[i].ooo_end;
            return 1;
        }
    return 0;
}

/* presence:
 * - A person's first connection announces them online to everyone. (Server)
 * - A person is shown offline when their last connection closes. (Server)
 * - A person is online if any device is online, away if all connected devices are away, and offline if none are connected. (Server)
 * - A new connection receives who is online or away, and who has do-not-disturb on. (All clients)
 * - Presence changes reach everyone else in the workspace. (All clients)
 * - A connected person can set themselves online or away. (All clients)
 * - Setting online or away shows at once; offline means not connected. (All clients)
 * - Presence changes are broadcast at most 5 times per 10 seconds per connection, always ending on the latest state. (Server)
 * - A person's pause and schedule apply from their first moment signed in, so colleagues see do-not-disturb at once. (All clients)
 * - Others see a person as do-not-disturb during a pause or their quiet hours, judged in that person's own time zone and weekday. (Server)
 * - Others see only that a person is in do-not-disturb, never when it ends. (All clients)
 */
static void test_presence(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint8_t st = 9, dnd = 9;
    /* A second device of carol's: online, as she already is; then away while the first is online: still online. */
    presence_seen(&r.dave, r.carol.id, NULL, NULL);
    person c2;
    CHECK(person_in(&c2, r.f.d, "carol") == 0);
    CHECK(set_presence(&c2, OCW_PRESENCE_AWAY) == 0);
    CHECK(presence_seen(&r.dave, r.carol.id, &st, NULL) == 0 || st == OCW_PRESENCE_ONLINE);
    /* Both away: away, to everyone else at once. */
    CHECK(set_presence(&r.carol, OCW_PRESENCE_AWAY) == 0);
    CHECK(presence_seen(&r.dave, r.carol.id, &st, NULL) >= 1 && st == OCW_PRESENCE_AWAY);
    CHECK(presence_seen(&r.bob, r.carol.id, &st, NULL) >= 1 && st == OCW_PRESENCE_AWAY);
    /* One back online: online. */
    CHECK(set_presence(&c2, OCW_PRESENCE_ONLINE) == 0);
    CHECK(presence_seen(&r.dave, r.carol.id, &st, NULL) >= 1 && st == OCW_PRESENCE_ONLINE);
    /* Both gone: offline. */
    ui_wire_close(&c2.w);
    ui_wire_close(&r.carol.w);
    for (int k = 0; k < 40 && !(presence_seen(&r.dave, r.carol.id, &st, NULL) >= 1 && st == OCW_PRESENCE_OFFLINE); k++) synced(&r.dave);
    CHECK(st == OCW_PRESENCE_OFFLINE);
    /* Back: her first connection announces her online. */
    CHECK(person_in(&r.carol, r.f.d, "carol") == 0);
    CHECK(presence_seen(&r.dave, r.carol.id, &st, NULL) >= 1 && st == OCW_PRESENCE_ONLINE);
    /* A new connection is told who is online or away, and who is in do-not-disturb (dave paused), never until when. */
    CHECK(set_presence(&r.bob, OCW_PRESENCE_AWAY) == 0);
    {
        uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_snooze sz = { 60 };
        CHECK(ocw_encode_set_snooze(&w, r.dave.w.version, &sz) == OCW_OK && answer(&r.dave, buf, w.len) == 0);
    }
    person a2;
    CHECK(person_in(&a2, r.f.d, "alice") == 0);
    CHECK(presence_seen(&a2, r.bob.id, &st, NULL) >= 1 && st == OCW_PRESENCE_AWAY);
    CHECK(presence_seen(&a2, r.dave.id, &st, &dnd) >= 0);
    {
        person a3;
        CHECK(person_in(&a3, r.f.d, "alice") == 0);
        uint8_t dd = 9;
        CHECK(presence_seen(&a3, r.dave.id, NULL, &dd) >= 1 && dd == 1);
        ui_wire_close(&a3.w);
    }
    /* Paused before signing in: colleagues see do-not-disturb from her first moment. */
    ui_wire_close(&r.dave.w);
    for (int k = 0; k < 40 && !(presence_seen(&a2, r.dave.id, &st, NULL) >= 1 && st == OCW_PRESENCE_OFFLINE); k++) synced(&a2);
    CHECK(person_in(&r.dave, r.f.d, "dave") == 0);
    dnd = 9;
    CHECK(presence_seen(&a2, r.dave.id, &st, &dnd) >= 1 && st == OCW_PRESENCE_ONLINE && dnd == 1);
    /* Quiet hours in her own zone: at UTC+13 it is already Friday 01:00; weekdays allowed 09:00-17:00: quiet. */
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_tz_offset tz = { 13 * 60 };
        CHECK(ocw_encode_set_tz_offset(&w, r.carol.w.version, &tz) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
        ocw_schedule s = { OCW_DND_WEEKDAYS, 13 * 60, 9 * 60, 17 * 60, 0, NULL };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_set_schedule(&w, r.carol.w.version, &s) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
    }
    CHECK(presence_seen(&a2, r.carol.id, NULL, &dnd) >= 1 && dnd == 1);
    /* Seven changes in a burst: five at most, the last the state now. */
    presence_seen(&a2, r.bob.id, NULL, NULL);
    for (int i = 0; i < 7; i++) CHECK(set_presence(&r.bob, i % 2 ? OCW_PRESENCE_AWAY : OCW_PRESENCE_ONLINE) == 0);
    int burst = presence_seen(&a2, r.bob.id, &st, NULL);
    CHECK(burst >= 1 && burst <= 5);
    CHECK(ui_daemon_clock(r.f.d, 11000) == 0);
    presence_seen(&a2, r.bob.id, &st, NULL);
    CHECK(st == OCW_PRESENCE_ONLINE);                                    /* the seventh, i = 6 */
    ui_wire_close(&a2.w);
    room_close(&r);
}

/* typing:
 * - Typing signals are limited to 3 per 2 seconds; extra ones are dropped. (Server)
 * - The typer does not see their own indicator, and nobody without access to the channel causes one. (Server)
 * - Typing reaches only members who can read the conversation, never visitors, and is never stored. (Server)
 * - Others in a conversation see who is typing, and in which thread. (All clients)
 */
static void test_typing(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_typing_update tu;
    ocw_channel_info side, priv;
    CHECK(ch_create(&r.bob, "side", 1, &side) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, side.channel_id, NULL) == 0);
    CHECK(ch_create(&r.alice, "inner", 0, &priv) == 0);
    typing_seen(&r.carol, NULL); typing_seen(&r.bob, NULL); typing_seen(&r.dave, NULL);
    /* bob types in #side: carol sees who and where; bob not; dave, who has not joined, not. */
    CHECK(typing(&r.bob, side.channel_id, 0) == 0);
    CHECK(typing_seen(&r.carol, &tu) == 1 && tu.user_id == r.bob.id && tu.channel_id == side.channel_id && tu.thread_root == 0);
    CHECK(typing_seen(&r.bob, NULL) == 0 && typing_seen(&r.dave, NULL) == 0);
    /* In a thread: its root said. */
    CHECK(ui_daemon_clock(r.f.d, 2100) == 0 && typing(&r.bob, side.channel_id, 77) == 0);
    CHECK(typing_seen(&r.carol, &tu) == 1 && tu.thread_root == 77);
    /* Five at once: three reach her. */
    CHECK(ui_daemon_clock(r.f.d, 2100) == 0);
    for (int i = 0; i < 5; i++) CHECK(typing(&r.bob, side.channel_id, 0) == 0);
    CHECK(typing_seen(&r.carol, NULL) == 3);
    /* carol cannot read #inner: her signal there reaches nobody. */
    typing_seen(&r.alice, NULL);
    CHECK(ui_daemon_clock(r.f.d, 2100) == 0 && typing(&r.carol, priv.channel_id, 0) == 0);
    CHECK(typing_seen(&r.alice, NULL) == 0);
    /* Never stored: someone connecting afterwards is told nothing of it. */
    person c2;
    CHECK(person_in(&c2, r.f.d, "carol") == 0 && typing_seen(&c2, NULL) == 0);
    ui_wire_close(&c2.w);
    room_close(&r);
}

/* status:
 * - A person can set a status with an emoji, text and an end time. (All clients)
 * - An expired status shows as no status. (All clients)
 * - Clearing a status's text clears it; status changes are audited. (All clients)
 * - An expired status arrives empty. (All clients)
 * - A person can set out of office with a start, an end and a message. (All clients)
 * - Out of office needs an end after its start; a past end clears it; everyone sees it. (All clients)
 * - Out-of-office messages are up to 280 bytes; a bad span is refused. (All clients)
 */
static void test_status(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    shown_user u;
    /* Set, with an end: everyone sees it; audited. */
    CHECK(set_status(&r.carol, "\xF0\x9F\x8C\xB4", "On a beach", UI_T0 + 3600000ull) == 0);
    CHECK(roster_entry(&r.dave, r.carol.id, &u) && !strcmp(u.st_text, "On a beach") && !strcmp(u.st_emoji, "\xF0\x9F\x8C\xB4"));
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action='user.status'") == 1);
    /* Past its end: arrives empty. */
    CHECK(ui_daemon_clock(r.f.d, 3600000ull + 1000) == 0);
    CHECK(roster_entry(&r.dave, r.carol.id, &u) && u.st_text[0] == 0 && u.st_emoji[0] == 0);
    /* Set again, then cleared by an empty text. */
    CHECK(set_status(&r.carol, "\xF0\x9F\x8D\xB5", "Tea", 0) == 0 && roster_entry(&r.dave, r.carol.id, &u) && !strcmp(u.st_text, "Tea"));
    CHECK(set_status(&r.carol, "\xF0\x9F\x8D\xB5", "", 0) == 0 && roster_entry(&r.dave, r.carol.id, &u) && u.st_text[0] == 0 && u.st_emoji[0] == 0);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action='user.status'") == 3);
    /* Out of office: a span and a message, seen by everyone. */
    uint64_t now = UI_T0 + 3600000ull + 1000;
    CHECK(set_ooo(&r.carol, now, now + 3 * 86400000ull, "Back on Monday.") == 0);
    CHECK(roster_entry(&r.bob, r.carol.id, &u) && u.ooo_start == now && u.ooo_end == now + 3 * 86400000ull && !strcmp(u.ooo_msg, "Back on Monday."));
    /* An end not after its start: refused. 281 bytes: refused; 280 taken. */
    CHECK(set_ooo(&r.carol, now + 1000, now + 1000, "never") != 0);
    {
        char m[300];
        memset(m, 'o', 281); m[281] = 0;
        CHECK(set_ooo(&r.carol, now, now + 86400000ull, m) != 0);
        m[280] = 0;
        CHECK(set_ooo(&r.carol, now, now + 86400000ull, m) == 0 && roster_entry(&r.bob, r.carol.id, &u) && strlen(u.ooo_msg) == 280);
    }
    /* A past end clears it. */
    CHECK(set_ooo(&r.carol, now - 2000, now - 1000, "") == 0);
    CHECK(roster_entry(&r.bob, r.carol.id, &u) && u.ooo_end == 0 && u.ooo_msg[0] == 0);
    room_close(&r);
}

/* ==== The app ======================================================================== */

/* presence_app:
 * - Set yourself online or away. (Desktop)
 * - Presence differs by shape as well as colour: online filled, away half, do not disturb crescent, offline hollow. (Desktop)
 * - While disconnected, everyone shows offline; once signed in, you show online. (All clients)
 * - The app sets you away after 5, 10 or 30 minutes without input (10 by default, or off), and back on your next input; never over an away you set. (Desktop)
 */
static void test_presence_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    /* bob away, dave paused, alice gone: four states in carol's members list. */
    CHECK(set_presence(&r.bob, OCW_PRESENCE_AWAY) == 0);
    {
        uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_snooze sz = { 60 };
        CHECK(ocw_encode_set_snooze(&w, r.dave.w.version, &sz) == OCW_OK && answer(&r.dave, buf, w.len) == 0);
    }
    ui_wire_close(&r.alice.w);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "presence", "shapes", &UI_DEFAULT) == 0);           /* filled, half, crescent, hollow */
        /* Away by her own hand, from the You menu: the server's, at once; and back. Her wire
         * connection closed first, or that device keeps her online. */
        ui_wire_close(&r.carol.w);
        uint8_t st = 9;
        presence_seen(&r.dave, r.carol.id, NULL, NULL);
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.11") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !(presence_seen(&r.dave, r.carol.id, &st, NULL) >= 1 && st == OCW_PRESENCE_AWAY); k++) { ui_sync(c); }
        CHECK(st == OCW_PRESENCE_AWAY);
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.10") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !(presence_seen(&r.dave, r.carol.id, &st, NULL) >= 1 && st == OCW_PRESENCE_ONLINE); k++) { ui_sync(c); }
        CHECK(st == OCW_PRESENCE_ONLINE);
        /* Idle: 5 minutes chosen; six without input, away; input, back. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.notifications") == 0 &&
              ui_click_id(c, "prefs.awayidle.1") == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "presence", "away_idle_pref", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        CHECK(ui_platform_set(c, "idle_ms", "360000") == 0);
        for (int k = 0; k < 40 && !(presence_seen(&r.dave, r.carol.id, &st, NULL) >= 1 && st == OCW_PRESENCE_AWAY); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(st == OCW_PRESENCE_AWAY);
        CHECK(ui_platform_set(c, "idle_ms", "0") == 0);
        for (int k = 0; k < 40 && !(presence_seen(&r.dave, r.carol.id, &st, NULL) >= 1 && st == OCW_PRESENCE_ONLINE); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(st == OCW_PRESENCE_ONLINE);
        /* Away by her own hand stays, however long idle. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.11") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !(presence_seen(&r.dave, r.carol.id, &st, NULL) >= 1 && st == OCW_PRESENCE_AWAY); k++) { ui_sync(c); }
        CHECK(ui_platform_set(c, "idle_ms", "360000") == 0);
        for (int k = 0; k < 5; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(ui_platform_set(c, "idle_ms", "0") == 0);
        for (int k = 0; k < 5; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(presence_seen(&r.dave, r.carol.id, &st, NULL) == 0);       /* nothing new: still away */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.10") == 0 && ui_sync(c) == 0);
        /* The server gone: everyone offline in her list. */
        ui_daemon_end(r.f.d);
        for (int k = 0; k < 40 && !ui_shows(c, "Connection lost"); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(ui_check(c, "presence", "all_offline", &UI_DEFAULT) == 0);
        CHECK(ui_daemon_restart(r.f.d, NULL) == 0 && room_back(&r) == 0);
    }
    room_close(&r);
}

/* typing_app:
 * - Typing is sent at most every 2 seconds, into the open thread when replying; never from New message. (Desktop)
 * - The header reads "<name> is typing…", "<a> and <b> are typing…", or "several people are typing…". (Desktop)
 * - Typing shows per conversation or thread, lasting 6 seconds without a refresh. (All clients)
 */
static void test_typing_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t root = 0;
    CHECK(chan_post(&r.bob, 1, "a thread to reply in") == 0);
    root = newest_in(r.f.d, 1);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        ocw_typing_update tu;
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, root, 40));
        /* Typing in #general: bob told, once in two seconds of keys. */
        typing_seen(&r.bob, NULL);
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "hel") == 0 && ui_text(c, "lo") == 0 && ui_sync(c) == 0);
        CHECK(typing_seen(&r.bob, &tu) == 1 && tu.user_id == r.carol.id && tu.channel_id == 1 && tu.thread_root == 0);
        CHECK(ui_clock_advance(c, 2100) == 0 && ui_text(c, " there") == 0 && ui_sync(c) == 0);
        CHECK(typing_seen(&r.bob, NULL) == 1);
        /* In the thread's box: into the thread. */
        CHECK(msg_menu(c, root) == 0 && ui_click_id(c, "menu.100") == 0 && ui_sync(c) == 0);
        CHECK(ui_clock_advance(c, 2100) == 0 && ui_text(c, "in the thread") == 0 && ui_sync(c) == 0);
        CHECK(typing_seen(&r.bob, &tu) == 1 && tu.thread_root == root);
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
        /* New message: nothing sent. */
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0 && ui_click_id(c, "newmsg.message") == 0);
        CHECK(ui_clock_advance(c, 2100) == 0 && ui_text(c, "a new one") == 0 && ui_sync(c) == 0);
        CHECK(typing_seen(&r.bob, NULL) == 0);
        /* Others typing, in her header: one, two, several; gone 6 seconds after the last. */
        CHECK(open_conv(c, 1) == 0 && typing(&r.bob, 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "bob is typing\xE2\x80\xA6", 20));
        CHECK(typing(&r.dave, 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "bob and dave are typing\xE2\x80\xA6", 20) || shows_soon(c, "dave and bob are typing\xE2\x80\xA6", 20));
        CHECK(typing(&r.alice, 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "several people are typing\xE2\x80\xA6", 20));
        CHECK(ui_check(c, "presence", "typing", &UI_DEFAULT) == 0);
        CHECK(ui_clock_advance(c, 5000) == 0 && ui_sync(c) == 0 && ui_shows(c, "typing\xE2\x80\xA6"));
        CHECK(ui_clock_advance(c, 2100) == 0 && ui_sync(c) == 0);         /* kept in whole seconds: gone once more than 6 have passed */
        CHECK_SCREEN(c, !ui_shows(c, "typing\xE2\x80\xA6"));
        /* In a thread only: not in the channel's header. */
        CHECK(typing(&r.bob, 1, root) == 0 && ui_sync(c) == 0 && ui_clock_advance(c, 200) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "bob is typing"));
    }
    if (c) CHECK(ui_check_end(c, "presence", "typing_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* focus_app:
 * - Focus pauses notifications for 30 minutes, 1 or 2 hours, or until ended, shows 🎧 "Focusing", and puts your status back after. (Desktop)
 */
static void carol_status(ui_daemon *d, char *out, size_t cap) {
    out[0] = '\0';
    ui_db(d, "SELECT COALESCE(status_text,'') FROM users WHERE subject='local:carol'", out, cap);
    out[strcspn(out, "\r\n")] = '\0';
}

static long long carol_paused(ui_daemon *d) {
    return ui_db_int(d, "SELECT COALESCE(dnd_until_ms,0) FROM users WHERE subject='local:carol'");
}

static int focus_30(ui_client *c) {
    return ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.2653") == 0 && ui_sync(c) == 0 &&
           ui_click_id(c, "form.0.0") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0 ? 0 : -1;
}

static void test_focus_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(set_status(&r.carol, "\xF0\x9F\x8D\x94", "Lunch", 0) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char st[96];
        CHECK(open_conv(c, 1) == 0);
        /* Thirty minutes: paused, "Focusing", said in the top bar. */
        CHECK(focus_30(c) == 0);
        for (int k = 0; k < 40 && (carol_status(r.f.d, st, sizeof st), strcmp(st, "Focusing")); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, !strcmp(st, "Focusing") && carol_paused(r.f.d) > 0 && shows_soon(c, "Focusing \xC2\xB7 30 min left", 20) &&
                        ui_tree_has(c, "focus.end", NULL, 0));
        CHECK(ui_check(c, "presence", "focusing", &UI_DEFAULT) == 0);
        /* End focus: the pause over, "Lunch" back. */
        CHECK(ui_click_id(c, "focus.end") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && (carol_status(r.f.d, st, sizeof st), strcmp(st, "Lunch")); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, !strcmp(st, "Lunch") && carol_paused(r.f.d) == 0 && !ui_tree_has(c, "focus.end", NULL, 0));
        /* Again, and its time runs out: the same. */
        CHECK(focus_30(c) == 0);
        for (int k = 0; k < 40 && (carol_status(r.f.d, st, sizeof st), strcmp(st, "Focusing")); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(!strcmp(st, "Focusing"));
        CHECK(flow_advance(&r.f, 31 * 60000, 60000) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && (carol_status(r.f.d, st, sizeof st), strcmp(st, "Lunch")); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, !strcmp(st, "Lunch") && !ui_tree_has(c, "focus.end", NULL, 0));
    }
    if (c) CHECK(ui_check_end(c, "presence", "focus_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* status_app:
 * - Set and clear status and out of office. (Desktop)
 * - "Set a status" has Clear status, Cancel and Save. (Desktop)
 * - "Set a status" has an emoji and "What are you up to?"; Enter saves. (Desktop)
 * - The status card has an emoji button, suggestions that fill emoji, text and clear time at once, and five "clear after" chips. (Desktop)
 * - Suggestions: In a meeting (1 hour), Commuting (30 minutes), Out sick (Today), Vacationing (Never), Working remotely (Today), and up to 4 recent. (Desktop)
 * - "Clear after": Never, 30 minutes, 1 hour, 4 hours, Today. (Desktop)
 * - Recent statuses are remembered with your account. (All clients)
 */
static void test_status_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[160];
        shown_user u;
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.51") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Set a status") && ui_shows(c, "What are you up to?") && ui_tree_has(c, "status.emoji", NULL, 0) &&
                        ui_tree_has(c, "modal.button.cancel", NULL, 0) && ui_tree_has(c, "modal.button.save", NULL, 0));
        CHECK_SCREEN(c, ui_shows(c, "In a meeting") && ui_shows(c, "Commuting") && ui_shows(c, "Out sick") && ui_shows(c, "Vacationing") &&
                        ui_shows(c, "Working remotely"));
        for (int k = 0; k < 5; k++) { char id[24]; snprintf(id, sizeof id, "status.clear.%d", k); CHECK(ui_tree_has(c, id, NULL, 0)); }
        CHECK(ui_check(c, "presence", "status_card", &UI_DEFAULT) == 0);
        /* A suggestion: emoji, text and clear time at once (In a meeting: an hour). */
        CHECK(ui_click_id(c, "status.suggest.0") == 0 && ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        CHECK(roster_entry(&r.dave, r.carol.id, &u) && !strcmp(u.st_text, "In a meeting"));
        CHECK(ui_db_int(r.f.d, "SELECT status_expires_ms FROM users WHERE subject='local:carol'") == (long long)(UI_T0 + 3600000ull));
        /* Typed, Enter saves; Clear after Never. Clear status, offered now. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.51") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "modal.button.clear status", nm, sizeof nm) && !strcmp(nm, "Clear status"));
        CHECK(field_type(c, "Writing tests") == 0 && ui_click_id(c, "status.clear.0") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(roster_entry(&r.dave, r.carol.id, &u) && !strcmp(u.st_text, "Writing tests"));
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.51") == 0 && ui_click_id(c, "modal.button.clear status") == 0 && ui_sync(c) == 0);
        CHECK(roster_entry(&r.dave, r.carol.id, &u) && u.st_text[0] == 0);
        /* Recent: on another device of hers, among the suggestions. */
        ui_client *c2 = app_as(&r, "carol");
        CHECK(c2 != NULL);
        if (c2) {
            CHECK(ui_click_id(c2, "rail.you") == 0 && ui_click_id(c2, "menu.51") == 0 && ui_sync(c2) == 0);
            CHECK_SCREEN(c2, ui_shows(c2, "Writing tests"));
            CHECK(ui_key(c2, "Escape", 0, 0) == 0);
        }
    }
    if (c) CHECK(ui_check_end(c, "presence", "status_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* ooo_app:
 * - Out of office asks From, Back on and an optional Message shown to anyone who writes or mentions you. (Desktop)
 * - Dates must be valid, the return later and ahead; empty dates clear it. (Desktop)
 * - The composer warns when a DM partner or someone mentioned is out of office: "Out of office until 3 Dec". (All clients)
 * - The note reads "<name> is out of office until <date>. <message>". (Desktop)
 * - The out-of-office note refreshes every second and clears when the absence ends. (Desktop)
 */
static void test_ooo_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        shown_user u;
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.66") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "From") && ui_shows(c, "Back on") && ui_shows(c, "Message"));
        /* Back before today: refused, the dialog kept. */
        CHECK(field_type(c, "") == 0 && ui_key(c, "Tab", 0, 0) == 0 && field_type(c, "2025-12-01") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Back on") && ui_tree_has(c, "modal.button.ok", NULL, 0));
        CHECK(field_type(c, "2026-01-04") == 0 && ui_key(c, "Tab", 0, 0) == 0 && field_type(c, "Back after the weekend.") == 0 &&
              ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, roster_entry(&r.dave, r.carol.id, &u) && u.ooo_end > UI_T0 && !strcmp(u.ooo_msg, "Back after the weekend."));
        /* Empty dates: cleared. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.66") == 0 && ui_sync(c) == 0);
        CHECK(field_type(c, "") == 0 && ui_key(c, "Tab", 0, 0) == 0 && field_type(c, "") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK(roster_entry(&r.dave, r.carol.id, &u) && u.ooo_end == 0);
        /* dave away until the 3rd: writing to him, the note says so, with his message; mentioning him in #general too. */
        CHECK(set_ooo(&r.dave, UI_T0, UI_T0 + 2 * 86400000ull, "At a conference.") == 0 && ui_sync(c) == 0);
        ocw_channel_info di;
        CHECK(dm_with(&r.carol, r.dave.id, &di) == 0 && open_conv(c, di.channel_id) == 0 && ui_click_id(c, "composer") == 0 && ui_text(c, "hi") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "dave is out of office until 3 Jan. At a conference.", 20) || shows_soon(c, "Out of office until 3 Jan", 20));
        CHECK(ui_check(c, "presence", "ooo_note", &UI_DEFAULT) == 0);
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0 && ui_text(c, "@dave look") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Out of office until 3 Jan", 20) || shows_soon(c, "dave is out of office until 3 Jan", 20));
        /* His absence ends: the note goes within a second. */
        CHECK(ui_daemon_clock(r.f.d, 2 * 86400000ull + 1000) == 0 && ui_clock_advance(c, 2 * 86400000ull + 1000) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "@dave look", 5) && !ui_shows(c, "out of office until"));
    }
    if (c) CHECK(ui_check_end(c, "presence", "ooo_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

int run_presence_tests(void) {
    printf("presence: presence, typing, status, out of office, do-not-disturb\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(presence);
    FLOW(typing);
    FLOW(status);
    FLOW(presence_app);
    FLOW(typing_app);
    FLOW(status_app);
    FLOW(focus_app);
    FLOW(ooo_app);
    return failures;
}
