/* Threads: replies, their counts, following, opening one, the Threads view
 * (docs/details/FEATURES.md): the harness daemon and harness clients, one flow
 * per feature, each asserting the behaviours its comment lists on what the
 * daemon sent, stored or logged, the client's tree or the frame's pixels
 * (docs/details/TESTING.md §2.2c). */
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

/* `sql`'s one number, with `a` and `b` put in for %llu. */
static long long q2(ui_daemon *d, const char *fmt, unsigned long long a, unsigned long long b) {
    char sql[600];
    snprintf(sql, sizeof sql, fmt, a, b);
    return ui_db_int(d, sql);
}

/* A reply by `p` to `parent` in `ch`: its id, or 0. */
static uint64_t reply(person *p, ui_daemon *d, uint64_t ch, uint64_t parent, int also, const char *text) {
    if (chan_reply(p, ch, parent, also, text) != 0) return 0;
    return (uint64_t)q2(d, "SELECT MAX(id) FROM messages WHERE author_id=%llu AND parent_id IS NOT NULL AND %llu>0", p->id, 1);
}

/* The newest top-level message in `ch`. */
static uint64_t root_in(ui_daemon *d, uint64_t ch) {
    return (uint64_t)q2(d, "SELECT MAX(id) FROM messages WHERE channel_id=%llu AND parent_id IS NULL AND %llu>0", ch, 1);
}

/* Frames of `type` that reached `p` since it last looked (a SYNC's barrier),
 * the last of them decoded into `last`. */
static int frames(person *p, uint16_t type, uint8_t *fr, size_t cap, ocw_rbuf *last) {
    static uint64_t token = 3ull << 48;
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

/* The last THREAD_META `p` was sent for `root`, into `m`: 1, or 0 when none came. */
static int meta_of(person *p, uint64_t root, ocw_thread_meta *m) {
    static uint8_t tmp[OCW_MAX_FRAME_SIZE];
    static uint64_t token = 5ull << 48;
    uint8_t sb[64]; ocw_wbuf w; ocw_wbuf_init(&w, sb, sizeof sb);
    ocw_sync sy = { ++token };
    if (ocw_encode_sync(&w, p->w.version, &sy) != OCW_OK || ui_wire_write(&p->w, sb, w.len) != 0) return 0;
    int got = 0;
    for (;;) {
        ocw_header h; ocw_rbuf r;
        int k = ui_wire_frame(&p->w, tmp, sizeof tmp);
        if (k < 0 || ocw_parse_frame(tmp, (size_t)k, &h, &r) != OCW_OK) return got;
        if (h.msg_type == OCW_MSG_SYNC_DONE) { ocw_sync dn; if (ocw_decode_sync(&r, &dn) == OCW_OK && dn.token == sy.token) return got; continue; }
        ocw_thread_meta t;
        if (h.msg_type == OCW_MSG_THREAD_META && ocw_decode_thread_meta(&r, &t) == OCW_OK && t.message_id == root) { *m = t; got = 1; }
    }
}

/* LIST_THREAD: the replies `p` is given, ids into `ids` (oldest first), and the
 * terminator into `t`. Their number, or the ERROR's code negated. */
static int open_thread(person *p, uint64_t ch, uint64_t root, uint64_t *ids, uint8_t *part, int cap, ocw_thread *t, char *why, size_t wcap) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_thread lt = { ch, root };
    synced(p);
    if (ocw_encode_list_thread(&w, p->w.version, &lt) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -9999;
    int n = 0;
    for (int i = 0; i < 2000; i++) {
        ocw_header h; ocw_rbuf r;
        int ty = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (ty < 0) return -9999;
        if (ty == OCW_MSG_THREAD) { if (t) ocw_decode_thread(&r, t); return n; }
        if (ty == OCW_MSG_ERROR) {
            ocw_error e;
            if (ocw_decode_error(&r, &e) != OCW_OK) return -9999;
            if (why) snprintf(why, wcap, "%.*s", (int)e.message.len, (const char *)e.message.ptr);
            return -(int)e.code;
        }
        if (ty == OCW_MSG_THREAD_REPLY) {
            ocw_thread_reply tr;
            if (ocw_decode_thread_reply(&r, &tr) == OCW_OK && tr.parent_id == root) {
                if (n < cap) { ids[n] = tr.message_id; if (part) part[n] = tr.participant; }
                n++;
            }
        }
    }
    return -9999;
}

/* A thread followed (`on` 1) or not (0) by `p`: the THREAD_SUMMARY it was answered with, into `s`. */
static int follow(person *p, uint64_t ch, uint64_t root, int on, ocw_thread_summary *s) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_thread_follow f = { root, ch, (uint8_t)on };
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    synced(p);
    if (ocw_encode_set_thread_follow(&w, p->w.version, &f) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    for (int i = 0; i < 400; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1; }
        if (t == OCW_MSG_THREAD_SUMMARY && ocw_decode_thread_summary(&r, s) == OCW_OK && s->root_id == root) return 0;
    }
    return -1;
}

static int follow_all(person *p, uint64_t ch, int on) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_channel_thread_follow f = { ch, (uint8_t)on };
    return ocw_encode_set_channel_thread_follow(&w, p->w.version, &f) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

static int mark_read(person *p, uint64_t root) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_mark_thread_read m = { root, 0 };
    return ocw_encode_mark_thread_read(&w, p->w.version, &m) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

