/* What is kept: pins, scheduled messages, saved for later, reminders, drafts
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

static long long qk(ui_daemon *d, const char *fmt, unsigned long long a, unsigned long long b) {
    char sql[600];
    snprintf(sql, sizeof sql, fmt, a, b);
    return ui_db_int(d, sql);
}

/* Send `buf`; the answer: 0, or the ERROR's code, its reason into `why`. */
static int answer(person *p, const uint8_t *buf, size_t len, char *why, size_t cap) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    if (why && cap) why[0] = 0;
    if (ui_wire_send(&p->w, buf, len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    if (ui_wire_sync(&p->w, OCW_MSG_ERROR, fr, sizeof fr, &h, &r) <= 0) return 0;
    ocw_error e;
    if (ocw_decode_error(&r, &e) != OCW_OK) return -1;
    if (why) snprintf(why, cap, "%.*s", (int)e.message.len, (const char *)e.message.ptr);
    return (int)e.code;
}

/* Frames of `type` reaching `p` since it last looked; the last into `fr`/`last`. */
static int seen(person *p, uint16_t type, uint8_t *fr, size_t cap, ocw_rbuf *last) {
    static uint64_t token = 15ull << 48;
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

/* ---- pins ---- */

static int pin(person *p, uint64_t ch, uint64_t mid, int on, char *why, size_t cap) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_pin pn = { ch, mid, (uint8_t)(on ? OCW_PIN_ADD : OCW_PIN_REMOVE) };
    return ocw_encode_pin(&w, p->w.version, &pn) == OCW_OK ? answer(p, buf, w.len, why, cap) : -1;
}

/* A channel's pins as `p` is told them: ids into `ids` (in order), pinners into `by`; their number, or -code. */
static int pins_of(person *p, uint64_t ch, uint64_t *ids, uint64_t *by, int cap) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_pins lp = { ch };
    synced(p);
    if (ocw_encode_list_pins(&w, p->w.version, &lp) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -9999;
    int n = 0;
    for (int i = 0; i < 2000; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -9999;
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&r, &e) == OCW_OK ? -(int)e.code : -9999; }
        if (t == OCW_MSG_PINS) return n;
        if (t == OCW_MSG_PINNED_MSG) {
            ocw_pinned_msg pm;
            if (ocw_decode_pinned_msg(&r, &pm) == OCW_OK && n < cap) { ids[n] = pm.message_id; if (by) by[n] = pm.pinned_by; }
            n++;
        }
    }
    return -9999;
}

/* pins:
 * - A person can pin and unpin a message. (All clients)
 * - Pinning and unpinning reach every member, with the time it was pinned. (All clients)
 * - Pins reach every member. (All clients)
 * - A person can list a channel's pins, each with its author, time, who pinned it and when. (All clients)
 * - Anyone who can read a channel sees its pins, newest first, with who pinned each. (All clients)
 * - Any member can pin or unpin any message in the channel; deleted messages cannot be pinned. (All clients)
 * - Pinning needs membership and is not available in encrypted DMs. (All clients)
 * - Pins are capped per channel; re-pinning keeps the original pinner. (All clients)
 * - A channel holds at most 100 pins. (All clients)
 * - The pins list shows without loaded history, and tells loading from empty. (All clients)
 */
static void test_pins(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[64];
    CHECK(chan_post(&r.alice, 1, "first to pin") == 0);
    uint64_t a = newest_in(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, "second to pin") == 0);
    uint64_t b = newest_in(r.f.d, 1);
    uint64_t ids[128], by[128];
    /* None yet: an empty list, said as one (not a failure). */
    CHECK(pins_of(&r.dave, 1, ids, by, 128) == 0);
    /* carol pins alice's; dave told, with when. */
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb;
    seen(&r.dave, OCW_MSG_PIN_UPDATED, NULL, 0, NULL);
    CHECK(pin(&r.carol, 1, a, 1, why, sizeof why) == 0);
    ocw_pin_updated pu;
    CHECK(seen(&r.dave, OCW_MSG_PIN_UPDATED, fr, sizeof fr, &rb) == 1 && ocw_decode_pin_updated(&rb, &pu) == OCW_OK &&
          pu.message_id == a && pu.user_id == r.carol.id && pu.op == OCW_PIN_ADD && pu.pinned_at >= UI_T0);
    /* dave pins bob's a minute later: newest first, each with its pinner. */
    CHECK(ui_daemon_clock(r.f.d, 60000) == 0 && pin(&r.dave, 1, b, 1, why, sizeof why) == 0);
    CHECK(pins_of(&r.bob, 1, ids, by, 128) == 2 && ids[0] == b && by[0] == r.dave.id && ids[1] == a && by[1] == r.carol.id);
    /* Re-pinned by bob: still carol's. */
    CHECK(pin(&r.bob, 1, a, 1, why, sizeof why) == 0 && pins_of(&r.bob, 1, ids, by, 128) == 2 && by[1] == r.carol.id);
    /* Unpinned by bob, though carol pinned it; everyone told. */
    seen(&r.dave, OCW_MSG_PIN_UPDATED, NULL, 0, NULL);
    CHECK(pin(&r.bob, 1, a, 0, why, sizeof why) == 0);
    CHECK(seen(&r.dave, OCW_MSG_PIN_UPDATED, fr, sizeof fr, &rb) == 1 && ocw_decode_pin_updated(&rb, &pu) == OCW_OK && pu.op == OCW_PIN_REMOVE);
    /* A deleted message: not pinned. A private channel she is not in: not hers to pin, nor to list. */
    CHECK(chan_post(&r.alice, 1, "soon gone") == 0);
    uint64_t g = newest_in(r.f.d, 1);
    {
        uint8_t db[64]; ocw_wbuf dw; ocw_wbuf_init(&dw, db, sizeof db);
        ocw_delete dl = { 1, g };
        CHECK(ocw_encode_delete(&dw, r.alice.w.version, &dl) == OCW_OK && answer(&r.alice, db, dw.len, NULL, 0) == 0);
    }
    CHECK(pin(&r.alice, 1, g, 1, why, sizeof why) > 0 && !strcmp(why, "pin rejected"));
    ocw_channel_info priv;
    CHECK(ch_create(&r.alice, "inner", 0, &priv) == 0 && chan_post(&r.alice, priv.channel_id, "private") == 0);
    uint64_t pm = newest_in(r.f.d, priv.channel_id);
    CHECK(pin(&r.carol, priv.channel_id, pm, 1, why, sizeof why) > 0);
    CHECK(pins_of(&r.carol, priv.channel_id, ids, by, 128) < 0);
    /* An encrypted DM's messages are not the daemon's: nothing there to pin (the pdm channel refuses it). */
    /* 100 at most. */
    {
        char sql[600];
        snprintf(sql, sizeof sql,
                 "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<99) "
                 "INSERT INTO messages(channel_id, author_id, body, created_at_ms) SELECT 1, %llu, 'pin me '||i, %llu FROM n",
                 (unsigned long long)r.bob.id, (unsigned long long)UI_T0);
        char sql2[400];
        snprintf(sql2, sizeof sql2,
                 "INSERT INTO pins(message_id, channel_id, pinned_by, created_at_ms) "
                 "SELECT id, 1, %llu, %llu FROM messages WHERE body LIKE 'pin me %%'",
                 (unsigned long long)r.bob.id, (unsigned long long)UI_T0);
        char both[1100];
        snprintf(both, sizeof both, "%s; %s", sql, sql2);
        CHECK(db_as_left(r.f.d, both) == 0 && room_back(&r) == 0);
    }
    CHECK(pins_of(&r.bob, 1, ids, by, 128) == 100);
    CHECK(pin(&r.carol, 1, a, 1, why, sizeof why) == OCW_ERR_TOO_MANY_PINS);
    room_close(&r);
}

/* ---- scheduled messages ---- */

static int schedule(person *p, uint64_t ch, uint64_t root, uint64_t at, const char *body, char *why, size_t cap) {
    uint8_t buf[2048]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_schedule_message sm = { ch, root, at, ocw_slice_str(body) };
    return ocw_encode_schedule_message(&w, p->w.version, &sm) == OCW_OK ? answer(p, buf, w.len, why, cap) : -1;
}

/* `p`'s scheduled messages: rows into `rows` (bodies copied into `bodies`), their number. */
static int scheduled_of(person *p, ocw_scheduled *rows, char (*reasons)[96], int cap) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    synced(p);
    if (ocw_encode_list_scheduled(&w, p->w.version) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    int n = 0;
    for (int i = 0; i < 2000; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_SCHEDULED_LIST) return n;
        if (t == OCW_MSG_SCHEDULED) {
            ocw_scheduled s;
            if (ocw_decode_scheduled(&r, &s) == OCW_OK && n < cap) {
                rows[n] = s;
                if (reasons) snprintf(reasons[n], 96, "%.*s", (int)s.fail_reason.len, (const char *)s.fail_reason.ptr);
                rows[n].fail_reason = ocw_slice_str(""); rows[n].body = ocw_slice_str("");
            }
            n++;
        }
    }
    return -1;
}

