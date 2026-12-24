/* Unread and read state (docs/details/FEATURES.md): the harness daemon and
 * harness clients, one flow per feature, each asserting the behaviours its
 * comment lists on what the daemon sent, stored or logged, the client's tree
 * or the frame's pixels (docs/details/TESTING.md §2.2c). */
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

static long long qk(ui_daemon *d, const char *fmt, unsigned long long a, unsigned long long b) {
    char sql[600];
    snprintf(sql, sizeof sql, fmt, a, b);
    return ui_db_int(d, sql);
}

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
    static uint64_t token = 16ull << 48;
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

/* `p` has read `ch` up to `mid` (the client's ack). */
static int ack(person *p, uint64_t ch, uint64_t mid) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_client_ack a = { ch, mid };
    return ocw_encode_client_ack(&w, p->w.version, &a) == OCW_OK ? answer(p, buf, w.len) : -1;
}

/* `p` sets its read position in `ch` to `mid`, back included (0: all unread). */
static int set_cursor(person *p, uint64_t ch, uint64_t mid) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_read_cursor sc = { ch, mid };
    return ocw_encode_set_read_cursor(&w, p->w.version, &sc) == OCW_OK ? answer(p, buf, w.len) : -1;
}

/* A choice in Preferences > Messages, made and saved: `id` scrolled to first. */
static int messages_pref(ui_client *c, const char *id) {
    if (ui_click_id(c, "rail.you") != 0 || ui_click_id(c, "menu.70") != 0 || ui_click_id(c, "prefs.cat.messages") != 0) return -1;
    for (int k = 0; k < 30 && !ui_tree_has(c, id, NULL, 0); k++) { ui_wheel(c, 560, 420, -3); ui_sync(c); }
    return ui_click_id(c, id) == 0 && ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0 ? 0 : -1;
}

static long long cursor_of(ui_daemon *d, uint64_t user, uint64_t ch) {
    return qk(d, "SELECT COALESCE((SELECT message_id FROM delivery_cursors WHERE user_id=%llu AND channel_id=%llu),0)", user, ch);
}

/* The unread count `p` is given for `ch` (the channel list's), or -1. */
static int unread_in(person *p, uint64_t ch) {
    ocw_channel_list_entry e;
    synced(p);
    return listed(p, ch, &e) ? (int)e.unread : -1;
}

static int receipts(person *p, uint8_t share) {
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_read_receipts rr = { share };
    return ocw_encode_read_receipts(&w, p->w.version, &rr) == OCW_OK ? answer(p, buf, w.len) : -1;
}

static int notify_level(person *p, uint64_t ch, uint8_t level) {
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_notify_pref np = { ch, level };
    return ocw_encode_set_notify_pref(&w, p->w.version, &np) == OCW_OK ? answer(p, buf, w.len) : -1;
}

/* read_position:
 * - Read positions only move forward. (Server)
 * - A person's read position in a channel is saved. (All clients)
 * - Each conversation counts unread messages from others since it was last read. (All clients)
 * - Opening a conversation marks it read. (All clients)
 * - Unread counts leave out your own messages, notices, deleted messages, muted people and blocked people. (Server)
 * - Your own messages, Workspace notices and muted people never count. (All clients)
 * - Deleted messages are not counted. (All clients)
 */