static int del(person *p, uint64_t ch, uint64_t mid) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_delete dl = { ch, mid };
    return ocw_encode_delete(&w, p->w.version, &dl) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

static int mute_person(person *p, uint64_t who, int on) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_user_mute m = { who, (uint8_t)on };
    return ocw_encode_set_user_mute(&w, p->w.version, &m) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

static int block_person(person *p, uint64_t who, int on) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_block b = { who, (uint8_t)on };
    return ocw_encode_set_block(&w, p->w.version, &b) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

/* A reply sent to `parent`, the ERROR's reason into `why`: its code, or 0. */
static int reply_refused(person *p, uint64_t ch, uint64_t parent, const char *text, char *why, size_t cap) {
    static uint8_t buf[OCW_MAX_FRAME_SIZE];
    static unsigned tag = 900;
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send_reply r; memset(&r, 0, sizeof r);
    r.channel_id = ch; r.parent_id = parent; tag++;
    r.idem[0] = (uint8_t)tag; r.idem[1] = (uint8_t)(tag >> 8); r.idem[2] = 0x77; r.body = ocw_slice_str(text);
    if (ocw_encode_send_reply(&w, p->w.version, &r) != OCW_OK) return -1;
    synced(p);
    if (ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    for (int i = 0; i < 400; i++) {
        ocw_header h; ocw_rbuf rb;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &rb);
        if (t < 0) return -1;
        if (t == OCW_MSG_SEND_ACK) return 0;
        if (t == OCW_MSG_ERROR) {
            ocw_error e;
            if (ocw_decode_error(&rb, &e) != OCW_OK) return -1;
            snprintf(why, cap, "%.*s", (int)e.message.len, (const char *)e.message.ptr);
            return (int)e.code;
        }
    }
    return -1;
}

/* reply_counts:
 * - A message's reply count, last reply time and repliers update for everyone when a reply is posted or deleted. (All clients)
 * - A reply updates its thread's reply count and repliers. (All clients)
 * - A thread shows its most recent distinct repliers, up to a limit. (All clients)
 * - Deleting a reply updates the thread's repliers; it stays counted, its placeholder kept in the thread. (All clients)
 * - Thread unread counts leave out your own, muted and blocked people's replies. (All clients)
 */
static void test_reply_counts(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.carol, 1, "a question for the room") == 0);
    uint64_t root = root_in(r.f.d, 1);
    ocw_thread_meta m;
    meta_of(&r.alice, root, &m);
    /* Each reply: everyone told the count, when, and who, newest first, distinct, three at most. */
    uint64_t b1 = reply(&r.bob, r.f.d, 1, root, 0, "bob's answer");
    CHECK(b1 && meta_of(&r.alice, root, &m) && m.reply_count == 1 && m.n_repliers == 1 && m.repliers[0] == r.bob.id && m.last_reply_at >= UI_T0);
    CHECK(reply(&r.dave, r.f.d, 1, root, 0, "dave's") && reply(&r.bob, r.f.d, 1, root, 0, "bob again") && reply(&r.alice, r.f.d, 1, root, 0, "alice's"));
    CHECK(meta_of(&r.dave, root, &m) && m.reply_count == 4 && m.n_repliers == 3 &&
          m.repliers[0] == r.alice.id && m.repliers[1] == r.bob.id && m.repliers[2] == r.dave.id);
    uint64_t c1 = reply(&r.carol, r.f.d, 1, root, 0, "carol, answering herself");
    CHECK(c1 && meta_of(&r.bob, root, &m) && m.reply_count == 5 && m.n_repliers == 3 && m.repliers[0] == r.carol.id);
    /* Deleted: the repliers go back; it stays counted, its placeholder in the thread, in both places. */
    meta_of(&r.alice, root, &m);
    CHECK(del(&r.carol, 1, c1) == 0);
    CHECK(meta_of(&r.alice, root, &m) && m.reply_count == 5 && m.repliers[0] == r.alice.id);
    /* carol's unread: alice's, bob's two and dave's -- then muted dave's and blocked bob's left out; never her own. */
    ocw_thread_summary s;
    CHECK(listed_thread(&r.carol, root, &s) && s.unread == 4 && s.reply_count == 5);
    CHECK(reply(&r.carol, r.f.d, 1, root, 0, "carol's second") != 0);
    CHECK(listed_thread(&r.carol, root, &s) && s.unread == 4);
    CHECK(mute_person(&r.carol, r.dave.id, 1) == 0 && listed_thread(&r.carol, root, &s) && s.unread == 3);
    /* A block is for DMs (REQ-386): in a group DM, a blocked person's replies are no unread. */
    uint64_t three[2] = { r.bob.id, r.dave.id };
    ocw_channel_info g;
    CHECK(group_with(&r.carol, three, 2, &g) == 0 && chan_post(&r.dave, g.channel_id, "group root") == 0);
    uint64_t groot = root_in(r.f.d, g.channel_id);
    CHECK(reply(&r.bob, r.f.d, g.channel_id, groot, 0, "bob in the group") != 0 && follow(&r.carol, g.channel_id, groot, 1, &s) == 0);
    CHECK(listed_thread(&r.carol, groot, &s) && s.unread == 1);
    CHECK(block_person(&r.carol, r.bob.id, 1) == 0 && reply(&r.bob, r.f.d, g.channel_id, groot, 0, "bob, blocked") != 0);
    CHECK(listed_thread(&r.carol, groot, &s) && s.unread == 1);
    room_close(&r);
}