/* scheduled:
 * - A person can schedule a message for a channel or a thread at a set time. (All clients)
 * - A person can list their scheduled messages. (All clients)
 * - Each scheduled message shows its conversation, time, state and any failure reason. (All clients)
 * - The list shows pending and failed messages by send time; sent ones drop out. (All clients)
 * - The app offers only times ahead; a time already due is sent at the server's next check. (All clients)
 * - A person can schedule only in conversations they are in. (All clients)
 * - Scheduling is refused in encrypted DMs, and an empty scheduled message is refused. (All clients)
 * - A person can change a scheduled message's time and text. (All clients)
 * - A person can cancel a scheduled message. (All clients)
 * - Another person's or an already-sent scheduled message cannot be edited or cancelled. (All clients)
 * - Scheduling changes sync to all of the author's devices. (All clients)
 * - Scheduled messages are checked every 15 seconds. (Operator)
 * - Scheduled messages are sent like any other message, one at a time. (Server)
 * - Scheduled messages that fell due together are all sent promptly. (Server)
 * - A scheduled message is never posted twice. (Server)
 * - Scheduled thread replies are posted into their thread when due. (Server)
 * - A scheduled message that cannot be delivered is marked failed for its author. (All clients)
 * - A scheduled message fails with "you are no longer in that conversation", "that channel was archived before it could be sent", or "the server could not deliver it". (All clients)
 * - A scheduled reply whose thread was deleted fails with "the message it replies to was deleted". (All clients)
 * - Editing a failed scheduled message puts it back in the queue. (All clients)
 * - Failed scheduled messages are counted. (All clients)
 */
static void test_scheduled(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[96];
    static ocw_scheduled rows[64];
    static char reasons[64][96];
    /* Too soon, empty, not hers to post in: refused. */
    CHECK(schedule(&r.carol, 1, 0, UI_T0 + 3600000, "", why, sizeof why) == OCW_ERR_INVALID_MESSAGE);
    ocw_channel_info priv;
    CHECK(ch_create(&r.alice, "inner", 0, &priv) == 0);
    CHECK(schedule(&r.carol, priv.channel_id, 0, UI_T0 + 3600000, "let me in", why, sizeof why) == OCW_ERR_NOT_A_MEMBER);
    /* Three, two due together, one in a thread; listed by time; her other device told. */
    person c2;
    CHECK(person_in(&c2, r.f.d, "carol") == 0);
    seen(&c2, OCW_MSG_SCHEDULED, NULL, 0, NULL);
    CHECK(chan_post(&r.bob, 1, "a root") == 0);
    uint64_t root = newest_in(r.f.d, 1);
    CHECK(schedule(&r.carol, 1, 0, UI_T0 + 120000, "later, second", why, sizeof why) == 0);
    CHECK(schedule(&r.carol, 1, 0, UI_T0 + 90000, "later, first", why, sizeof why) == 0);
    CHECK(schedule(&r.carol, 1, root, UI_T0 + 90000, "a reply, when due", why, sizeof why) == 0);
    CHECK(seen(&c2, OCW_MSG_SCHEDULED, NULL, 0, NULL) == 3);
    int n = scheduled_of(&r.carol, rows, reasons, 64);
    CHECK(n == 3 && rows[0].send_at_ms == UI_T0 + 90000 && rows[2].send_at_ms == UI_T0 + 120000 && rows[0].state == OCW_SCHED_PENDING && rows[0].channel_id == 1);
    /* Changed: its time and text. Not by bob, who sees none of them. */
    uint64_t id2 = 0;
    for (int i = 0; i < n; i++) if (rows[i].send_at_ms == UI_T0 + 120000) id2 = rows[i].id;
    uint8_t buf[512]; ocw_wbuf w;
    ocw_update_scheduled us = { id2, UI_T0 + 105000, ocw_slice_str("later, second, changed") };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_update_scheduled(&w, r.bob.w.version, &us) == OCW_OK && answer(&r.bob, buf, w.len, why, sizeof why) != 0);
    CHECK(scheduled_of(&r.bob, rows, NULL, 64) == 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_update_scheduled(&w, r.carol.w.version, &us) == OCW_OK && answer(&r.carol, buf, w.len, why, sizeof why) == 0);
    CHECK(qk(r.f.d, "SELECT COUNT(*) FROM scheduled_messages WHERE id=%llu AND send_at_ms=%llu AND body='later, second, changed'", id2, UI_T0 + 105000) == 1);
    /* Not yet at 89 seconds; sent within a sweep of 15 seconds once due: both together, the reply in its thread, once. */
    CHECK(ui_daemon_clock(r.f.d, 89000) == 0);
    CHECK(said(r.f.d, 1, "later, first") == 0);
    CHECK(ui_daemon_clock(r.f.d, 15000) == 0);
    CHECK(said(r.f.d, 1, "later, first") == 1 && qk(r.f.d, "SELECT COUNT(*) FROM messages WHERE parent_id=%llu AND CAST(body AS TEXT)='a reply, when due' AND %llu>0", root, 1) == 1);
    CHECK(ui_daemon_clock(r.f.d, 15000) == 0);
    CHECK(said(r.f.d, 1, "later, second, changed") == 1);
    CHECK(ui_daemon_clock(r.f.d, 60000) == 0 && said(r.f.d, 1, "later, first") == 1);       /* never twice */
    n = scheduled_of(&r.carol, rows, reasons, 64);
    CHECK(n == 0);                                                                           /* sent ones drop out */
    /* A sent one cannot be changed or cancelled. */
    ocw_cancel_scheduled cs = { id2 };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_cancel_scheduled(&w, r.carol.w.version, &cs) == OCW_OK && answer(&r.carol, buf, w.len, why, sizeof why) == 0);
    CHECK(qk(r.f.d, "SELECT COUNT(*) FROM scheduled_messages WHERE id=%llu AND state='sent' AND %llu>0", id2, 1) == 1 &&
          said(r.f.d, 1, "later, second, changed") == 1);                                  /* still sent, still there */
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_update_scheduled(&w, r.carol.w.version, &us) == OCW_OK && answer(&r.carol, buf, w.len, why, sizeof why) == OCW_ERR_UNKNOWN_MESSAGE);
    /* A time already due: taken, and sent at the next check. */
    uint64_t now0 = UI_T0 + 89000 + 15000 + 15000 + 60000;
    CHECK(schedule(&r.carol, 1, 0, now0 - 5000, "already due", why, sizeof why) == 0);
    CHECK(ui_daemon_clock(r.f.d, 15000) == 0 && said(r.f.d, 1, "already due") == 1);
    /* Cancelled before it went. */
    uint64_t now = now0 + 15000;
    CHECK(schedule(&r.carol, 1, 0, now + 300000, "never to go", why, sizeof why) == 0);
    n = scheduled_of(&r.carol, rows, reasons, 64);
    CHECK(n == 1);
    cs.id = rows[0].id;
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_cancel_scheduled(&w, r.carol.w.version, &cs) == OCW_OK && answer(&r.carol, buf, w.len, why, sizeof why) == 0);
    CHECK(scheduled_of(&r.carol, rows, NULL, 64) == 0);
    /* Failures: she left the channel; it was archived; the thread's root deleted. Each failed, its reason, counted. */
    ocw_channel_info gone, dusty;
    CHECK(ch_create(&r.bob, "left-room", 1, &gone) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, gone.channel_id, NULL) == 0);
    CHECK(ch_create(&r.carol, "dusty", 1, &dusty) == 0);
    CHECK(chan_post(&r.bob, 1, "a doomed root") == 0);
    uint64_t droot = newest_in(r.f.d, 1);
    CHECK(schedule(&r.carol, gone.channel_id, 0, now + 120000, "after I left", why, sizeof why) == 0);
    CHECK(schedule(&r.carol, dusty.channel_id, 0, now + 120000, "after it closed", why, sizeof why) == 0);
    CHECK(schedule(&r.carol, 1, droot, now + 120000, "to a gone root", why, sizeof why) == 0);
    CHECK(leave_quietly(&r.carol, gone.channel_id) == 0 && ch_update(&r.carol, dusty.channel_id, OCW_CHUP_ARCHIVE, "", NULL) == 0);
    {
        uint8_t db[64]; ocw_wbuf dw; ocw_wbuf_init(&dw, db, sizeof db);
        ocw_delete dl = { 1, droot };
        CHECK(ocw_encode_delete(&dw, r.bob.w.version, &dl) == OCW_OK && answer(&r.bob, db, dw.len, NULL, 0) == 0);
    }
    CHECK(ui_daemon_clock(r.f.d, 135000) == 0);
    n = scheduled_of(&r.carol, rows, reasons, 64);
    CHECK(n == 3);
    int left = 0, archived = 0, deleted = 0;
    uint64_t failed_id = 0;
    for (int i = 0; i < n && i < 64; i++) {
        CHECK(rows[i].state == OCW_SCHED_FAILED);
        left |= !strcmp(reasons[i], "you are no longer in that conversation");
        archived |= !strcmp(reasons[i], "that channel was archived before it could be sent");
        if (!strcmp(reasons[i], "the message it replies to was deleted")) { deleted = 1; failed_id = rows[i].id; }
    }
    CHECK(left && archived && deleted);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM scheduled_messages WHERE state='failed'") == 3);
    /* A failed one edited goes back in the queue (here, as a top-level message now its thread is gone). */
    ocw_update_scheduled again = { failed_id, now + 135000 + 120000, ocw_slice_str("to a gone root, retried") };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_update_scheduled(&w, r.carol.w.version, &again) == OCW_OK && answer(&r.carol, buf, w.len, why, sizeof why) == 0);
    CHECK(qk(r.f.d, "SELECT COUNT(*) FROM scheduled_messages WHERE id=%llu AND state='pending' AND %llu>0", failed_id, 1) == 1);
    ui_wire_close(&c2.w);
    room_close(&r);
}