static void test_read_position(void) {
    room r;
    static const char *env[] = { "OPENCHIME_NOTICE_CHANNEL_CREATED=general", NULL };   /* a notice to leave out */
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    uint64_t ids[6];
    for (int i = 0; i < 6; i++) {
        char t[32]; snprintf(t, sizeof t, "bob says %d", i);
        CHECK(chan_post(&r.bob, 1, t) == 0);
        ids[i] = newest_in(r.f.d, 1);
    }
    CHECK(chan_post(&r.carol, 1, "her own") == 0);                         /* never hers to read */
    CHECK(unread_in(&r.carol, 1) == 6);
    /* Read to the third: saved, three left, and her other device told. Back to the first by ack: not moved. */
    person c2;
    CHECK(person_in(&c2, r.f.d, "carol") == 0);
    seen(&c2, OCW_MSG_READ_CURSOR, NULL, 0, NULL);
    CHECK(ack(&r.carol, 1, ids[2]) == 0 && cursor_of(r.f.d, r.carol.id, 1) == (long long)ids[2]);
    {
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb; ocw_read_cursor rc;
        CHECK(seen(&c2, OCW_MSG_READ_CURSOR, fr, sizeof fr, &rb) == 1 && ocw_decode_read_cursor(&rb, &rc) == OCW_OK &&
              rc.user_id == r.carol.id && rc.message_id == ids[2]);
    }
    ui_wire_close(&c2.w);
    CHECK(unread_in(&r.carol, 1) == 3);
    CHECK(ack(&r.carol, 1, ids[0]) == 0 && cursor_of(r.f.d, r.carol.id, 1) == (long long)ids[2]);
    /* A deleted one is not counted. */
    {
        uint8_t db[64]; ocw_wbuf dw; ocw_wbuf_init(&dw, db, sizeof db);
        ocw_delete dl = { 1, ids[5] };
        CHECK(ocw_encode_delete(&dw, r.bob.w.version, &dl) == OCW_OK && answer(&r.bob, db, dw.len) == 0);
    }
    CHECK(unread_in(&r.carol, 1) == 2);
    /* A muted person's are not; a blocked person's, withheld from her in a conversation they share, are not
     * (a block withholds in a direct conversation; in a channel it still counts). */
    ocw_channel_info grp;
    uint64_t three[2] = { r.carol.id, r.bob.id };
    CHECK(group_with(&r.alice, three, 2, &grp) == 0);
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_user_mute um = { r.dave.id, 1 };
        CHECK(ocw_encode_set_user_mute(&w, r.carol.w.version, &um) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_block bl = { r.alice.id, 1 };
        CHECK(ocw_encode_set_block(&w, r.carol.w.version, &bl) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
    }
    CHECK(chan_post(&r.dave, 1, "muted dave") == 0 && chan_post(&r.alice, 1, "blocked alice") == 0);
    CHECK(unread_in(&r.carol, 1) == 3);                                     /* alice's, in a channel, still counts */
    CHECK(chan_post(&r.alice, grp.channel_id, "blocked, in the group") == 0 && chan_post(&r.bob, grp.channel_id, "bob, in the group") == 0);
    CHECK(unread_in(&r.carol, grp.channel_id) == 1);
    /* A workspace notice (a channel made, said in #general) is no one's unread. */
    CHECK(ch_create(&r.bob, "noticed", 1, NULL) == 0 && said(r.f.d, 1, "@bob created #noticed.") == 1);
    CHECK(unread_in(&r.carol, 1) == 3);
    /* Read to the newest: nothing. Saved across a restart. */
    CHECK(ack(&r.carol, 1, newest_in(r.f.d, 1)) == 0 && unread_in(&r.carol, 1) == 0);
    CHECK(db_as_left(r.f.d, "SELECT 1") == 0 && room_back(&r) == 0 && unread_in(&r.carol, 1) == 0);
    room_close(&r);
}

/* mark_all_read:
 * - A person can mark everything read. (All clients)
 * - Mark all read moves every conversation to its newest message. (All clients)
 * - Mark all read clears at once, in one request. (All clients)
 */
static void test_mark_all_read(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info a, b;
    CHECK(ch_create(&r.bob, "one", 1, &a) == 0 && ch_create(&r.bob, "two", 1, &b) == 0);
    CHECK(ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, a.channel_id, NULL) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, b.channel_id, NULL) == 0);
    for (int i = 0; i < 3; i++) {
        CHECK(chan_post(&r.bob, 1, "in general") == 0 && chan_post(&r.bob, a.channel_id, "in one") == 0 && chan_post(&r.bob, b.channel_id, "in two") == 0);
    }
    ocw_channel_info di;
    CHECK(dm_with(&r.bob, r.carol.id, &di) == 0);
    uint64_t dm = di.channel_id;
    CHECK(dm && chan_post(&r.bob, dm, "direct") == 0);
    CHECK(unread_in(&r.carol, 1) == 3 && unread_in(&r.carol, a.channel_id) == 3 && unread_in(&r.carol, dm) == 1);
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_mark_all_read(&w, r.carol.w.version) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
    CHECK(unread_in(&r.carol, 1) == 0 && unread_in(&r.carol, a.channel_id) == 0 && unread_in(&r.carol, b.channel_id) == 0 && unread_in(&r.carol, dm) == 0);
    CHECK(cursor_of(r.f.d, r.carol.id, b.channel_id) == (long long)newest_in(r.f.d, b.channel_id));
    room_close(&r);
}

/* mark_unread:
 * - Marking unread needs read access to the channel. (Server)
 * - Marking unread moves the read position on all of the person's devices. (All clients)
 * - A person can set their read position anywhere, including back to the start. (All clients)
 * - Marking unread is private to the person. (All clients)
 * - A person can mark unread from a message, or the whole conversation, on every device. (All clients)
 */
static void test_mark_unread(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t ids[4];
    for (int i = 0; i < 4; i++) { CHECK(chan_post(&r.bob, 1, "to read") == 0); ids[i] = newest_in(r.f.d, 1); }
    CHECK(ack(&r.carol, 1, ids[3]) == 0 && unread_in(&r.carol, 1) == 0);
    person c2;
    CHECK(person_in(&c2, r.f.d, "carol") == 0);
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb;
    seen(&c2, OCW_MSG_READ_CURSOR, NULL, 0, NULL);
    seen(&r.dave, OCW_MSG_READ_CURSOR, NULL, 0, NULL);
    /* Unread from the second: back, three unread; her other device told, nobody else. */
    CHECK(set_cursor(&r.carol, 1, ids[0]) == 0 && cursor_of(r.f.d, r.carol.id, 1) == (long long)ids[0]);
    CHECK(unread_in(&r.carol, 1) == 3);
    ocw_read_cursor rc;
    CHECK(seen(&c2, OCW_MSG_READ_CURSOR, fr, sizeof fr, &rb) >= 1 && ocw_decode_read_cursor(&rb, &rc) == OCW_OK && rc.message_id == ids[0] && rc.user_id == r.carol.id);
    CHECK(seen(&r.dave, OCW_MSG_READ_CURSOR, NULL, 0, NULL) == 0);
    /* The whole conversation: back to the start. */
    CHECK(set_cursor(&r.carol, 1, 0) == 0 && unread_in(&r.carol, 1) == 4);
    /* A private channel she cannot read: refused. */
    ocw_channel_info priv;
    CHECK(ch_create(&r.alice, "inner", 0, &priv) == 0 && chan_post(&r.alice, priv.channel_id, "private") == 0);
    CHECK(set_cursor(&r.carol, priv.channel_id, 0) == OCW_ERR_NOT_A_MEMBER);
    ui_wire_close(&c2.w);
    room_close(&r);
}