/* replying:
 * - A person can reply in a thread, with attachments. (All clients)
 * - A reply can carry everything a channel message can. (All clients)
 * - A thread reply can also be sent to the channel. (All clients)
 * - A person can reply in a thread, optionally also sending to the channel. (All clients)
 * - Thread replies appear in the thread, never in the channel's main scroll. (All clients)
 * - A reply also sent to the channel shows in both places. (All clients)
 * - A reply also sent to the channel raises no second notification. (All clients)
 * - A refused reply is answered "reply rejected". (All clients)
 * - Replying to a reply threads under the first message. (All clients)
 * - Replying needs a live first message and the right to post. (All clients)
 */
static void test_replying(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.alice, 1, "the first message") == 0);
    uint64_t root = root_in(r.f.d, 1);
    frames(&r.dave, OCW_MSG_BROADCAST, NULL, 0, NULL);
    frames(&r.dave, OCW_MSG_THREAD_REPLY, NULL, 0, NULL);
    /* In the thread only: not a channel message. */
    uint64_t only = reply(&r.bob, r.f.d, 1, root, 0, "in the thread");
    CHECK(only && q2(r.f.d, "SELECT also_channel=0 AND parent_id=%llu FROM messages WHERE id=%llu", root, only) == 1);
    CHECK(frames(&r.dave, OCW_MSG_BROADCAST, NULL, 0, NULL) == 0);
    /* Also to the channel: one row, in both places, and one frame to each member. */
    uint64_t both = reply(&r.bob, r.f.d, 1, root, 1, "in both places");
    CHECK(both && q2(r.f.d, "SELECT also_channel=1 AND parent_id=%llu FROM messages WHERE id=%llu", root, both) == 1);
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb;
    CHECK(frames(&r.dave, OCW_MSG_THREAD_REPLY, fr, sizeof fr, &rb) == 1);
    ocw_thread_reply tr;
    CHECK(ocw_decode_thread_reply(&rb, &tr) == OCW_OK && tr.message_id == both && tr.also_channel == 1);
    CHECK(frames(&r.dave, OCW_MSG_BROADCAST, NULL, 0, NULL) == 0);
    /* A reply to a reply goes under the first message. */
    uint64_t deep = reply(&r.dave, r.f.d, 1, only, 0, "to the reply");
    CHECK(deep && q2(r.f.d, "SELECT parent_id=%llu FROM messages WHERE id=%llu", root, deep) == 1);
    /* Everything a message carries: formatting, a mention, a time, a table, a poll's sibling /todo. */
    uint64_t rich = reply(&r.carol, r.f.d, 1, root, 0, "*bold* @bob <time:2026-01-02T10:00Z>\n| a | b |\n|---|---|\n| 1 | 2 |");
    CHECK(rich && q2(r.f.d, "SELECT COUNT(*) FROM mentions WHERE message_id=%llu AND user_id=%llu", rich, r.bob.id) == 1);
    CHECK(reply(&r.carol, r.f.d, 1, root, 0, "/todo Thread chores\n- one\n- two") != 0);
    CHECK(q2(r.f.d, "SELECT COUNT(*) FROM todo_lists t JOIN messages m ON m.id=t.message_id WHERE m.parent_id=%llu AND %llu>0", root, 1) == 1);
    /* With a file. */
    {
        uint64_t att = 0;
        CHECK(upload_as(&r.carol, 1, "notes.txt", "text/plain", "thread notes\n", 13, &att) == 0 && att);
        static uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send_reply sr; memset(&sr, 0, sizeof sr);
        sr.channel_id = 1; sr.parent_id = root; sr.idem[0] = 0x41; sr.idem[1] = 0x42; sr.body = ocw_slice_str("with a file");
        sr.n_attach = 1; sr.attach_ids[0] = att;
        CHECK(ocw_encode_send_reply(&w, r.carol.w.version, &sr) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
        CHECK(q2(r.f.d, "SELECT COUNT(*) FROM attachments a JOIN messages m ON m.id=a.message_id WHERE m.parent_id=%llu AND a.id=%llu", root, att) == 1);
    }
    /* Refused, and said so: a deleted first message; a channel not mine; an archived one. */
    char why[64];
    CHECK(chan_post(&r.alice, 1, "soon gone") == 0);
    uint64_t gone = root_in(r.f.d, 1);
    CHECK(del(&r.alice, 1, gone) == 0);
    CHECK(reply_refused(&r.bob, 1, gone, "too late", why, sizeof why) > 0 && !strcmp(why, "reply rejected"));
    ocw_channel_info priv, old;
    CHECK(ch_create(&r.alice, "inner-circle", 0, &priv) == 0 && chan_post(&r.alice, priv.channel_id, "private root") == 0);
    CHECK(reply_refused(&r.bob, priv.channel_id, root_in(r.f.d, priv.channel_id), "let me in", why, sizeof why) > 0 && !strcmp(why, "reply rejected"));
    CHECK(ch_create(&r.alice, "dusty", 1, &old) == 0 && chan_post(&r.alice, old.channel_id, "old root") == 0);
    uint64_t oldroot = root_in(r.f.d, old.channel_id);
    CHECK(ch_update(&r.alice, old.channel_id, OCW_CHUP_ARCHIVE, "", NULL) == 0);
    CHECK(reply_refused(&r.alice, old.channel_id, oldroot, "after the end", why, sizeof why) == OCW_ERR_CHANNEL_ARCHIVED && !strcmp(why, "reply rejected"));
    room_close(&r);
}