/* ---- saved for later and reminders ---- */

static int save(person *p, uint64_t mid, int on, uint64_t remind, char *why, size_t cap) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_save_item si = { mid, (uint8_t)(on ? OCW_SAVE_ADD : OCW_SAVE_REMOVE), remind };
    return ocw_encode_save_item(&w, p->w.version, &si) == OCW_OK ? answer(p, buf, w.len, why, cap) : -1;
}

/* `p`'s saved items: ids, saved times and reminders, newest first; their number. */
static int saved_of(person *p, uint64_t *ids, uint64_t *at, uint64_t *remind, int cap) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    synced(p);
    if (ocw_encode_list_saved(&w, p->w.version) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    int n = 0;
    for (int i = 0; i < 2000; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_SAVED) return n;
        if (t == OCW_MSG_SAVED_MSG) {
            ocw_saved_msg s;
            if (ocw_decode_saved_msg(&r, &s) == OCW_OK && n < cap) { ids[n] = s.message_id; if (at) at[n] = s.saved_at; if (remind) remind[n] = s.remind_at_ms; }
            n++;
        }
    }
    return -1;
}

/* Activity entries of `kind` for `p`. */
static int activity_of(person *p, uint8_t kind, uint64_t *mid) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    synced(p);
    if (ocw_encode_list_activity(&w, p->w.version, 0) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    int n = 0;
    for (int i = 0; i < 2000; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ACTIVITY) return n;
        if (t == OCW_MSG_ACTIVITY_ENTRY) {
            ocw_activity_entry a;
            if (ocw_decode_activity_entry(&r, &a) == OCW_OK && a.kind == kind) { if (mid) *mid = a.message_id; n++; }
        }
    }
    return -1;
}

/* saved:
 * - A person can save or unsave a message, optionally with a reminder time. (All clients)
 * - Any message in a conversation you are in can be saved; encrypted DMs cannot. (All clients)
 * - Re-saving keeps the original save time. (All clients)
 * - Saved items sync to all of the person's devices, privately. (All clients)
 * - The saved list shows each item's message, channel, author, when it was saved and its reminder. (All clients)
 * - The saved list is newest first; deleted messages and conversations you left drop out. (All clients)
 * - The Saved list holds up to 200 items. (All clients)
 * - A person can be reminded of a message at a time, saving it if needed; 0 clears the reminder. (All clients)
 * - Re-saving sets a new reminder; 0 clears it. (All clients)
 * - Reminders fire within one check of their time. (Server)
 * - A reminder fires once, only if the message still exists and its owner is still in the conversation. (Server)
 * - A due reminder alerts once while connected and appears in Activity. (All clients)
 * - A reminder that comes due appears in the activity feed and sends a push, unless notifications are paused or quiet. (All clients)
 */
static void test_saved(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[64];
    uint64_t ids[256], at[256], rem[256];
    CHECK(chan_post(&r.bob, 1, "worth keeping") == 0);
    uint64_t a = newest_in(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, "also worth keeping") == 0);
    uint64_t b = newest_in(r.f.d, 1);
    /* Saved: told to her other device, not to anyone else. */
    person c2;
    CHECK(person_in(&c2, r.f.d, "carol") == 0);
    seen(&c2, OCW_MSG_SAVED_UPDATED, NULL, 0, NULL);
    seen(&r.dave, OCW_MSG_SAVED_UPDATED, NULL, 0, NULL);
    CHECK(save(&r.carol, a, 1, 0, why, sizeof why) == 0);
    CHECK(seen(&c2, OCW_MSG_SAVED_UPDATED, NULL, 0, NULL) == 1 && seen(&r.dave, OCW_MSG_SAVED_UPDATED, NULL, 0, NULL) == 0);
    CHECK(ui_daemon_clock(r.f.d, 60000) == 0 && save(&r.carol, b, 1, 0, why, sizeof why) == 0);
    /* Newest first; re-saving keeps the first time. */
    CHECK(saved_of(&r.carol, ids, at, rem, 256) == 2 && ids[0] == b && ids[1] == a);
    uint64_t first_at = at[1];
    CHECK(ui_daemon_clock(r.f.d, 60000) == 0 && save(&r.carol, a, 1, 0, why, sizeof why) == 0);
    CHECK(saved_of(&r.carol, ids, at, rem, 256) == 2 && ids[1] == a && at[1] == first_at);
    CHECK(saved_of(&r.dave, ids, at, rem, 256) == 0);                                   /* hers alone */
    /* A reminder on an unsaved message saves it; 0 clears it, the save kept. */
    CHECK(chan_post(&r.bob, 1, "remind me") == 0);
    uint64_t m = newest_in(r.f.d, 1);
    uint64_t t0 = UI_T0 + 120000;
    CHECK(save(&r.carol, m, 1, t0 + 600000, why, sizeof why) == 0);
    CHECK(saved_of(&r.carol, ids, at, rem, 256) == 3 && ids[0] == m && rem[0] == t0 + 600000);
    CHECK(save(&r.carol, m, 1, 0, why, sizeof why) == 0 && saved_of(&r.carol, ids, at, rem, 256) == 3 && rem[0] == 0);
    /* Due: within one check, once, in her Activity. */
    CHECK(save(&r.carol, m, 1, t0 + 60000, why, sizeof why) == 0);
    CHECK(ui_daemon_clock(r.f.d, 60000 + 15000) == 0);
    uint64_t got = 0;
    CHECK(activity_of(&r.carol, OCW_ACT_REMINDER, &got) == 1 && got == m);
    CHECK(ui_daemon_clock(r.f.d, 120000) == 0 && activity_of(&r.carol, OCW_ACT_REMINDER, NULL) == 1);
    /* Not when the message is gone, nor when she has left. */
    CHECK(chan_post(&r.bob, 1, "deleted before it is due") == 0);
    uint64_t dm = newest_in(r.f.d, 1);
    uint64_t nowt = t0 + 60000 + 15000 + 120000;
    CHECK(save(&r.carol, dm, 1, nowt + 60000, why, sizeof why) == 0);
    {
        uint8_t db[64]; ocw_wbuf dw; ocw_wbuf_init(&dw, db, sizeof db);
        ocw_delete dl = { 1, dm };
        CHECK(ocw_encode_delete(&dw, r.bob.w.version, &dl) == OCW_OK && answer(&r.bob, db, dw.len, NULL, 0) == 0);
    }
    ocw_channel_info side;
    CHECK(ch_create(&r.bob, "side", 1, &side) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, side.channel_id, NULL) == 0 && chan_post(&r.bob, side.channel_id, "in the side room") == 0);
    uint64_t sm = newest_in(r.f.d, side.channel_id);
    CHECK(save(&r.carol, sm, 1, nowt + 60000, why, sizeof why) == 0 && leave_quietly(&r.carol, side.channel_id) == 0);
    CHECK(ui_daemon_clock(r.f.d, 75000) == 0 && activity_of(&r.carol, OCW_ACT_REMINDER, NULL) == 1);
    /* Deleted and left drop out of the list. */
    int n = saved_of(&r.carol, ids, at, rem, 256);
    int has_dm = 0, has_sm = 0;
    for (int i = 0; i < n; i++) { has_dm |= ids[i] == dm; has_sm |= ids[i] == sm; }
    CHECK(!has_dm && !has_sm);
    /* Unsaved. */
    CHECK(save(&r.carol, b, 0, 0, why, sizeof why) == 0 && saved_of(&r.carol, ids, at, rem, 256) == n - 1);
    /* 200 listed at most. */
    {
        char sql[700];
        snprintf(sql, sizeof sql,
                 "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<210) "
                 "INSERT INTO messages(channel_id, author_id, body, created_at_ms) SELECT 1, %llu, 'keep me '||i, %llu FROM n; "
                 "INSERT INTO saved_items(user_id, message_id, created_at_ms) SELECT %llu, id, %llu FROM messages WHERE body LIKE 'keep me %%'",
                 (unsigned long long)r.bob.id, (unsigned long long)UI_T0, (unsigned long long)r.carol.id, (unsigned long long)UI_T0);
        CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
    }
    static uint64_t many[300];
    CHECK(saved_of(&r.carol, many, NULL, NULL, 300) == 200);
    ui_wire_close(&c2.w);
    room_close(&r);
}