/* thread_read:
 * - A person's read position in a thread is saved. (All clients)
 * - Opening a thread marks its replies read; the thread's read position only moves forward. (All clients)
 * - A person can mark a thread's replies read up to a message, or all. (All clients)
 * - Thread replies count in the Threads view, not the channel, unless also sent to the channel. (All clients)
 */
static void test_thread_read(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.carol, 1, "a root") == 0);
    uint64_t root = newest_in(r.f.d, 1);
    CHECK(ack(&r.carol, 1, root) == 0);
    uint64_t rep[3];
    for (int i = 0; i < 3; i++) {
        CHECK(chan_reply(&r.bob, 1, root, 0, "a reply") == 0);
        rep[i] = (uint64_t)qk(r.f.d, "SELECT MAX(id) FROM messages WHERE parent_id=%llu AND %llu>0", root, 1);
    }
    ocw_thread_summary ts;
    CHECK(listed_thread(&r.carol, root, &ts) && ts.unread == 3);
    CHECK(unread_in(&r.carol, 1) == 0);                                      /* not the channel's */
    /* Read to the second: one left, saved. Back to the first: not moved. */
    uint8_t buf[64]; ocw_wbuf w;
    ocw_mark_thread_read mt = { root, rep[1] };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_mark_thread_read(&w, r.carol.w.version, &mt) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
    CHECK(listed_thread(&r.carol, root, &ts) && ts.unread == 1);
    CHECK(qk(r.f.d, "SELECT last_read_reply_id FROM thread_reads WHERE user_id=%llu AND root_id=%llu", r.carol.id, root) == (long long)rep[1]);
    mt.up_to = rep[0];
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_mark_thread_read(&w, r.carol.w.version, &mt) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
    CHECK(listed_thread(&r.carol, root, &ts) && ts.unread == 1);
    /* All: 0 means every reply. */
    mt.up_to = 0;
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_mark_thread_read(&w, r.carol.w.version, &mt) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
    CHECK(listed_thread(&r.carol, root, &ts) && ts.unread == 0);
    /* Also sent to the channel: counted there. */
    CHECK(chan_reply(&r.bob, 1, root, 1, "a reply for everyone") == 0);
    CHECK(unread_in(&r.carol, 1) == 1);
    room_close(&r);
}

/* counts:
 * - Unread counts follow notification levels, ignoring quiet hours and pauses: mutes silence, priority people break through, mentions-only counts mentions, keywords and broadcasts. (Server)
 * - The number counts mentions, keywords and priority people; in a DM, every unread message. (All clients)
 * - Before history loads, the server's unread count fills the badge. (All clients)
 */
static void test_counts(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info quiet, hush;
    CHECK(ch_create(&r.bob, "quiet", 1, &quiet) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, quiet.channel_id, NULL) == 0);
    CHECK(ch_create(&r.bob, "hush", 1, &hush) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, hush.channel_id, NULL) == 0);
    /* #quiet at mentions only; #hush muted; keywords and a priority person set. */
    CHECK(notify_level(&r.carol, quiet.channel_id, OCW_NOTIFY_MENTIONS) == 0);
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_mute sm = { hush.channel_id, 1, 0 };
        CHECK(ocw_encode_set_mute(&w, r.carol.w.version, &sm) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
        ocw_slice kw[1] = { ocw_slice_str("deploy") };
        ocw_set_keywords sk = { 1, kw };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_set_keywords(&w, r.carol.w.version, &sk) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
        uint64_t pp[1] = { r.dave.id };
        ocw_set_priority sp = { 1, pp };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_set_priority(&w, r.carol.w.version, &sp) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
    }
    /* In #quiet: plain (not counted), a mention, a keyword, @channel, the priority person: four. */
    CHECK(chan_post(&r.bob, quiet.channel_id, "just chatter") == 0);
    CHECK(chan_post(&r.bob, quiet.channel_id, "@carol look") == 0);
    CHECK(chan_post(&r.bob, quiet.channel_id, "the deploy is out") == 0);
    CHECK(chan_post(&r.bob, quiet.channel_id, "@channel heads up") == 0);
    CHECK(chan_post(&r.dave, quiet.channel_id, "dave, who matters") == 0);
    CHECK(unread_in(&r.carol, quiet.channel_id) == 4);
    /* Muted: nothing, not even a mention, nor the priority person. */
    CHECK(chan_post(&r.bob, hush.channel_id, "@carol in the hush") == 0 && chan_post(&r.dave, hush.channel_id, "dave in the hush") == 0);
    CHECK(unread_in(&r.carol, hush.channel_id) == 0);
    /* Quiet hours or a pause change no count. */
    {
        /* Paused for a day, and quiet hours round the clock. */
        char sql[300];
        snprintf(sql, sizeof sql, "UPDATE users SET dnd_until_ms=%llu, dnd_mode=1, allow_start_min=0, allow_end_min=0 WHERE id=%llu",
                 (unsigned long long)(UI_T0 + 86400000ull), (unsigned long long)r.carol.id);
        CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
    }
    CHECK(unread_in(&r.carol, quiet.channel_id) == 4);
    /* A DM counts every message. */
    ocw_channel_info di;
    CHECK(dm_with(&r.bob, r.carol.id, &di) == 0);
    uint64_t dm = di.channel_id;
    CHECK(dm && chan_post(&r.bob, dm, "one") == 0 && chan_post(&r.bob, dm, "two") == 0 && unread_in(&r.carol, dm) == 2);
    room_close(&r);
}