/* following:
 * - A person is in a thread if they wrote its first message or a live reply, followed it, or follow every thread in the conversation. (Server)
 * - Unfollowing a thread outranks every other reason to be in it. (Server)
 * - Deleting your reply takes you out of the thread unless something else keeps you in. (Server)
 * - Each reply tells the recipient whether they are in that thread. (All clients)
 * - A thread tells you whether you are in it. (All clients)
 * - A person can follow or unfollow one thread. (All clients)
 * - Following one thread answers with the thread's summary. (All clients)
 * - Unfollowing removes a thread from the Threads view at once. (All clients)
 * - A person can follow every thread in a conversation. (All clients)
 * - Following every thread changes neither the level nor the mute. (All clients)
 * - Following or reading a thread syncs to all of the person's devices. (All clients)
 */
static void test_following(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.alice, 1, "alice starts it") == 0);
    uint64_t root = root_in(r.f.d, 1);
    ocw_thread_summary s;
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb; ocw_thread_reply tr;
    /* bob replies: alice (the first message's) and bob are in; dave is not. Each is told so with the reply. */
    frames(&r.dave, OCW_MSG_THREAD_REPLY, NULL, 0, NULL);
    frames(&r.alice, OCW_MSG_THREAD_REPLY, NULL, 0, NULL);
    uint64_t b1 = reply(&r.bob, r.f.d, 1, root, 0, "bob joins in");
    CHECK(b1 && frames(&r.alice, OCW_MSG_THREAD_REPLY, fr, sizeof fr, &rb) == 1 && ocw_decode_thread_reply(&rb, &tr) == OCW_OK && tr.participant == 1);
    CHECK(frames(&r.dave, OCW_MSG_THREAD_REPLY, fr, sizeof fr, &rb) == 1 && ocw_decode_thread_reply(&rb, &tr) == OCW_OK && tr.participant == 0);
    CHECK(listed_thread(&r.alice, root, &s) && s.following && listed_thread(&r.bob, root, NULL) && !listed_thread(&r.dave, root, NULL));
    /* Opening it says the same. */
    uint64_t ids[8]; uint8_t part[8]; ocw_thread t;
    CHECK(open_thread(&r.dave, 1, root, ids, part, 8, &t, NULL, 0) == 1 && part[0] == 0);
    /* dave follows: answered with the summary, and in; and his other device hears of it. */
    person d2;
    CHECK(person_in(&d2, r.f.d, "dave") == 0);
    frames(&d2, OCW_MSG_THREAD_SUMMARY, NULL, 0, NULL);
    CHECK(follow(&r.dave, 1, root, 1, &s) == 0 && s.root_id == root && s.following == 1 && s.reply_count == 1);
    CHECK(listed_thread(&r.dave, root, NULL));
    CHECK(frames(&d2, OCW_MSG_THREAD_SUMMARY, fr, sizeof fr, &rb) >= 1);
    /* Reading it on one device: the other's unread falls too. */
    CHECK(reply(&r.bob, r.f.d, 1, root, 0, "more from bob") != 0);
    CHECK(listed_thread(&d2, root, &s) && s.unread == 2);
    CHECK(mark_read(&r.dave, root) == 0 && listed_thread(&d2, root, &s) && s.unread == 0);
    ui_wire_close(&d2.w);
    /* bob unfollows: out, though he replied, and off his Threads view at once. */
    CHECK(follow(&r.bob, 1, root, 0, &s) == 0 && s.following == 0 && !listed_thread(&r.bob, root, NULL));
    /* carol replies, then deletes it: out again; dave deletes nothing and stays (he follows). */
    uint64_t c1 = reply(&r.carol, r.f.d, 1, root, 0, "carol, briefly");
    CHECK(c1 && listed_thread(&r.carol, root, NULL) && del(&r.carol, 1, c1) == 0 && !listed_thread(&r.carol, root, NULL));
    /* Every thread here: carol, at the level and mute she chose, which stay. */
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_notify_pref np = { 1, OCW_NOTIFY_MENTIONS };
        CHECK(ocw_encode_set_notify_pref(&w, r.carol.w.version, &np) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_mute sm = { 1, 1, 0 };
        CHECK(ocw_encode_set_mute(&w, r.carol.w.version, &sm) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
    }
    CHECK(follow_all(&r.carol, 1, 1) == 0 && listed_thread(&r.carol, root, NULL));
    CHECK(q2(r.f.d, "SELECT level=%llu AND muted=1 AND follow_threads=1 FROM notification_prefs WHERE user_id=%llu AND channel_id=1", OCW_NOTIFY_MENTIONS, r.carol.id) == 1);
    /* Her unfollow of this one still outranks it. */
    CHECK(follow(&r.carol, 1, root, 0, &s) == 0 && !listed_thread(&r.carol, root, NULL));
    CHECK(follow_all(&r.carol, 1, 0) == 0);
    room_close(&r);
}

/* opening:
 * - A person can open a thread and see its replies. (All clients)
 * - A person can open and close a thread. (All clients)
 * - Replies show oldest first, without those hidden by a block. (All clients)
 * - A thread that cannot be opened says "thread unavailable". (All clients)
 * - An opened thread shows each reply with its actions, polls and to-do lists, and says when it was cut short. (All clients)
 */