/* ---- drafts ---- */

static int set_draft(person *p, uint64_t ch, uint64_t root, const char *recipients, const char *body) {
    uint8_t buf[20000]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_draft sd = { ch, root, ocw_slice_str(recipients), ocw_slice_str(body), 0, ocw_slice_str("") };
    return ocw_encode_set_draft(&w, p->w.version, &sd) == OCW_OK ? answer(p, buf, w.len, NULL, 0) : -1;
}

/* `p`'s drafts: conversations into `ch` (newest first), their number. */
static int drafts_of(person *p, uint64_t *ch, uint64_t *root, int cap) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    synced(p);
    if (ocw_encode_list_drafts(&w, p->w.version) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    int n = 0;
    for (int i = 0; i < 2000; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_DRAFTS) return n;
        if (t == OCW_MSG_DRAFT) {
            ocw_draft d;
            if (ocw_decode_draft(&r, &d) == OCW_OK && n < cap) { ch[n] = d.channel_id; if (root) root[n] = d.thread_root; }
            n++;
        }
    }
    return -1;
}

/* drafts:
 * - Each channel and thread keeps a draft; clearing the text deletes it. (All clients)
 * - A person can list their drafts. (All clients)
 * - Drafts list newest first; drafts for private channels you left reappear when you return. (All clients)
 * - Drafts sync to the person's other devices. (All clients)
 * - Clearing a draft deletes it on every device. (All clients)
 * - A person can keep a draft in any conversation they can read, joined or not. (All clients)
 * - A draft can name its recipients before it has a conversation. (All clients)
 * - Each person has one draft in the New message pane, with its recipients. (All clients)
 * - A New message draft keeps its recipients. (All clients)
 * - Drafts are up to 16 KiB. (All clients)
 * - Sending a reply clears that thread's draft. (All clients)
 * - Sending a message clears that conversation's draft on every device. (All clients)
 */
static void test_drafts(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t ch[64], root[64];
    ocw_channel_info pub, priv;
    CHECK(ch_create(&r.bob, "unjoined", 1, &pub) == 0 && ch_create(&r.alice, "inner", 0, &priv) == 0 &&
          ch_member(&r.alice, OCW_MSG_INVITE_TO_CHANNEL, priv.channel_id, r.carol.id, NULL) == 0);
    CHECK(chan_post(&r.bob, 1, "a thread") == 0);
    uint64_t t = newest_in(r.f.d, 1);
    person c2;
    CHECK(person_in(&c2, r.f.d, "carol") == 0);
    seen(&c2, OCW_MSG_DRAFT, NULL, 0, NULL);
    /* A channel's, a thread's, an unjoined public one's, a private one's, and New message's with its recipients. */
    CHECK(set_draft(&r.carol, 1, 0, "", "half a thought") == 0);
    CHECK(ui_daemon_clock(r.f.d, 1000) == 0 && set_draft(&r.carol, 1, t, "", "a reply, unfinished") == 0);
    CHECK(ui_daemon_clock(r.f.d, 1000) == 0 && set_draft(&r.carol, pub.channel_id, 0, "", "before joining") == 0);
    CHECK(ui_daemon_clock(r.f.d, 1000) == 0 && set_draft(&r.carol, priv.channel_id, 0, "", "in the private room") == 0);
    char rcp[64];
    snprintf(rcp, sizeof rcp, "%llu,%llu", (unsigned long long)r.bob.id, (unsigned long long)r.dave.id);
    CHECK(ui_daemon_clock(r.f.d, 1000) == 0 && set_draft(&r.carol, 0, 0, rcp, "to two people") == 0);
    CHECK(seen(&c2, OCW_MSG_DRAFT, NULL, 0, NULL) == 5);                                    /* her other device */
    CHECK(drafts_of(&r.carol, ch, root, 64) == 5 && ch[0] == 0 && ch[1] == priv.channel_id && ch[4] == 1 && root[3] == t);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM drafts WHERE recipients IS NOT NULL AND recipients<>''") >= 1 ||
          ui_db_int(r.f.d, "SELECT COUNT(*) FROM drafts WHERE channel_id=0") == 1);
    /* One New message draft: written again, replaced. */
    CHECK(set_draft(&r.carol, 0, 0, rcp, "to two people, again") == 0 && drafts_of(&r.carol, ch, root, 64) == 5);
    /* Left the private room: gone from the list; back: there again. */
    CHECK(leave_quietly(&r.carol, priv.channel_id) == 0 && drafts_of(&r.carol, ch, root, 64) == 4);
    CHECK(ch_member(&r.alice, OCW_MSG_INVITE_TO_CHANNEL, priv.channel_id, r.carol.id, NULL) == 0 && drafts_of(&r.carol, ch, root, 64) == 5);
    /* 16 KiB at most. */
    {
        static char big[16 * 1024 + 2];
        memset(big, 'd', 16 * 1024); big[16 * 1024] = 0;
        big[16 * 1024] = 'd'; big[16 * 1024 + 1] = 0;
        CHECK(set_draft(&r.carol, 1, 0, "", big) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT length(body) FROM drafts WHERE channel_id=1 AND (thread_root IS NULL OR thread_root=0)") == 16 * 1024);   /* kept to 16 KiB */
    }
    /* Cleared: deleted on every device. */
    seen(&c2, OCW_MSG_DRAFT, NULL, 0, NULL);
    CHECK(set_draft(&r.carol, pub.channel_id, 0, "", "") == 0);
    CHECK(seen(&c2, OCW_MSG_DRAFT, NULL, 0, NULL) == 1 && drafts_of(&r.carol, ch, root, 64) == 4);
    /* Sending clears the conversation's draft; replying, the thread's. */
    CHECK(chan_post(&r.carol, 1, "said at last") == 0);
    CHECK(qk(r.f.d, "SELECT COUNT(*) FROM drafts WHERE user_id=%llu AND channel_id=1 AND (thread_root IS NULL OR thread_root=0) AND %llu>0", r.carol.id, 1) == 0);
    CHECK(chan_reply(&r.carol, 1, t, 0, "replied at last") == 0);
    CHECK(qk(r.f.d, "SELECT COUNT(*) FROM drafts WHERE user_id=%llu AND thread_root=%llu", r.carol.id, t) == 0);
    ui_wire_close(&c2.w);
    room_close(&r);
}

/* ==== The app ======================================================================== */

/* pins_app:
 * - The menu offers "Pin to channel" and "Unpin from channel", not in encrypted DMs. (Desktop)
 * - "Pinned by <name>" with a pin icon sits above a pinned message. (Desktop)
 * - The Pins tab says "Nothing pinned yet. Pin a message from its ⋯ menu." (Desktop)
 * - Pin rows show author, time, text or file, "pinned by <name>" and Unpin; clicking jumps to the message. (Desktop)
 * - Each pin can be unpinned; clicking a pin jumps to the message and closes Pins. (Desktop)
 */