/* receipts:
 * - A person can share or stop sharing their read receipts. (All clients)
 * - When both share receipts, members see how far others have read. (All clients)
 * - The read-receipts choice syncs to all of the person's devices. (All clients)
 * - A person can turn sharing receipts on or off; turning on never shows earlier reading. (All clients)
 * - Turning off your receipts still lets you see others'. (All clients)
 * - A member who joins while receipts are off never has that period's reading shown. (Server)
 */
static void test_receipts(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "read me") == 0);
    uint64_t m1 = newest_in(r.f.d, 1);
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb; ocw_read_cursor rc;
    person c2;
    CHECK(person_in(&c2, r.f.d, "carol") == 0);
    /* Both sharing (the default): bob sees carol's read. */
    seen(&r.bob, OCW_MSG_READ_CURSOR, NULL, 0, NULL);
    CHECK(ack(&r.carol, 1, m1) == 0);
    CHECK(seen(&r.bob, OCW_MSG_READ_CURSOR, fr, sizeof fr, &rb) >= 1 && ocw_decode_read_cursor(&rb, &rc) == OCW_OK &&
          rc.user_id == r.carol.id && rc.message_id == m1);
    /* carol stops: her other device told; bob sees none of her reading. */
    seen(&c2, OCW_MSG_READ_RECEIPTS, NULL, 0, NULL);
    CHECK(receipts(&r.carol, 0) == 0);
    ocw_read_receipts got;
    CHECK(seen(&c2, OCW_MSG_READ_RECEIPTS, fr, sizeof fr, &rb) >= 1 && ocw_decode_read_receipts(&rb, &got) == OCW_OK && got.share == 0);
    CHECK(chan_post(&r.bob, 1, "read me while off") == 0);
    uint64_t m2 = newest_in(r.f.d, 1);
    seen(&r.bob, OCW_MSG_READ_CURSOR, NULL, 0, NULL);
    CHECK(ack(&r.carol, 1, m2) == 0 && seen(&r.bob, OCW_MSG_READ_CURSOR, NULL, 0, NULL) == 0);
    /* Off, she still sees bob's. */
    seen(&r.carol, OCW_MSG_READ_CURSOR, NULL, 0, NULL);
    CHECK(ack(&r.bob, 1, m2) == 0 && seen(&r.carol, OCW_MSG_READ_CURSOR, NULL, 0, NULL) >= 1);
    /* On again: what she read while off is not shown; reading from now is. */
    seen(&r.bob, OCW_MSG_READ_CURSOR, NULL, 0, NULL);
    CHECK(receipts(&r.carol, 1) == 0 && seen(&r.bob, OCW_MSG_READ_CURSOR, NULL, 0, NULL) == 0);
    CHECK(chan_post(&r.bob, 1, "read me after") == 0);
    uint64_t m3 = newest_in(r.f.d, 1);
    CHECK(ack(&r.carol, 1, m3) == 0 && seen(&r.bob, OCW_MSG_READ_CURSOR, fr, sizeof fr, &rb) >= 1 && ocw_decode_read_cursor(&rb, &rc) == OCW_OK && rc.message_id == m3);
    /* dave joins a channel while his receipts are off: that period is never shown, after he turns them on. */
    ocw_channel_info later;
    CHECK(ch_create(&r.bob, "later", 1, &later) == 0 && chan_post(&r.bob, later.channel_id, "before dave") == 0);
    uint64_t lm = newest_in(r.f.d, later.channel_id);
    CHECK(receipts(&r.dave, 0) == 0 && ch_ref(&r.dave, OCW_MSG_JOIN_CHANNEL, later.channel_id, NULL) == 0 && ack(&r.dave, later.channel_id, lm) == 0);
    seen(&r.bob, OCW_MSG_READ_CURSOR, NULL, 0, NULL);
    CHECK(receipts(&r.dave, 1) == 0 && seen(&r.bob, OCW_MSG_READ_CURSOR, NULL, 0, NULL) == 0);
    ui_wire_close(&c2.w);
    room_close(&r);
}