static void test_opening(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.alice, 1, "open me") == 0);
    uint64_t root = root_in(r.f.d, 1);
    uint64_t a = reply(&r.bob, r.f.d, 1, root, 0, "first");
    uint64_t b = reply(&r.dave, r.f.d, 1, root, 0, "/me waves");
    uint64_t c = reply(&r.bob, r.f.d, 1, root, 0, "third");
    CHECK(a && b && c);
    uint64_t ids[8]; ocw_thread t; char why[64];
    CHECK(open_thread(&r.carol, 1, root, ids, NULL, 8, &t, NULL, 0) == 3 && ids[0] == a && ids[1] == b && ids[2] == c && t.count == 3 && !t.truncated);
    CHECK(q2(r.f.d, "SELECT COUNT(*) FROM actions WHERE message_id=%llu AND %llu>0", b, 1) == 1);
    /* In a group DM, carol blocks bob: what he writes after is not in what she is given (REQ-386). */
    uint64_t pair[2] = { r.bob.id, r.dave.id };
    ocw_channel_info g;
    CHECK(group_with(&r.carol, pair, 2, &g) == 0 && chan_post(&r.dave, g.channel_id, "group root") == 0);
    uint64_t groot = root_in(r.f.d, g.channel_id);
    CHECK(reply(&r.bob, r.f.d, g.channel_id, groot, 0, "before the block") != 0);
    CHECK(block_person(&r.carol, r.bob.id, 1) == 0 && reply(&r.bob, r.f.d, g.channel_id, groot, 0, "after the block") != 0);
    CHECK(open_thread(&r.carol, g.channel_id, groot, ids, NULL, 8, &t, NULL, 0) == 1 && open_thread(&r.dave, g.channel_id, groot, ids, NULL, 8, &t, NULL, 0) == 2);
    CHECK(block_person(&r.carol, r.bob.id, 0) == 0);
    /* No such thread, or one she cannot read: "thread unavailable". */
    CHECK(open_thread(&r.carol, 1, 999999, ids, NULL, 8, &t, why, sizeof why) < 0 && !strcmp(why, "thread unavailable"));
    ocw_channel_info priv;
    CHECK(ch_create(&r.alice, "back-room", 0, &priv) == 0 && chan_post(&r.alice, priv.channel_id, "secret root") == 0);
    CHECK(open_thread(&r.carol, priv.channel_id, root_in(r.f.d, priv.channel_id), ids, NULL, 8, &t, why, sizeof why) < 0 && !strcmp(why, "thread unavailable"));
    /* Over the most a thread sends at once (500): cut short, and said so. */
    CHECK(chan_post(&r.alice, 1, "a long one") == 0);
    uint64_t lr = root_in(r.f.d, 1);
    char sql[400];
    snprintf(sql, sizeof sql,
             "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<510) "
             "INSERT INTO messages(channel_id, author_id, body, created_at_ms, parent_id) "
             "SELECT 1, %llu, 'reply '||i, %llu+i, %llu FROM n",
             (unsigned long long)r.bob.id, (unsigned long long)UI_T0, (unsigned long long)lr);
    CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
    static uint64_t many[600];
    CHECK(open_thread(&r.carol, 1, lr, many, NULL, 600, &t, NULL, 0) == 500 && t.truncated == 1);
    room_close(&r);
}

/* threads_list:
 * - A person can list threads, filtered. (All clients)
 * - The threads list shows each thread's channel, author, last reply, reply count, unread state, whether you follow it, and a preview. (All clients)
 * - The Threads view lists every thread you take part in, newest activity first, with reply and unread counts. (All clients)
 * - The Threads view can show unread threads only; a message without replies is not a thread. (All clients)
 * - The Threads view lists up to 100 threads you are in, all or unread. (All clients)
 */
static void test_threads_list(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info side;
    CHECK(ch_create(&r.carol, "side-room", 1, &side) == 0 && ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, side.channel_id, NULL) == 0);
    CHECK(chan_post(&r.carol, 1, "older thread") == 0);
    uint64_t t1 = root_in(r.f.d, 1);
    CHECK(chan_post(&r.carol, side.channel_id, "newer thread in the side room") == 0);
    uint64_t t2 = root_in(r.f.d, side.channel_id);
    CHECK(chan_post(&r.carol, 1, "no replies, so not a thread") == 0);
    CHECK(reply(&r.bob, r.f.d, 1, t1, 0, "on the older") && ui_daemon_clock(r.f.d, 60000) == 0 && reply(&r.bob, r.f.d, side.channel_id, t2, 0, "on the newer"));
    static ocw_thread_summary rows[OCW_MAX_THREADS + 8];
    static char pv[OCW_MAX_THREADS + 8][64];
    int n = threads_of(&r.carol, OCW_THREADF_ALL, rows, pv, OCW_MAX_THREADS + 8);
    CHECK(n == 2 && rows[0].root_id == t2 && rows[1].root_id == t1);                      /* newest activity first */
    CHECK(rows[0].channel_id == side.channel_id && rows[0].root_author == r.carol.id && rows[0].reply_count == 1 &&
          rows[0].unread == 1 && rows[0].following == 1 && rows[0].last_reply_at > rows[1].last_reply_at && !strcmp(pv[0], "newer thread in the side room"));
    CHECK(mark_read(&r.carol, t2) == 0);
    n = threads_of(&r.carol, OCW_THREADF_UNREAD, rows, pv, OCW_MAX_THREADS + 8);
    CHECK(n == 1 && rows[0].root_id == t1);
    /* A hundred at most. */
    for (int i = 0; i < 105; i++) {
        char txt[32]; snprintf(txt, sizeof txt, "root %d", i);
        CHECK(chan_post(&r.carol, 1, txt) == 0);
        uint64_t rt = root_in(r.f.d, 1);
        CHECK(reply(&r.bob, r.f.d, 1, rt, 0, "a reply") != 0);
    }
    CHECK(threads_of(&r.carol, OCW_THREADF_ALL, rows, NULL, OCW_MAX_THREADS + 8) == (int)OCW_MAX_THREADS);
    CHECK(threads_of(&r.carol, OCW_THREADF_UNREAD, rows, NULL, OCW_MAX_THREADS + 8) == (int)OCW_MAX_THREADS);
    room_close(&r);
}