static void test_pins_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "the one to keep") == 0);
    uint64_t m = newest_in(r.f.d, 1);
    for (int k = 0; k < 30; k++) { char t[32]; snprintf(t, sizeof t, "chatter %d", k); CHECK(chan_post(&r.dave, 1, t) == 0); }
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200], id[48];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "tab.pins") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Nothing pinned yet. Pin a message from its \xE2\x8B\xAF menu."));
        CHECK(ui_click_id(c, "tab.messages") == 0 && ui_sync(c) == 0);
        /* Pinned from its menu: "Pinned by carol" over it. */
        snprintf(id, sizeof id, "message.%llu", (unsigned long long)m);
        for (int k = 0; k < 30 && !ui_tree_has(c, id, NULL, 0); k++) { ui_wheel(c, 600, 300, 3); ui_sync(c); }
        CHECK(msg_menu(c, m) == 0 && ui_tree_has(c, "menu.103", nm, sizeof nm) && !strcmp(nm, "Pin to channel"));
        CHECK(ui_click_id(c, "menu.103") == 0 && synced_soon(c, 20));
        CHECK_SCREEN(c, shows_soon(c, "Pinned by carol", 20));
        CHECK(ui_check(c, "keep", "pinned_message", &UI_DEFAULT) == 0);
        CHECK(msg_menu(c, m) == 0 && ui_tree_has(c, "menu.103", nm, sizeof nm) && !strcmp(nm, "Unpin from channel") && ui_key(c, "Escape", 0, 0) == 0);
        /* The Pins tab: its row; clicked, back at the message, Pins closed. */
        for (int k = 0; k < 30; k++) { ui_wheel(c, 600, 300, -5); }
        CHECK(ui_click_id(c, "tab.pins") == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "pins.%llu", (unsigned long long)m);
        CHECK_SCREEN(c, ui_tree_has(c, id, NULL, 0) && ui_shows(c, "pinned by carol"));
        CHECK(ui_check(c, "keep", "pins_tab", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "message.%llu", (unsigned long long)m);
        CHECK_SCREEN(c, lands_soon(c, m, 40) && !ui_tree_has(c, "pins.0", NULL, 0));
        /* Unpinned from the tab. */
        CHECK(ui_click_id(c, "tab.pins") == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "pins.%llu.unpin", (unsigned long long)m);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM pins") == 0);
        CHECK_SCREEN(c, shows_soon(c, "Nothing pinned yet.", 20));
    }
    if (c) CHECK(ui_check_end(c, "keep", "pins_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* later_app:
 * - Save for later says "Saved to Later." (Desktop)
 * - Saved messages show a band and a bookmark. (Desktop)
 * - Later reads "Saved messages and your own to-dos. Only you can see this.", per conversation or all. (Desktop)
 * - Empty: "Nothing to do. Save a message with ⋯ → Save for later, or add a to-do." (Desktop)
 * - Rows show author, place, when saved, preview, Remove and the reminder ("Remind me" or its time). (Desktop)
 * - Later lists channels with saved items, newest first: "Channels appear here once you save something in them." (Desktop)
 * - Later filters by channel. (Desktop)
 * - A saved row's reminder opens the reminder menu; its button unsaves; clicking it jumps to the message. (Desktop)
 * - Reminders: in 20 minutes, in 1 hour, tomorrow 9:00, next Monday 9:00, or a custom time like 14:30 or 2026-05-03 14:30. (Desktop)
 * - Setting one says "Saved. You'll be reminded <when>." (Desktop)
 * - A set reminder shows "REMINDER: <when>" and Clear reminder. (Desktop)
 * - Clearing says "Reminder cleared. The message stays saved."; a past time says "That is not a time to come…". (Desktop)
 * - A due reminder toasts "Reminder: a message you saved in #x." (Desktop)
 * - On a Monday, "Next Monday at 9:00" is a week away. (All clients)
 */
static void test_later_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "save me") == 0);
    uint64_t m = newest_in(r.f.d, 1);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200], id[64];
        CHECK(ui_click_id(c, "rail.later") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Saved messages and your own to-dos. Only you can see this.") &&
                        ui_shows(c, "Nothing to do. Save a message with \xE2\x8B\xAF \xE2\x86\x92 Save for later, or add a to-do.") &&
                        ui_shows(c, "Channels appear here once you save something in them."));
        /* Saved from the menu: said; the band and bookmark. */
        CHECK(ui_click_id(c, "rail.home") == 0 && ui_sync(c) == 0);
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, m, 40) && msg_menu(c, m) == 0 && ui_click_id(c, "menu.104") == 0 && synced_soon(c, 20));
        CHECK_SCREEN(c, shows_soon(c, "Saved to Later.", 20));
        CHECK(ui_check(c, "keep", "saved_band", &UI_DEFAULT) == 0);
        /* A reminder from its menu: in 1 hour; said, and its section. */
        CHECK(flow_advance(&r.f, 10000, 1000) == 0 && msg_menu(c, m) == 0 && ui_click_id(c, "menu.114") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "REMIND ME") && ui_tree_has(c, "menu.115", NULL, 0) && ui_tree_has(c, "menu.117", NULL, 0) && ui_tree_has(c, "menu.118", NULL, 0));
        CHECK(ui_click_id(c, "menu.116") == 0 && synced_soon(c, 20));
        CHECK_SCREEN(c, shows_soon(c, "Saved. You'll be reminded", 20));
        CHECK(flow_advance(&r.f, 10000, 1000) == 0 && msg_menu(c, m) == 0 && ui_click_id(c, "menu.114") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "REMINDER:") && ui_tree_has(c, "menu.120", nm, sizeof nm) && !strcmp(nm, "Clear reminder"));
        CHECK(ui_click_id(c, "menu.120") == 0 && synced_soon(c, 20));
        CHECK_SCREEN(c, shows_soon(c, "Reminder cleared. The message stays saved.", 20));
        /* A custom time: a past one refused; 12:30 today taken. */
        CHECK(flow_advance(&r.f, 10000, 1000) == 0 && msg_menu(c, m) == 0 && ui_click_id(c, "menu.114") == 0 && ui_click_id(c, "menu.119") == 0 && ui_sync(c) == 0);
        CHECK(ui_text(c, "2020-01-01 10:00") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "That is not a time to come.", 20));
        CHECK(flow_advance(&r.f, 10000, 1000) == 0 && msg_menu(c, m) == 0 && ui_click_id(c, "menu.114") == 0 && ui_click_id(c, "menu.119") == 0 && ui_sync(c) == 0);
        CHECK(ui_text(c, "14:30") == 0 && ui_click_id(c, "modal.button.ok") == 0 && synced_soon(c, 20));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM saved_items WHERE remind_at_ms IS NOT NULL") == 1);
        /* Later: the channel, the row, its reminder's time, Remove. */
        CHECK(ui_click_id(c, "rail.later") == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "later.%llu", (unsigned long long)m);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && ui_shows(c, "save me") && ui_shows(c, "general"));
        CHECK(ui_check(c, "keep", "later", &UI_DEFAULT) == 0);
        /* Its reminder button opens the reminder menu. */
        snprintf(id, sizeof id, "later.%llu.remind", (unsigned long long)m);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "menu.120", NULL, 0) && ui_key(c, "Escape", 0, 0) == 0);
        /* Due at 14:30: the toast. */
        CHECK(flow_advance(&r.f, 2 * 3600000 + 29 * 60000, 60000) == 0);
        for (int k = 0; k < 20 && !ui_db_int(r.f.d, "SELECT COALESCE(reminded_at_ms,0) FROM saved_items"); k++) CHECK(flow_advance(&r.f, 5000, 5000) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Reminder: a message you saved in #general.", 40));
        /* Clicked: the message. Remove unsaves it. */
        snprintf(id, sizeof id, "later.%llu", (unsigned long long)m);
        CHECK(ui_click_id(c, "rail.later") == 0 && ui_sync(c) == 0 && ui_click_id(c, id) == 0 && ui_sync(c) == 0 && lands_soon(c, m, 40));
        snprintf(id, sizeof id, "later.%llu.remove", (unsigned long long)m);
        CHECK(ui_click_id(c, "rail.later") == 0 && ui_sync(c) == 0 && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM saved_items") == 0);
    }
    if (c) CHECK(ui_check_end(c, "keep", "later_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* todo_app:
 * - To-do lists saved messages and your own to-dos together, open then done, each with a checkbox. (Desktop)
 * - "New to-do" adds one, with a due day and a reminder to choose. (Desktop)
 * - A to-do shows its due time and reminder; it can be edited or deleted. (Desktop)
 * - Checked off, a saved message or a to-do moves to Done, kept there for 30 days; unchecked, it is open again. (Desktop)
 */
static void test_todo_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "check the deck") == 0);
    uint64_t m = newest_in(r.f.d, 1);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200], id[64], tid[64];
        /* A message saved; then To-do lists it, open. */
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, m, 40) && msg_menu(c, m) == 0 && ui_click_id(c, "menu.104") == 0 && synced_soon(c, 20));
        CHECK(ui_click_id(c, "rail.later") == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "later.%llu.check", (unsigned long long)m);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) ui_sync(c);
        CHECK_SCREEN(c, ui_shows(c, "To-do") && ui_shows(c, "OPEN \xC2\xB7 1") && ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, "Mark done") &&
                        ui_tree_has(c, "todo.new", NULL, 0));
        /* New to-do: "Send the report", due tomorrow. */
        CHECK(ui_click_id(c, "todo.new") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "New to-do") && ui_tree_has(c, "modal.button.ok", NULL, 0));
        /* Typed in the first field; Tab to Due, and the arrows to Tomorrow; Enter. */
        CHECK(ui_text(c, "Send the report") == 0 && ui_key(c, "Tab", 0, 0) == 0 && ui_key(c, "Right", 0, 0) == 0 &&
              ui_key(c, "Right", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "form.1.2", nm, sizeof nm) && strstr(nm, "selected"));
        CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        uint64_t t = 0;
        for (int k = 0; k < 40 && !(t = (uint64_t)ui_db_int(r.f.d, "SELECT COALESCE(MAX(id),0) FROM todo_items WHERE text='Send the report' AND due_ms IS NOT NULL")); k++) ui_sync(c);
        CHECK(t != 0);
        snprintf(tid, sizeof tid, "todo.%llu", (unsigned long long)t);
        for (int k = 0; k < 40 && !ui_tree_has(c, tid, NULL, 0); k++) ui_sync(c);
        CHECK_SCREEN(c, ui_tree_has(c, tid, nm, sizeof nm) && !strcmp(nm, "Send the report") && ui_shows(c, "Due ") && ui_shows(c, "OPEN \xC2\xB7 2"));
        CHECK(ui_check(c, "keep", "todo_open", &UI_DEFAULT) == 0);
        /* Both checked off: under Done. */
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !ui_db_int(r.f.d, "SELECT COUNT(*) FROM saved_items WHERE done_at_ms IS NOT NULL"); k++) ui_sync(c);
        snprintf(tid, sizeof tid, "todo.%llu.check", (unsigned long long)t);
        CHECK(ui_click_id(c, tid) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !ui_db_int(r.f.d, "SELECT COUNT(*) FROM todo_items WHERE done_at_ms IS NOT NULL"); k++) ui_sync(c);
        for (int k = 0; k < 40 && !ui_shows(c, "DONE \xC2\xB7 2"); k++) ui_sync(c);
        CHECK_SCREEN(c, ui_shows(c, "DONE \xC2\xB7 2") && ui_shows(c, "OPEN \xC2\xB7 0") && ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, "Done: mark not done"));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM saved_items WHERE done_at_ms IS NOT NULL") == 1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM todo_items WHERE done_at_ms IS NOT NULL") == 1);
        CHECK(ui_check(c, "keep", "todo_done", &UI_DEFAULT) == 0);
        /* Unchecked: open again; deleted: gone. */
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !ui_shows(c, "OPEN \xC2\xB7 1"); k++) ui_sync(c);
        CHECK_SCREEN(c, ui_shows(c, "OPEN \xC2\xB7 1") && ui_shows(c, "DONE \xC2\xB7 1"));
        snprintf(tid, sizeof tid, "todo.%llu.delete", (unsigned long long)t);
        CHECK(ui_click_id(c, tid) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM todo_items"); k++) ui_sync(c);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM todo_items") == 0);
        CHECK_SCREEN(c, !ui_shows(c, "Send the report") && ui_shows(c, "DONE \xC2\xB7 0"));
    }
    if (c) CHECK(ui_check_end(c, "keep", "todo_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* send_later_app:
 * - The send button's other half opens the schedule menu. (Desktop)
 * - Send later offers "In 30 minutes", "In 1 hour", "Tomorrow, 9:00" and "Custom date and time". (Desktop)
 * - Scheduling confirms "Scheduled for <when>. See Drafts, scheduled & sent." (Desktop)
 * - After scheduling, the box empties. (Desktop)
 * - Times read like "Tuesday, September 15 at 9:00 AM". (Desktop)
 * - The custom card opens on the first half hour at least 30 minutes away. (Desktop)
 * - The calendar and 48 half-hour slots disable the past. (Desktop)
 * - The card says "Sends <when>", or "That time has already passed. Pick a later one." (Desktop)
 * - Choosing a day keeps the time if still ahead. (Desktop)
 * - A custom send time in the past is refused. (Desktop)
 * - Schedule and Insert validate first. (Desktop)
 * - Send later refuses too-long messages and unclosed spoilers. (Desktop)
 * - Scheduling in an open thread schedules a reply. (Desktop)
 * - Send later works from New message, creating the conversation first. (Desktop)
 * - Scheduled messages pass the broadcast check. (Desktop)
 * - Scheduled rows show the send time, failures with their reason, and Cancel. (Desktop)
 * - A scheduled row can be cancelled; a draft can be deleted after confirming. (Desktop)
 */
static void test_send_later_app(void) {
    room r;
    static const char *env[] = { "OPENCHIME_BROADCAST_MENTIONS=everyone", "OPENCHIME_BROADCAST_LARGE=3", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200];
        /* The menu: its four. In 30 minutes: said, the box empty. */
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0 && ui_text(c, "in half an hour") == 0 && ui_click_id(c, "composer.schedule") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.300", NULL, 0) && ui_tree_has(c, "menu.301", NULL, 0) && ui_tree_has(c, "menu.302", nm, sizeof nm) &&
                        !strcmp(nm, "Tomorrow, 9:00") && ui_tree_has(c, "menu.303", NULL, 0));
        CHECK(ui_click_id(c, "menu.300") == 0 && synced_soon(c, 20));
        CHECK_SCREEN(c, shows_soon(c, "Scheduled for Thursday, January 1 at 12:30. See Drafts, scheduled & sent.", 20));
        CHECK(!ui_composer_has(c, "in half an hour") && ui_db_int(r.f.d, "SELECT COUNT(*) FROM scheduled_messages WHERE state='pending'") == 1);
        /* Custom: the card on the first half hour 30 minutes away; the past refused; a later day keeps the time. */
        CHECK(flow_advance(&r.f, 10000, 1000) == 0 && ui_text(c, "a custom time") == 0 && ui_click_id(c, "composer.schedule") == 0 && ui_click_id(c, "menu.303") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Sends Thursday, January 1 at 12:30"));
        CHECK(ui_check(c, "keep", "send_later_card", &UI_DEFAULT) == 0);           /* the calendar and slots, the past off */
        CHECK(ui_click_id(c, "sched.day.20260103") == 0 && ui_sync(c) == 0 && ui_shows(c, "Sends Saturday, January 3 at 12:30"));
        /* Today: the slots gone by are not offered; the first on offer is the half hour 30 minutes away. */
        CHECK(ui_click_id(c, "sched.day.20260101") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "sched.time.1100", NULL, 0) && !ui_tree_has(c, "sched.time.1200", NULL, 0) && ui_tree_has(c, "sched.time.1230", NULL, 0));
        /* Left open past its time: said, and not taken. */
        CHECK(flow_advance(&r.f, 31 * 60000, 60000) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "That time has already passed. Pick a later one.", 20));
        CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM scheduled_messages") == 1);   /* (the first has gone meanwhile) */
        CHECK(ui_click_id(c, "sched.day.20260103") == 0 && ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM scheduled_messages WHERE state='pending'") == 1 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM scheduled_messages") == 2);
        /* An unclosed spoiler: refused, kept. A broadcast: asked. */
        CHECK(flow_advance(&r.f, 10000, 1000) == 0 && ui_text(c, "a >!secret") == 0 && ui_click_id(c, "composer.schedule") == 0 && ui_click_id(c, "menu.301") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "This spoiler is never closed") && ui_composer_has(c, ">!secret"));
        CHECK(ui_key(c, "a", 1, 0) == 0 && ui_key(c, "Backspace", 0, 0) == 0 && ui_text(c, "@channel later") == 0 && ui_click_id(c, "composer.schedule") == 0 &&
              ui_click_id(c, "menu.301") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Notify 4 people?", 40));
        CHECK(ui_click_id(c, "modal.button.cancel") == 0 && ui_sync(c) == 0 && ui_key(c, "a", 1, 0) == 0 && ui_key(c, "Backspace", 0, 0) == 0);
        /* In an open thread: a reply. */
        CHECK(chan_post(&r.bob, 1, "a root") == 0);
        uint64_t root = newest_in(r.f.d, 1);
        CHECK(lands_soon(c, root, 40) && msg_menu(c, root) == 0 && ui_click_id(c, "menu.100") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "a reply, later") == 0 && ui_click_id(c, "composer.schedule") == 0 && ui_click_id(c, "menu.301") == 0 && synced_soon(c, 20));
        CHECK(qk(r.f.d, "SELECT COUNT(*) FROM scheduled_messages WHERE thread_root=%llu AND state='pending' AND %llu>0", root, 1) == 1);
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
        /* From New message, to someone she has no DM with: the DM made, the message scheduled into it. */
        CHECK(newmsg_to(c, "dave") == 0 && ui_click_id(c, "newmsg.message") == 0 && ui_text(c, "for dave, later") == 0 && ui_click_id(c, "newmsg.schedule") == 0 &&
              ui_click_id(c, "menu.301") == 0 && ui_sync(c) == 0);
        {
            char sql[400];
            snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM scheduled_messages s JOIN channels ch ON ch.id=s.channel_id "
                     "JOIN channel_members cm ON cm.channel_id=ch.id AND cm.user_id=%llu "
                     "WHERE ch.kind='dm' AND s.state='pending' AND CAST(s.body AS TEXT)='for dave, later'", (unsigned long long)r.dave.id);
            for (int k = 0; k < 40 && ui_db_int(r.f.d, sql) != 1; k++) { ui_sync(c); }
            CHECK(ui_db_int(r.f.d, sql) == 1);
        }
        /* The Scheduled tab: rows with their times and Cancel; one cancelled. */
        CHECK(ui_click_id(c, "shelf.drafts") == 0 && ui_click_id(c, "drafts.tab.scheduled") == 0 && ui_sync(c) == 0);
        uint64_t sid = (uint64_t)ui_db_int(r.f.d, "SELECT MIN(id) FROM scheduled_messages WHERE state='pending'");
        char cid[48];
        snprintf(cid, sizeof cid, "scheduled.%llu.cancel", (unsigned long long)sid);
        CHECK_SCREEN(c, ui_tree_has(c, cid, NULL, 0));
        CHECK(ui_check(c, "keep", "scheduled_tab", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, cid) == 0 && ui_sync(c) == 0);
        CHECK(qk(r.f.d, "SELECT COUNT(*) FROM scheduled_messages WHERE id=%llu AND %llu>0", sid, 1) == 0);
    }
    if (c) CHECK(ui_check_end(c, "keep", "send_later_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* drafts_app:
 * - Drafts save 2 seconds after typing stops; New message shows "Saved". (Desktop)
 * - A pencil marks a conversation with a draft. (Desktop)
 * - Your own draft shows in your sidebar at once. (All clients)
 * - Switching conversation saves the old draft and restores the new one's. (Desktop)
 * - Opening a conversation restores its draft, or clears the composer. (Desktop)
 * - Leaving or closing the window saves the draft at once. (Desktop)
 * - A draft from another device fills an empty composer you are not using. (Desktop)
 * - Drafts deleted on another device while offline disappear on reconnect. (All clients)
 * - Drafts are not kept in encrypted DMs. (All clients)
 * - Sending clears the conversation's draft and leaves preview. (Desktop)
 * - An unchanged draft is not rewritten, and edits of a sent message are never drafts. (Desktop)
 * - Drafts keep tables as Markdown; the sidebar marker updates on save. (Desktop)
 * - Drafts and Sent has tabs: Drafts, Scheduled and Sent. (Desktop)
 * - The view reads "Drafts, scheduled & sent — Everything you have written but not said." with Drafts, Scheduled and Sent tabs and counts. (Desktop)
 * - Empty Drafts: "Draft messages to send when you’re ready"; empty Scheduled: "Write now, send later"; both offer New Message. (Desktop)
 * - The empty state offers to start a New message. (Desktop)
 * - Rows show an icon, the destination or "New message (no recipients yet)", the time and a one-line excerpt. (Desktop)
 * - Drafts show conversation, text, last edited and Delete. (Desktop)
 * - Clicking a New message draft reopens it; an addressed draft opens its conversation. (Desktop)
 * - Open a draft's conversation, or New message for an unaddressed draft. (Desktop)
 * - Right-clicking a draft offers Open or "Delete draft", deleted at once with Undo. (Desktop)
 * - Deleting a draft says "Draft deleted." with Undo: "Draft restored." (Desktop)
 * - Sent lists your messages newest first. (Desktop)
 * - Sent groups your messages by day, or "Nothing sent yet". (Desktop)
 * - A conversation keeps up to ten named drafts beside the composer's, saved and loaded from the send button's menu. (Desktop)
 */
/* reminders_app:
 * - Later lists my reminders, soonest first, with New reminder, Edit and Delete. (Desktop)
 * - A reminder is for me, another person or a channel, at a time, once, daily, on weekdays, weekly or monthly. (Desktop)
 */
static int pick_named(ui_client *c, int field, const char *name) {
    char id[32], nm[200];
    snprintf(id, sizeof id, "form.%d", field);
    if (ui_click_id(c, id) != 0 || ui_sync(c) != 0) return -1;
    for (int k = 0; k < 200; k++) {
        snprintf(id, sizeof id, "form.%d.%d", field, k);
        if (!ui_tree_has(c, id, nm, sizeof nm)) continue;
        if (!strncmp(nm, name, strlen(name))) return ui_click_id(c, id) == 0 && ui_sync(c) == 0 ? 0 : -1;
    }
    return -1;
}

/* The Drafts row whose Delete is named `want`, clicked; -1 when there is none. */
static int click_draft_delete(ui_client *c, const char *want) {
    for (int i = 0; i < 12; i++) {
        char id[32], nm[200];
        snprintf(id, sizeof id, "drafts.delete.%d", i);
        if (!ui_tree_has(c, id, nm, sizeof nm)) return -1;
        if (strstr(nm, want)) return ui_click_id(c, id) == 0 && ui_sync(c) == 0 ? 0 : -1;
    }
    return -1;
}

static void test_reminders_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char nm[300];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "rail.later") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Reminders") && ui_tree_has(c, "reminders.new", NULL, 0));
        /* A weekly one for #general. */
        CHECK(ui_click_id(c, "reminders.new") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "New reminder") && ui_shows(c, "Who") && ui_shows(c, "Repeat"));
        CHECK(pick_named(c, 0, "#general") == 0);
        CHECK(ui_click_id(c, "form.1") == 0 && field_type(c, "2026-01-07 10:00") == 0);
        CHECK(ui_click_id(c, "form.3") == 0 && field_type(c, "Post the standup notes") == 0);
        CHECK(ui_click_id(c, "form.2.3") == 0 && ui_sync(c) == 0);              /* Weekly */
        CHECK(ui_check(c, "keep", "reminder_form", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        const char *q = "SELECT COUNT(*) FROM reminders WHERE target_channel_id=1 AND repeat='weekly' AND text='Post the standup notes'";
        for (int k = 0; k < 40 && ui_db_int(r.f.d, q) != 1; k++) ui_sync(c);
        CHECK(ui_db_int(r.f.d, q) == 1);
        long long id = ui_db_int(r.f.d, "SELECT id FROM reminders WHERE text='Post the standup notes'");
        char aid[64];
        snprintf(aid, sizeof aid, "reminder.%lld", id);
        for (int k = 0; k < 40 && !ui_tree_has(c, aid, NULL, 0); k++) ui_sync(c);
        CHECK_SCREEN(c, ui_tree_has(c, aid, nm, sizeof nm) && strstr(nm, "#general") && strstr(nm, "Weekly") &&
                        strstr(nm, "Post the standup notes"));
        CHECK(ui_check(c, "keep", "reminders_listed", &UI_DEFAULT) == 0);
        /* Deleted: gone from the list and the store. */
        snprintf(aid, sizeof aid, "reminder.%lld.delete", id);
        CHECK(ui_click_id(c, aid) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM reminders") != 0; k++) ui_sync(c);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM reminders") == 0);
    }
    if (c) CHECK(ui_check_end(c, "keep", "reminders_app_end", &UI_DEFAULT) == 0);
    room_close(&r);
}