/* receipts_off:
 * - With receipts off for the workspace, nothing is shared; a person who turned theirs off still sees others'. (All clients)
 * - OPENCHIME_READ_RECEIPTS (on by default) decides whether members see who has read a message. (Operator)
 * - OPENCHIME_READ_RECEIPTS off hides all reading; turned back on, receipts start from then. (Operator)
 */
static void test_receipts_off(void) {
    room r;
    static const char *env[] = { "OPENCHIME_READ_RECEIPTS=off", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "read me") == 0);
    uint64_t m1 = newest_in(r.f.d, 1);
    seen(&r.bob, OCW_MSG_READ_CURSOR, NULL, 0, NULL);
    CHECK(ack(&r.carol, 1, m1) == 0 && seen(&r.bob, OCW_MSG_READ_CURSOR, NULL, 0, NULL) == 0);
    room_close(&r);
}

/* ==== The app ======================================================================== */

/* The name `c` gives conversation `ch` in the sidebar, into `nm`. */
static const char *conv_name(ui_client *c, uint64_t ch, char *nm, size_t cap) {
    char id[32];
    snprintf(id, sizeof id, "conv.%llu", (unsigned long long)ch);
    nm[0] = 0;
    ui_sync(c);
    ui_tree_has(c, id, nm, cap);
    return nm;
}

/* badges_app:
 * - Badges count only what is about you; other unread is bold. (Desktop)
 * - Other unread shows as a dot; a muted conversation shows neither. (All clients)
 * - Mark all read says "Marked N conversations read." or "Nothing unread." (All clients)
 * - Mark all read can ask first: "Mark N conversations as read?" (Desktop)
 * - Before history loads, the server's unread count fills the badge. (All clients)
 * - The Threads badge counts unread replies, rising at once except for muted people. (All clients)
 * - Next and previous unread skip read conversations. (Desktop)
 */