/* ==== The app ======================================================================== */

/* thread_pane_app:
 * - The thread row shows up to three faces, "N replies" and "Last reply <time>"; hovering says "View thread". (Desktop)
 * - Hovering a replier's face shows their name. (Desktop)
 * - The replies row under a message opens its thread. (Desktop)
 * - Double-clicking a message with replies opens its thread. (Desktop)
 * - The menu offers "Reply in thread" or "Open thread"; a reply also in the channel opens its thread. (Desktop)
 * - A person can open and close a thread. (All clients)
 * - The thread pane has a "Thread" header with a jump-to-date button. (Desktop)
 * - The parent shows on top, then "N replies" with who is typing, then replies or "No replies yet: reply below." (Desktop)
 * - The thread pane keeps its own scroll position. (Desktop)
 * - In a thread, the composer has "Also send to channel". (Desktop)
 * - The thread composer offers "Also send to #channel", reset per thread. (Desktop)
 * - "Also send to channel" resets after every send. (Desktop)
 * - A reply also sent to the channel shows "replied to a thread: <first line>", which opens the thread. (Desktop)
 * - "Follow all threads": "Following every thread here." or "No longer following every thread here." (Desktop)
 */
static void test_thread_pane_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.alice, 1, "a quiet one") == 0);
    uint64_t lonely = root_in(r.f.d, 1);
    CHECK(chan_post(&r.alice, 1, "a busy one") == 0);
    uint64_t busy = root_in(r.f.d, 1);
    uint64_t first = reply(&r.bob, r.f.d, 1, busy, 0, "bob says");
    CHECK(first && reply(&r.dave, r.f.d, 1, busy, 0, "dave says") &&
          reply(&r.alice, r.f.d, 1, busy, 0, "alice says") && reply(&r.bob, r.f.d, 1, busy, 0, "bob again"));
    for (int k = 0; k < 30; k++) { char t[32]; snprintf(t, sizeof t, "filler reply %d", k); CHECK(reply(&r.dave, r.f.d, 1, busy, 0, t) != 0); }
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[64], nm[200];
        int l, t, rr, b;
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, busy, 40));
        /* The row: three faces, the count, when; lit with "View thread" under the pointer; a face names its person. */
        snprintf(id, sizeof id, "message.%llu.thread", (unsigned long long)busy);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, "34 replies, last reply 12:00, view thread"));
        CHECK(ui_check(c, "threads", "row", &UI_DEFAULT) == 0);
        CHECK(item_rect(c, id, &l, &t, &rr, &b) && ui_move(c, rr - 40, (t + b) / 2) == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "threads", "row_hover", &UI_DEFAULT) == 0);           /* "View thread" */
        CHECK(ui_move(c, l + 15, (t + b) / 2) == 0 && ui_clock_advance(c, 700) == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "threads", "replier_face", &UI_DEFAULT) == 0);        /* the newest replier's name */
        /* Opened by the row: "Thread", its date button, the parent, the count, the replies; Esc closes it. */
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Thread") && ui_tree_has(c, "thread.jumpdate", NULL, 0) && ui_shows(c, "34 replies"));
        CHECK(ui_check(c, "threads", "pane", &UI_DEFAULT) == 0);
        /* Its own scroll: the pane moved, the channel's scroll as it was. */
        {   /* the first channel message on screen, before and after */
            char *tr0 = ui_tree(c);
            const char *k = tr0 ? strstr(tr0, "\"id\":\"message.") : NULL;
            id[0] = 0;
            if (k) { k += 6; size_t o = 0; while (*k && *k != '"' && o + 1 < sizeof id) id[o++] = *k++; id[o] = 0; }
            free(tr0);
        }
        int ct = 0, cb = 0, cl = 0, cr = 0, ct2 = 0;
        CHECK(id[0] && item_rect(c, id, &cl, &ct, &cr, &cb));
        CHECK(ui_wheel(c, 1000, 400, 5) == 0 && ui_sync(c) == 0);
        CHECK(item_rect(c, id, &cl, &ct2, &cr, &cb) && ct2 == ct);
        CHECK(ui_check(c, "threads", "pane_scrolled", &UI_DEFAULT) == 0);
        /* The thread's composer: "Also send to #general", off; on, sent: in both places, and off again. */
        CHECK_SCREEN(c, ui_tree_has(c, "composer.also_channel", nm, sizeof nm) && strstr(nm, "#general") && strstr(nm, ", off"));
        CHECK(ui_click_id(c, "composer.also_channel") == 0 && ui_click_id(c, "composer") == 0 && ui_text(c, "carol, to both") == 0 &&
              ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
        uint64_t both = (uint64_t)q2(r.f.d, "SELECT MAX(id) FROM messages WHERE author_id=%llu AND also_channel=%llu", r.carol.id, 1);
        CHECK(both != 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer.also_channel", nm, sizeof nm) && strstr(nm, ", off"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0 && !ui_shows(c, "34 replies"));
        /* In the channel: "replied to a thread"; its menu opens the thread. */
        CHECK(lands_soon(c, both, 40));
        CHECK(ui_check(c, "threads", "also_in_channel", &UI_DEFAULT) == 0);      /* "replied to a thread: a busy one" */
        CHECK(msg_menu(c, both) == 0 && ui_tree_has(c, "menu.100", nm, sizeof nm) && !strcmp(nm, "Open thread"));
        CHECK(ui_click_id(c, "menu.100") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "35 replies"));
        /* Also-send set, then another thread: off there. */
        CHECK(ui_click_id(c, "composer.also_channel") == 0 && ui_sync(c) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* A message with none: the menu says "Reply in thread"; the pane, "No replies yet: reply below."; and also-send is off. */
        CHECK(lands_soon(c, lonely, 40) && msg_menu(c, lonely) == 0 && ui_tree_has(c, "menu.100", nm, sizeof nm) && !strcmp(nm, "Reply in thread"));
        CHECK(ui_click_id(c, "menu.100") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "No replies yet: reply below.") && ui_tree_has(c, "composer.also_channel", nm, sizeof nm) && strstr(nm, ", off"));
        /* bob typing in it shows under the count. */
        {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_typing ty = { 1, lonely };
            CHECK(ocw_encode_typing(&w, r.bob.w.version, &ty) == OCW_OK && ui_wire_send(&r.bob.w, buf, w.len) == 0);
        }
        CHECK_SCREEN(c, shows_soon(c, "bob is typing", 20));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* A double-click on a message with replies opens its thread. */
        snprintf(id, sizeof id, "message.%llu", (unsigned long long)busy);
        CHECK(lands_soon(c, busy, 40) && item_rect(c, id, &l, &t, &rr, &b));
        {
            char cmd[128];
            snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"x\":%d,\"y\":%d,\"clicks\":2}", (l + rr) / 2, t + 8);
            CHECK(ui_cmd(c, cmd, NULL, 0) == 0 && ui_sync(c) == 0);
        }
        CHECK_SCREEN(c, ui_shows(c, "35 replies"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* Follow all threads, from the conversation's menu, and back. */
        CHECK(flow_advance(&r.f, 10000, 1000) == 0);
        CHECK(ui_cmd(c, "{\"cmd\":\"click\",\"id\":\"conv.1\",\"button\":\"right\"}", NULL, 0) == 0 && ui_click_id(c, "menu.24") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Following every thread here.", 20));
        CHECK(flow_advance(&r.f, 10000, 1000) == 0);
        CHECK(ui_cmd(c, "{\"cmd\":\"click\",\"id\":\"conv.1\",\"button\":\"right\"}", NULL, 0) == 0 && ui_click_id(c, "menu.24") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "No longer following every thread here.", 20));
    }
    if (c) CHECK(ui_check_end(c, "threads", "thread_pane_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* thread_jump_app:
 * - Opening a thread at a reply scrolls to it and flashes it. (Desktop)
 */
static void test_thread_jump_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    /* A thread begun on 1 January and answered thirty times on the 2nd. */
    CHECK(chan_post(&r.alice, 1, "a long story") == 0);
    uint64_t root = root_in(r.f.d, 1);
    CHECK(ui_daemon_clock(r.f.d, 86400000) == 0);
    uint64_t first = reply(&r.bob, r.f.d, 1, root, 0, "the first answer");
    CHECK(first != 0);
    for (int k = 0; k < 30; k++) { char t[32]; snprintf(t, sizeof t, "answer %d", k); CHECK(reply(&r.dave, r.f.d, 1, root, 0, t) != 0); }
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[64], rid[48];
        snprintf(id, sizeof id, "message.%llu.thread", (unsigned long long)root);
        snprintf(rid, sizeof rid, "reply.%llu", (unsigned long long)first);
        CHECK(ui_clock_advance(c, 86400000) == 0);                                /* the app's day is the 2nd too */
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, root, 40) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK(!ui_tree_has(c, rid, NULL, 0));                                     /* at the newest; the first far above */
        CHECK(ui_click_id(c, "thread.jumpdate") == 0 && ui_sync(c) == 0 && (ui_tree_has(c, "jumpcal.day.20260102", NULL, 0) || ui_click_id(c, "menu.45") == 0) &&
              ui_click_id(c, "jumpcal.day.20260102") == 0 && ui_click_id(c, "modal.button.jump") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 6; k++) { ui_sync(c); ui_sync(c); ui_clock_advance(c, 50); }
        CHECK_SCREEN(c, ui_tree_has(c, rid, NULL, 0));
        CHECK(ui_check(c, "threads", "opened_at_reply", &UI_DEFAULT) == 0);       /* the first answer in view, lit */
    }
    room_close(&r);
}