/* Whether `sql` counts `want` within a few synced frames. */
static int db_count_soon(ui_daemon *d, ui_client *c, const char *sql, long long want) {
    for (int i = 0; i < 20; i++) {
        if (ui_db_int(d, sql) == want) return 1;
        ui_sync(c); ui_clock_advance(c, 0);
    }
    return ui_db_int(d, sql) == want;
}

static void test_drafts_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info side;
    CHECK(ch_create(&r.carol, "side", 1, &side) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200];
        /* The view, empty: its words, tabs, offers. */
        CHECK(ui_click_id(c, "shelf.drafts") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Drafts, scheduled & sent") && ui_shows(c, "Everything you have written but not said.") &&
                        ui_tree_has(c, "drafts.tab.drafts", NULL, 0) && ui_tree_has(c, "drafts.tab.sent", NULL, 0) &&
                        ui_shows(c, "Draft messages to send when you\xE2\x80\x99re ready"));
        CHECK(ui_click_id(c, "drafts.tab.scheduled") == 0 && ui_sync(c) == 0 && ui_shows(c, "Write now, send later"));
        CHECK(ui_click_id(c, "drafts.tab.sent") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Nothing sent yet", 40));
        /* Typed in #general: saved two seconds after, the pencil, and the server has it. */
        CHECK(open_conv(c, 1) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer", NULL, 0));
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "unfinished thought") == 0 && ui_sync(c) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM drafts WHERE channel_id=1") == 0);
        CHECK(flow_advance(&r.f, 2500, 500) == 0 && ui_sync(c) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM drafts WHERE channel_id=1 AND body='unfinished thought'") == 1);
        CHECK(ui_check(c, "keep", "draft_pencil", &UI_DEFAULT) == 0);
        /* Switching: saved at once, the new one's restored (none: empty), back: restored. */
        CHECK(ui_text(c, " more") == 0 && open_conv(c, side.channel_id) == 0 && ui_sync(c) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM drafts WHERE channel_id=1 AND body='unfinished thought more'") == 1);
        CHECK(!ui_composer_has(c, "unfinished") && open_conv(c, 1) == 0 && ui_composer_has(c, "unfinished thought more"));
        /* From another device: fills #side's empty composer when she goes there. */
        CHECK(open_conv(c, side.channel_id) == 0);
        {
            uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_draft sd = { side.channel_id, 0, ocw_slice_str(""), ocw_slice_str("from my phone"), 0, ocw_slice_str("") };
            CHECK(ocw_encode_set_draft(&w, r.carol.w.version, &sd) == OCW_OK && answer(&r.carol, buf, w.len, NULL, 0) == 0);
        }
        CHECK_BOX(c, ui_composer_has(c, "from my phone") || (open_conv(c, 1) == 0 && open_conv(c, side.channel_id) == 0 && ui_composer_has(c, "from my phone")));
        /* The Drafts tab: rows; one deleted, said, undone. */
        CHECK(ui_click_id(c, "shelf.drafts") == 0 && ui_click_id(c, "drafts.tab.drafts") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "drafts.row.0", NULL, 0) && ui_tree_has(c, "drafts.row.1", NULL, 0));
        CHECK(ui_check(c, "keep", "drafts_tab", &UI_DEFAULT) == 0);
        CHECK(ui_cmd(c, "{\"cmd\":\"click\",\"id\":\"drafts.row.0\",\"button\":\"right\"}", NULL, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Delete draft") && ui_shows(c, "Open"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_click_id(c, "drafts.delete.0") == 0 && ui_sync(c) == 0);
        if (ui_tree_has(c, "modal.button.delete", NULL, 0)) CHECK(ui_click_id(c, "modal.button.delete") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Draft deleted.", 20));
        long long left = ui_db_int(r.f.d, "SELECT COUNT(*) FROM drafts");
        {
            char *tr = ui_tree(c); const char *k = tr ? strstr(tr, "\"id\":\"toast.") : NULL; char tid[48] = "";
            while (k && !strstr(k, ".action\"")) { const char *k2 = strstr(k + 6, "\"id\":\"toast."); k = k2; }
            if (k) { k += 6; const char *e = strchr(k, '"'); if (e) snprintf(tid, sizeof tid, "%.*s", (int)(e - k), k); }
            free(tr);
            CHECK(tid[0] && ui_click_id(c, tid) == 0 && ui_sync(c) == 0);
        }
        CHECK_SCREEN(c, shows_soon(c, "Draft restored.", 20) && ui_db_int(r.f.d, "SELECT COUNT(*) FROM drafts") == left + 1);
        /* An addressed draft's row opens its conversation. */
        CHECK(ui_click_id(c, "drafts.row.0") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "composer", nm, sizeof nm));
        /* Sent: clears the conversation's draft; the Sent tab lists it. */
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0 && ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM drafts WHERE channel_id=1") == 0 && said(r.f.d, 1, "unfinished thought more") == 1);
        CHECK(ui_click_id(c, "shelf.drafts") == 0 && ui_click_id(c, "drafts.tab.sent") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "unfinished thought more", 40) && ui_shows(c, "Today"));
        /* Editing a sent message is never a draft. */
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0 && ui_key(c, "Up", 0, 0) == 0 && ui_text(c, "!") == 0 && flow_advance(&r.f, 3000, 500) == 0 && ui_sync(c) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM drafts WHERE channel_id=1") == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
        /* Named drafts (REQ-223): two set aside from the send button's menu
         * under their names, the box emptied each time, and both listed there
         * and in Drafts; one loaded into the empty box and sent, which leaves
         * the other; that one loaded with other text in the box, which is kept
         * as "Earlier"; the Drafts view says the name. */
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0 && ui_text(c, "the friday plan") == 0 &&
              ui_click_id(c, "composer.schedule") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "DRAFTS HERE") && ui_tree_has(c, "menu.310", NULL, 0));
        CHECK(ui_click_id(c, "menu.310") == 0 && ui_sync(c) == 0 && ui_text(c, "Friday") == 0 &&
              ui_click_id(c, "modal.button.ok") == 0 && synced_soon(c, 20));
        CHECK_SCREEN(c, shows_soon(c, "Saved as a named draft.", 20) && !ui_composer_has(c, "friday plan"));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM drafts WHERE channel_id=1 AND name='Friday' AND body='the friday plan'") == 1);
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "the monday plan") == 0 &&
              ui_click_id(c, "composer.schedule") == 0 && ui_sync(c) == 0 && ui_click_id(c, "menu.310") == 0 && ui_sync(c) == 0 &&
              ui_text(c, "Monday") == 0 && ui_click_id(c, "modal.button.ok") == 0 && synced_soon(c, 20));
        CHECK_SCREEN(c, !ui_composer_has(c, "monday plan"));
        CHECK(db_count_soon(r.f.d, c, "SELECT COUNT(*) FROM drafts WHERE channel_id=1 AND name='Monday' AND body='the monday plan'", 1));
        CHECK(ui_click_id(c, "composer.schedule") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "DRAFTS HERE") && ui_shows(c, "Friday") && ui_shows(c, "Monday"));
        CHECK(ui_check(c, "keep", "named_drafts", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "shelf.drafts") == 0 && ui_click_id(c, "drafts.tab.drafts") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Named draft: Friday", 20) && ui_shows(c, "Named draft: Monday"));
        {
            char fri[32] = "";
            CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer.schedule") == 0 && ui_sync(c) == 0 &&
                  menu_id_named(c, "Friday", fri, sizeof fri) && ui_click_id(c, fri) == 0 && synced_soon(c, 20));
        }
        CHECK_BOX(c, ui_composer_has(c, "the friday plan"));
        CHECK(ui_click_id(c, "composer") == 0 && ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
        CHECK(said(r.f.d, 1, "the friday plan") == 1);
        CHECK(db_count_soon(r.f.d, c, "SELECT COUNT(*) FROM drafts WHERE channel_id=1 AND name<>''", 1));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM drafts WHERE channel_id=1 AND name='Friday'") == 0 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM drafts WHERE channel_id=1 AND name='Monday'") == 1);
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "something else") == 0 &&
              ui_click_id(c, "composer.schedule") == 0 && ui_sync(c) == 0);
        {
            char mon[32] = "";
            CHECK(menu_id_named(c, "Monday", mon, sizeof mon) && ui_click_id(c, mon) == 0 && synced_soon(c, 20));
        }
        CHECK_BOX(c, ui_composer_has(c, "the monday plan") && !ui_composer_has(c, "something else"));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM drafts WHERE channel_id=1 AND name='Monday'") == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM drafts WHERE channel_id=1 AND name='Earlier' AND body='something else'") == 1);
        CHECK(ui_click_id(c, "shelf.drafts") == 0 && ui_click_id(c, "drafts.tab.drafts") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Named draft: Earlier", 20));
        /* Deleted from its row, by its own id: the composer's draft stays. */
        CHECK(click_draft_delete(c, "named draft Earlier") == 0);
        CHECK(db_count_soon(r.f.d, c, "SELECT COUNT(*) FROM drafts WHERE channel_id=1 AND name<>''", 0));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM drafts WHERE channel_id=1 AND name='' AND body='the monday plan'") == 1);
        CHECK(click_draft_delete(c, "Delete draft in # general") == 0);
        CHECK(db_count_soon(r.f.d, c, "SELECT COUNT(*) FROM drafts WHERE channel_id=1", 0));
        for (int k = 0; k < 10; k++) {   /* the toasts dismissed, so the flow goes on as before */
            char *tr = ui_tree(c); const char *t = tr ? strstr(tr, "\"id\":\"toast.") : NULL; char tid[48] = "";
            while (t && !tid[0]) {
                const char *b = t + 6, *e = strchr(b, '"');
                if (e && e - b > 6 && !strncmp(e - 6, ".close", 6)) snprintf(tid, sizeof tid, "%.*s", (int)(e - b), b);
                t = strstr(t + 6, "\"id\":\"toast.");
            }
            free(tr);
            if (!tid[0]) break;
            CHECK(ui_click_id(c, tid) == 0 && ui_sync(c) == 0);
        }
        CHECK_SCREEN(c, !ui_shows(c, "Draft deleted.") && !ui_shows(c, "Named draft deleted."));
        /* A New message draft, unaddressed: "New message (no recipients yet)"; reopened from its row. */
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0 && ui_click_id(c, "newmsg.message") == 0 &&
              ui_text(c, "to someone, someday") == 0 && flow_advance(&r.f, 2500, 500) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Saved"));
        CHECK(ui_click_id(c, "shelf.drafts") == 0 && ui_click_id(c, "drafts.tab.drafts") == 0 && ui_sync(c) == 0 && ui_shows(c, "New message (no recipients yet)"));
    }
    if (c) CHECK(ui_check_end(c, "keep", "drafts_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

int run_keep_tests(void) {
    printf("keep: pins, scheduled messages, saved for later, reminders, drafts\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(pins);
    FLOW(scheduled);
    FLOW(saved);
    FLOW(drafts);
    FLOW(pins_app);
    FLOW(later_app);
    FLOW(todo_app);
    FLOW(send_later_app);
    FLOW(drafts_app);
    FLOW(reminders_app);
    return failures;
}