static void test_badges_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info quiet, hush, plain;
    CHECK(ch_create(&r.bob, "quiet", 1, &quiet) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, quiet.channel_id, NULL) == 0);
    CHECK(ch_create(&r.bob, "hush", 1, &hush) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, hush.channel_id, NULL) == 0);
    CHECK(ch_create(&r.bob, "plain", 1, &plain) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, plain.channel_id, NULL) == 0);
    CHECK(notify_level(&r.carol, quiet.channel_id, OCW_NOTIFY_MENTIONS) == 0);
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_mute sm = { hush.channel_id, 1, 0 };
        CHECK(ocw_encode_set_mute(&w, r.carol.w.version, &sm) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
    }
    /* Before she signs in: a mention and chatter in #quiet, chatter in #hush; nothing in #plain. */
    CHECK(chan_post(&r.bob, quiet.channel_id, "@carol look here") == 0 && chan_post(&r.bob, quiet.channel_id, "@carol and here") == 0 &&
          chan_post(&r.bob, quiet.channel_id, "chatter") == 0 && chan_post(&r.bob, hush.channel_id, "@carol hushed") == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[160];
        /* The server's counts, before any history: 2 for her in #quiet; #hush shows nothing. */
        CHECK_SCREEN(c, !strcmp(conv_name(c, quiet.channel_id, nm, sizeof nm), "quiet, 2 for you"));
        CHECK_SCREEN(c, !strcmp(conv_name(c, hush.channel_id, nm, sizeof nm), "hush"));
        /* Plain chatter where everything notifies: a dot ("unread"), no number. */
        CHECK(chan_post(&r.bob, plain.channel_id, "just talk") == 0);
        for (int k = 0; k < 40 && strcmp(conv_name(c, plain.channel_id, nm, sizeof nm), "plain, unread"); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, !strcmp(nm, "plain, unread"));
        CHECK(ui_check(c, "unread", "badges", &UI_DEFAULT) == 0);       /* the count, the bold, the muted plain */
        /* Next unread from #general, twice: #plain and #quiet, never #hush. */
        CHECK(open_conv(c, 1) == 0);
        int saw_quiet = 0, saw_plain = 0, saw_hush = 0;
        for (int k = 0; k < 2; k++) {
            CHECK(ui_cmd(c, "{\"cmd\":\"key\",\"key\":\"Down\",\"alt\":1,\"shift\":1}", NULL, 0) == 0 && ui_sync(c) == 0);
            ui_tree_has(c, "composer", nm, sizeof nm);
            saw_quiet |= !strcmp(nm, "Message #quiet"); saw_plain |= !strcmp(nm, "Message #plain"); saw_hush |= !strcmp(nm, "Message #hush");
        }
        CHECK(saw_quiet && saw_plain && !saw_hush);
        /* The Threads badge: a reply to her rises at once. */
        CHECK(chan_post(&r.carol, 1, "my root") == 0);
        uint64_t root = newest_in(r.f.d, 1);
        CHECK(chan_reply(&r.bob, 1, root, 0, "a reply to carol") == 0);
        CHECK_SCREEN(c, shows_soon(c, "Threads", 20));
        /* Back in #general; more arrives in the two she has read. */
        CHECK(open_conv(c, 1) == 0 && chan_post(&r.bob, plain.channel_id, "more talk") == 0 && chan_post(&r.bob, quiet.channel_id, "@carol again") == 0);
        for (int k = 0; k < 40 && strcmp(conv_name(c, quiet.channel_id, nm, sizeof nm), "quiet, 1 for you"); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        /* Asked first, when she wants it: Cancel leaves them; Mark read clears them. */
        CHECK(messages_pref(c, "prefs.confirmall.1") == 0);
        CHECK(ui_key(c, "Escape", 0, 1) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Mark 2 conversations as read?", 20) && ui_tree_has(c, "modal.button.cancel", NULL, 0));
        CHECK(ui_check(c, "unread", "mark_all_asked", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "modal.button.cancel") == 0 && ui_sync(c) == 0);
        CHECK(!strcmp(conv_name(c, quiet.channel_id, nm, sizeof nm), "quiet, 1 for you"));
        /* Shift+Esc: everything read, said with the count; again: nothing. */
        CHECK(ui_key(c, "Escape", 0, 1) == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "modal.button.mark read") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Marked 2 conversations read.", 20));
        CHECK(!strcmp(conv_name(c, quiet.channel_id, nm, sizeof nm), "quiet"));
        CHECK(ui_key(c, "Escape", 0, 1) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Nothing unread.", 20));
    }
    if (c) CHECK(ui_check_end(c, "unread", "badges_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* divider_app:
 * - Opening a conversation marks it read. (All clients)
 * - With "Leave what I haven't seen unread", opening a conversation marks read only what has been on screen. (Desktop)
 * - Opening a conversation keeps "New" where the read marker was, then marks it read. (Desktop)
 * - A red "New" rule marks the first unread message. (Desktop)
 * - The header's "N new ↑" goes to the first unread message. (Desktop)
 * - A red "N new ↑" pill jumps to unread. (Desktop)
 * - Sending your own message clears the unread divider. (Desktop)
 * - "Unread from here" moves the read position and the New line: "Marked unread." (Desktop)
 * - The conversation on screen, scrolled to the end in the front window, is marked read; not while editing or previewing. (Desktop)
 * - History replayed at start is marked read, so a relaunch does not show everything unread. (All clients)
 * - The first visit to a conversation after a start shows "New" above what arrived while the app was closed. (Desktop)
 */
static void test_divider_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info side;
    CHECK(ch_create(&r.bob, "side", 1, &side) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, side.channel_id, NULL) == 0);
    const uint64_t S = side.channel_id;
    CHECK(chan_post(&r.bob, S, "already read") == 0);
    uint64_t seen0 = newest_in(r.f.d, S);
    CHECK(ack(&r.carol, S, seen0) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[48], nm[64];
        /* Started with it read: shown read, though its history is replayed. */
        for (int k = 0; k < 40 && strcmp(conv_name(c, S, nm, sizeof nm), "side"); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, !strcmp(nm, "side"));
        /* Three more, and a new start of the app: unread, and its first visit
         * has the New rule and the pill. */
        CHECK(chan_post(&r.bob, S, "away 1") == 0 && chan_post(&r.bob, S, "away 2") == 0 && chan_post(&r.bob, S, "away 3") == 0);
        CHECK(ui_client_restart(c, &UI_DEFAULT, r.f.now) == 0 && synced_soon(c, 40));
        for (int k = 0; k < 40 && strcmp(conv_name(c, S, nm, sizeof nm), "side, unread"); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, !strcmp(nm, "side, unread"));
        CHECK(open_conv(c, S) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 60 && !ui_tree_has(c, "header.unread", NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, ui_shows(c, "New") && ui_tree_has(c, "header.unread", NULL, 0));
        CHECK(ui_check(c, "unread", "first_visit", &UI_DEFAULT) == 0);
        seen0 = newest_in(r.f.d, S);
        /* Visited, read, left; 40 arrive while she is elsewhere. */
        CHECK(open_conv(c, S) == 0 && lands_soon(c, seen0, 40) && open_conv(c, 1) == 0);
        uint64_t first = 0;
        for (int k = 0; k < 40; k++) {
            char t[32]; snprintf(t, sizeof t, "new %d", k);
            CHECK(chan_post(&r.bob, S, t) == 0);
            if (!first) first = newest_in(r.f.d, S);
        }
        CHECK(ui_sync(c) == 0);
        /* Opened again: the New rule over the first unread, the pill, and read. */
        CHECK(open_conv(c, S) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 60 && !ui_tree_has(c, "header.unread", NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, ui_shows(c, "New") && ui_tree_has(c, "header.unread", NULL, 0));
        CHECK(ui_check(c, "unread", "new_pill", &UI_DEFAULT) == 0);
        for (int k = 0; k < 40 && cursor_of(r.f.d, r.carol.id, S) != (long long)newest_in(r.f.d, S); k++) { ui_sync(c); ui_clock_advance(c, 0); ui_sync(c); }
        CHECK(cursor_of(r.f.d, r.carol.id, S) == (long long)newest_in(r.f.d, S));
        /* The pill: at the first unread, the rule above it. */
        CHECK(ui_click_id(c, "header.unread") == 0 && ui_sync(c) == 0 && lands_soon(c, first, 40));
        CHECK(ui_check(c, "unread", "new_rule", &UI_DEFAULT) == 0);
        /* Her own message: the rule gone. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "caught up") == 0 && ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
        CHECK_SCREEN(c, !ui_tree_has(c, "header.unread", NULL, 0));
        /* Unread from a message: said, the server's position before it. */
        uint64_t mid = newest_in(r.f.d, S);
        CHECK(chan_post(&r.bob, S, "mark me") == 0);
        uint64_t mark = newest_in(r.f.d, S);
        CHECK(lands_soon(c, mark, 40) && msg_menu(c, mark) == 0 && ui_click_id(c, "menu.107") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Marked unread.", 20));
        for (int k = 0; k < 40 && cursor_of(r.f.d, r.carol.id, S) >= (long long)mark; k++) { ui_sync(c); }
        CHECK(cursor_of(r.f.d, r.carol.id, S) == (long long)mid);
        /* And it stays so while she is in it, at its end, in front. */
        CHECK(flow_advance(&r.f, 3000, 500) == 0 && ui_sync(c) == 0 && cursor_of(r.f.d, r.carol.id, S) == (long long)mid);
        /* Left and come back to: read. */
        CHECK(open_conv(c, 1) == 0 && open_conv(c, S) == 0);
        for (int k = 0; k < 40 && cursor_of(r.f.d, r.carol.id, S) != (long long)mark; k++) { ui_sync(c); ui_clock_advance(c, 0); ui_sync(c); }
        CHECK(cursor_of(r.f.d, r.carol.id, S) == (long long)mark);
        /* While previewing, what arrives is not marked read. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "a *draft*") == 0 && ui_key(c, "P", 1, 1) == 0 && ui_sync(c) == 0);
        long long before = cursor_of(r.f.d, r.carol.id, S);
        CHECK(chan_post(&r.bob, S, "while previewing") == 0 && ui_sync(c) == 0 && flow_advance(&r.f, 3000, 500) == 0);
        CHECK(cursor_of(r.f.d, r.carol.id, S) == before);
        CHECK(ui_key(c, "P", 1, 1) == 0 && ui_sync(c) == 0);
        /* Back at the end: read. */
        CHECK(ui_key(c, "a", 1, 0) == 0 && ui_key(c, "Backspace", 0, 0) == 0 && ui_wheel(c, 600, 400, -50) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && cursor_of(r.f.d, r.carol.id, S) != (long long)newest_in(r.f.d, S); k++) { ui_sync(c); ui_clock_advance(c, 0); ui_sync(c); }
        CHECK(cursor_of(r.f.d, r.carol.id, S) == (long long)newest_in(r.f.d, S));
        (void)id;
        /* "Leave what I haven't seen unread": fifty unread in #long; opened,
         * read only as far as the screen showed; at its end, all of it. */
        CHECK(messages_pref(c, "prefs.readmode.1") == 0);
        ocw_channel_info lg;
        CHECK(ch_create(&r.bob, "long", 1, &lg) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, lg.channel_id, NULL) == 0);
        for (int k = 0; k < 50; k++) { char t[32]; snprintf(t, sizeof t, "long %d", k); CHECK(chan_post(&r.bob, lg.channel_id, t) == 0); }
        uint64_t last = newest_in(r.f.d, lg.channel_id);
        CHECK(ui_sync(c) == 0 && open_conv(c, lg.channel_id) == 0);
        for (int k = 0; k < 40; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        long long part = cursor_of(r.f.d, r.carol.id, lg.channel_id);
        CHECK_SCREEN(c, part > 0 && part < (long long)last && ui_shows(c, "long 0"));
        for (int k = 0; k < 60 && cursor_of(r.f.d, r.carol.id, lg.channel_id) != (long long)last; k++) {
            ui_wheel(c, 560, 400, -10); ui_sync(c); ui_clock_advance(c, 0); ui_sync(c);
        }
        CHECK(cursor_of(r.f.d, r.carol.id, lg.channel_id) == (long long)last);
    }
    if (c) CHECK(ui_check_end(c, "unread", "divider_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* Preferences > Notifications' "levels" button, scrolled to: the sound rows
 * above it take more than the page shows. 0, or -1 when it never shows. */
static int prefs_levels_reach(ui_client *c) {
    for (int k = 0; k < 30 && !ui_tree_has(c, "prefs.levels.0", NULL, 0); k++) { ui_wheel(c, 560, 500, -3); ui_sync(c); }
    return ui_tree_has(c, "prefs.levels.0", NULL, 0) ? 0 : -1;
}

/* receipts_app:
 * - Notification settings have a switch for sharing read receipts. (Desktop)
 * - "Share my read receipts", or "Off for this workspace: nobody sees who has read what." (Desktop)
 * - "✓ Seen by" under the last message names up to 3, then "+N". (Desktop)
 * - Seen-by lists members who read up to a message, never yourself; nothing shows when receipts are off for the workspace. (All clients)
 */
static void test_receipts_app(void) {
    room r;
    /* Two more readers, so five read: three named, "+2". */
    static const char *env[] = { "OPENCHIME_DEV_USERS=" UI_USERS ",erin:pw-erin-harness:member,frank:pw-frank-harness:member", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    person erin, frank;
    CHECK(person_in(&erin, r.f.d, "erin") == 0 && person_in(&frank, r.f.d, "frank") == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0 && ui_text(c, "who has seen this") == 0 && ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
        uint64_t m = newest_in(r.f.d, 1);
        /* Bob reads it: named; never carol herself. */
        CHECK(ack(&r.bob, 1, m) == 0);
        CHECK_SCREEN(c, shows_soon(c, "\xE2\x9C\x93 Seen by bob", 40) && !ui_shows(c, "Seen by carol"));
        /* Five: three names, then +2. */
        CHECK(ack(&r.dave, 1, m) == 0 && ack(&r.alice, 1, m) == 0 && ack(&erin, 1, m) == 0 && ack(&frank, 1, m) == 0);
        CHECK_SCREEN(c, shows_soon(c, "+2", 40));
        CHECK(ui_check(c, "unread", "seen_by", &UI_DEFAULT) == 0);
        /* The switch, in Notifications: on; off, and stored. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.notifications") == 0 && prefs_levels_reach(c) == 0 && ui_click_id(c, "prefs.levels.0") == 0 && ui_sync(c) == 0);
        char nm[96];
        CHECK_SCREEN(c, ui_tree_has(c, "prefs.receipts", nm, sizeof nm) && !strcmp(nm, "Share my read receipts, on"));
        CHECK(ui_click_id(c, "prefs.receipts") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "prefs.receipts", nm, sizeof nm) && !strcmp(nm, "Share my read receipts, off"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
    }
    ui_wire_close(&erin.w); ui_wire_close(&frank.w);
    if (c) CHECK(ui_check_end(c, "unread", "receipts_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* receipts_off_app:
 * - "Share my read receipts", or "Off for this workspace: nobody sees who has read what." (Desktop)
 */
static void test_receipts_off_app(void) {
    room r;
    static const char *env[] = { "OPENCHIME_READ_RECEIPTS=off", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0 && ui_text(c, "who has seen this") == 0 && ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
        CHECK(ack(&r.bob, 1, newest_in(r.f.d, 1)) == 0 && flow_advance(&r.f, 2000, 500) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "Seen by"));
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.notifications") == 0 && prefs_levels_reach(c) == 0 && ui_click_id(c, "prefs.levels.0") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Off for this workspace: nobody sees who has read what.") && !ui_tree_has(c, "prefs.receipts", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
    }
    if (c) CHECK(ui_check_end(c, "unread", "receipts_off_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* unread_view_app:
 * - The unread view shows all unread, unread DMs, or unread in channels set to everything. (All clients)
 * - Reading the unread view marks nothing read. (All clients)
 */
static void test_unread_view_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info di, side;
    CHECK(dm_with(&r.bob, r.carol.id, &di) == 0 && chan_post(&r.bob, di.channel_id, "a direct word") == 0);
    CHECK(ch_create(&r.bob, "side", 1, &side) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, side.channel_id, NULL) == 0);
    CHECK(chan_post(&r.bob, side.channel_id, "a channel word") == 0);
    {
        static uint8_t fr[OCW_MAX_FRAME_SIZE];
        for (uint8_t f = 1; f <= 3; f++) {
            uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            synced(&r.carol);
            int n = 0, other = 0;
            if (ocw_encode_list_activity(&w, r.carol.w.version, f) == OCW_OK && ui_wire_send(&r.carol.w, buf, w.len) == 0)
                for (int i = 0; i < 2000; i++) {
                    ocw_header h; ocw_rbuf rb;
                    int t = ui_wire_until(&r.carol.w, 0, fr, sizeof fr, &h, &rb);
                    if (t < 0 || t == OCW_MSG_ACTIVITY) break;
                    if (t == OCW_MSG_ACTIVITY_ENTRY) { ocw_activity_entry a; if (ocw_decode_activity_entry(&rb, &a) == OCW_OK) { if (a.kind == OCW_ACT_UNREAD) n++; else other++; } }
                }
            CHECK(n == (f == 1 ? 2 : 1) && other == 0);      /* all unread; DMs; channels */
        }
    }
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(ui_click_id(c, "rail.activity") == 0 && ui_click_id(c, "activity.filter.unreads") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "a direct word", 40) && ui_shows(c, "a channel word"));
        CHECK(ui_check(c, "unread", "unread_view", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "activity.filter.dms") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "a direct word", 40) && !ui_shows(c, "a channel word"));
        CHECK(ui_click_id(c, "activity.filter.channels") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "a channel word", 40) && !ui_shows(c, "a direct word"));
        /* Read in the view, read nowhere. */
        CHECK(cursor_of(r.f.d, r.carol.id, side.channel_id) == 0 && cursor_of(r.f.d, r.carol.id, di.channel_id) == 0);
    }
    if (c) CHECK(ui_check_end(c, "unread", "unread_view_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

int run_unread_tests(void) {
    printf("unread: read positions, counts, mark read and unread, receipts\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(read_position);
    FLOW(mark_all_read);
    FLOW(mark_unread);
    FLOW(thread_read);
    FLOW(counts);
    FLOW(receipts);
    FLOW(receipts_off);
    FLOW(badges_app);
    FLOW(divider_app);
    FLOW(receipts_app);
    FLOW(receipts_off_app);
    FLOW(unread_view_app);
    return failures;
}