/* threads_view_app:
 * - Threads reads "Threads — Conversations you are part of, wherever they are." (Desktop)
 * - "All threads" or "Unreads only". (Desktop)
 * - Empty states: "No unread replies" or "You are not in any threads yet". (Desktop)
 * - Cards show the place, last reply time, first author, preview, "N replies" and a "N new" pill, up to 32. (Desktop)
 * - Each thread has "Turn off replies" and "Mark as read". (Desktop)
 * - A card's menu turns off replies or marks the thread read. (Desktop)
 * - Opening a thread marks it read and opens it beside its channel. (Desktop)
 * - The Threads view's Unread toggle asks the server again. (Desktop)
 * - Threads remembers its unread filter. (Desktop)
 */
static void test_threads_view_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[64], nm[300];
        /* Nothing yet. */
        CHECK(ui_click_id(c, "shelf.threads") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Threads") && ui_shows(c, "Conversations you are part of, wherever they are.") &&
                        ui_shows(c, "You are not in any threads yet") && ui_tree_has(c, "threads.unreadonly", nm, sizeof nm) && !strcmp(nm, "All threads"));
        CHECK(ui_click_id(c, "threads.unreadonly") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "No unread replies") && ui_tree_has(c, "threads.unreadonly", nm, sizeof nm) && !strcmp(nm, "Unreads only"));
        CHECK(ui_click_id(c, "threads.unreadonly") == 0 && ui_sync(c) == 0);
        /* Forty threads of carol's, two replies each: thirty-two cards, newest first, each read as it shows. */
        uint64_t roots[40];
        for (int k = 0; k < 40; k++) {
            char txt[48]; snprintf(txt, sizeof txt, "carol's topic %d", k);
            CHECK(chan_post(&r.carol, 1, txt) == 0);
            roots[k] = root_in(r.f.d, 1);
            CHECK(reply(&r.bob, r.f.d, 1, roots[k], 0, "bob answers") && reply(&r.dave, r.f.d, 1, roots[k], 0, "dave too"));
        }
        /* The unread toggle asks again, and the list comes. */
        CHECK(ui_click_id(c, "threads.unreadonly") == 0 && ui_sync(c) == 0 && ui_click_id(c, "threads.unreadonly") == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "thread.card.%llu", (unsigned long long)roots[39]);
        CHECK_SCREEN(c, shows_soon(c, "carol's topic 39", 20) && ui_tree_has(c, id, nm, sizeof nm) &&
                        !strcmp(nm, "#general, carol: carol's topic 39, 2 replies, 2 new"));
        int cards = 0;
        for (int k = 0; k < 40; k++) { snprintf(id, sizeof id, "thread.card.%llu", (unsigned long long)roots[k]); cards += ui_tree_has(c, id, NULL, 0); }
        for (int k = 0; cards < 32 && k < 12; k++) { ui_wheel(c, 600, 400, -5); ui_sync(c);
            cards = 0; for (int j = 0; j < 40; j++) { snprintf(id, sizeof id, "thread.card.%llu", (unsigned long long)roots[j]); cards += ui_tree_has(c, id, NULL, 0); } }
        snprintf(id, sizeof id, "thread.card.%llu", (unsigned long long)roots[0]);
        CHECK(!ui_tree_has(c, id, NULL, 0));                                      /* the oldest eight are past the thirty-two */
        for (int k = 0; k < 12; k++) { ui_wheel(c, 600, 400, 5); ui_sync(c); }
        CHECK(ui_check(c, "threads", "cards", &UI_DEFAULT) == 0);                 /* place, when, author, preview, count, pill */
        /* A card's menu: Mark as read; Turn off replies takes it away. */
        snprintf(id, sizeof id, "thread.card.%llu.menu", (unsigned long long)roots[39]);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "menu.700", nm, sizeof nm) && !strcmp(nm, "Turn off replies") &&
              ui_tree_has(c, "menu.701", NULL, 0));
        CHECK(ui_click_id(c, "menu.701") == 0 && ui_sync(c) == 0);
        CHECK(q2(r.f.d, "SELECT COUNT(*) FROM thread_reads WHERE user_id=%llu AND root_id=%llu", r.carol.id, roots[39]) == 1);
        snprintf(id, sizeof id, "thread.card.%llu.menu", (unsigned long long)roots[38]);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0 && ui_click_id(c, "menu.700") == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "thread.card.%llu", (unsigned long long)roots[38]);
        CHECK_SCREEN(c, gone_soon(c, "carol's topic 38", 20) && !ui_tree_has(c, id, NULL, 0));
        /* Unreads only, remembered across a visit elsewhere: 39 is read, 37 is not. */
        CHECK(ui_click_id(c, "threads.unreadonly") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "rail.home") == 0 && ui_sync(c) == 0 && ui_click_id(c, "shelf.threads") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "threads.unreadonly", nm, sizeof nm) && !strcmp(nm, "Unreads only") && !ui_shows(c, "carol's topic 39,") &&
                        shows_soon(c, "carol's topic 37", 20));
        /* Opening one: beside #general, and read. */
        snprintf(id, sizeof id, "thread.card.%llu", (unsigned long long)roots[37]);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer", nm, sizeof nm) && ui_shows(c, "2 replies") && ui_tree_has(c, "conv.1", NULL, 0));
        CHECK(ui_check(c, "threads", "opened_beside", &UI_DEFAULT) == 0);
        CHECK(q2(r.f.d, "SELECT COUNT(*) FROM thread_reads WHERE user_id=%llu AND root_id=%llu", r.carol.id, roots[37]) == 1);
    }
    room_close(&r);
}

int run_threads_tests(void) {
    printf("threads: reply counts, replying, following, opening, the Threads view\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(reply_counts);
    FLOW(replying);
    FLOW(following);
    FLOW(opening);
    FLOW(threads_list);
    FLOW(thread_pane_app);
    FLOW(thread_jump_app);
    FLOW(threads_view_app);
    return failures;
}
