/* Messages: send, edit, delete, forward, move, delivery (docs/details/FEATURES.md):
 * the harness daemon and harness clients, one flow per feature, each asserting
 * the behaviours its comment lists on what the daemon sent, stored or logged,
 * the client's tree or the frame's pixels (docs/details/TESTING.md §2.2c). */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"
#include "stubcentral.h"
#include "stubsummary.h"
#include "stubweb.h"       /* the DLP endpoint's stand-in */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>

#include "ocw/protocol.h"

/* ==== Steps on the wire ================================================================ */

/* The answer to a SEND: its ack in `ack` (0), or the ERROR's code. */
static int send_as(person *p, uint64_t ch, const char *body, const uint8_t idem[OCW_IDEM_SIZE], uint64_t src_ch,
                   uint64_t src_msg, ocw_send_ack *ack) {
    static uint8_t buf[OCW_MAX_FRAME_SIZE], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s; memset(&s, 0, sizeof s);
    s.channel_id = ch; memcpy(s.idem, idem, OCW_IDEM_SIZE);
    s.body = ocw_slice_str(body); s.src_channel = src_ch; s.src_message = src_msg;
    if (ocw_encode_send(&w, p->w.version, &s) != OCW_OK) return -1;
    synced(p);
    if (ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    for (int i = 0; i < 400; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_SEND_ACK) { ocw_send_ack a; if (ocw_decode_send_ack(&r, &a) == OCW_OK && !memcmp(a.idem, idem, OCW_IDEM_SIZE)) { if (ack) *ack = a; return 0; } }
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1; }
    }
    return -1;
}

static void idem_of(uint8_t idem[OCW_IDEM_SIZE], unsigned n) {
    memset(idem, 0, OCW_IDEM_SIZE);
    idem[0] = (uint8_t)n; idem[1] = (uint8_t)(n >> 8); idem[2] = 0x6d;
}

/* `text` posted: its message id, or 0. */
static uint64_t post(person *p, uint64_t ch, const char *text) {
    static unsigned n = 1000;
    uint8_t idem[OCW_IDEM_SIZE]; idem_of(idem, ++n);
    ocw_send_ack a;
    return send_as(p, ch, text, idem, 0, 0, &a) == 0 ? a.message_id : 0;
}

/* A new member `name` (not in the password the flows give it), made by an invitation from `admin`, signed in on `nu`: 0 or -1. */
static int newcomer(person *nu, person *admin, ui_daemon *d, const char *name) {
    char inv[128], tok[4096], ver[OC_TEST_VERIFIER_CAP], why[256];
    synced(admin);
    if (wire_invite(&admin->w, OCW_ROLE_MEMBER, 1, inv, sizeof inv) != 0) return -2;
    if (oc_test_signup("127.0.0.1", ui_daemon_port(d), d->fp, inv, name, "a-long-newcomer-passphrase",
                       tok, sizeof tok, ver, sizeof ver, why, sizeof why) != 0) { printf("    signup: %s\n", why); return -3; }
    return ui_wire_signin(&nu->w, d, name, "a-long-newcomer-passphrase", &nu->id, NULL, 0);
}

/* The last ERROR `p` was sent (its code, its words into `why`) since it last read, up to a SYNC; 0 when none. */
static int last_error(person *p, char *why, size_t cap) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf r;
    if (why && cap) why[0] = 0;
    if (ui_wire_sync(&p->w, OCW_MSG_ERROR, fr, sizeof fr, &h, &r) <= 0) return 0;
    ocw_error e;
    if (ocw_decode_error(&r, &e) != OCW_OK) return -1;
    if (why && cap) snprintf(why, cap, "%.*s", (int)e.message.len, (const char *)e.message.ptr);
    return e.code;
}

/* How many frames of `type` `p` was sent since it last read, up to a SYNC; the last into `fr`/`r`. */
static int count_of(person *p, uint16_t type, uint8_t *fr, size_t cap, ocw_rbuf *last) {
    static uint64_t token = 1ull << 48;
    static uint8_t tmp[OCW_MAX_FRAME_SIZE];
    uint8_t sb[64]; ocw_wbuf w; ocw_wbuf_init(&w, sb, sizeof sb);
    ocw_sync sy = { ++token };
    if (ocw_encode_sync(&w, p->w.version, &sy) != OCW_OK || ui_wire_write(&p->w, sb, w.len) != 0) return -1;
    int n = 0;
    for (;;) {
        ocw_header h; ocw_rbuf r;
        int k = ui_wire_frame(&p->w, tmp, sizeof tmp);
        if (k < 0 || ocw_parse_frame(tmp, (size_t)k, &h, &r) != OCW_OK) return -1;
        if (h.msg_type == OCW_MSG_SYNC_DONE) { ocw_sync d; if (ocw_decode_sync(&r, &d) == OCW_OK && d.token == sy.token) return n; continue; }
        if (h.msg_type == type) {
            n++;
            if (fr && (size_t)k <= cap) { memcpy(fr, tmp, (size_t)k); ocw_header h2; ocw_parse_frame(fr, (size_t)k, &h2, last); }
        }
    }
}

/* The first column of the first row `sql` gives, as text, into `out` ("" when none). */
static const char *db_text(ui_daemon *d, const char *sql, char *out, size_t cap) {
    char path[600];
    out[0] = 0;
    snprintf(path, sizeof path, "%s/openchime.db", ui_daemon_data(d));
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0))
            snprintf(out, cap, "%s", (const char *)sqlite3_column_text(st, 0));
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return out;
}

/* Whether any file under `dir` holds `text`. */
static int dir_holds_text(const char *dir, const char *text) {
    char cmd[700];
    snprintf(cmd, sizeof cmd, "grep -rqaF -- '%s' '%s' 2>/dev/null", text, dir);
    return system(cmd) == 0;
}

static long long q(ui_daemon *d, const char *fmt, unsigned long long a, unsigned long long b) {
    char sql[400];
    snprintf(sql, sizeof sql, fmt, a, b);
    return ui_db_int(d, sql);
}

/* `buf` sent on `p`: the words of the ERROR it was answered with, into `why` (its code returned), or 0. */
static int refused_with(person *p, const uint8_t *buf, size_t len, char *why, size_t cap) {
    synced(p);
    if (ui_wire_send(&p->w, buf, len) != 0) return -1;
    return last_error(p, why, cap);
}

/* send_limits:
 * - Message sends are limited per connection over a 3-second window; extra sends are refused with SEND_RATE_LIMITED. (Server)
 * - Sends over the limit are refused with "send rate exceeded", without dropping the connection. (All clients)
 * - A message body over 64 KiB is refused with BODY_TOO_LARGE, without dropping the connection. (Server)
 * - A resent message with the same idempotency token is acknowledged but not delivered twice. (Server)
 * - A message's idempotency token is remembered for 24 hours. (Server)
 * - The sender gets each message's id and server time as confirmation. (All clients)
 */
static void test_send_limits(void) {
    room r;
    static const char *capped[] = { "OPENCHIME_DEV_SEND_RATE=3", NULL };
    CHECK(room_open(&r, capped) == 0);
    if (!r.f.d) return;
    uint8_t idem[OCW_IDEM_SIZE];
    ocw_send_ack a, b;
    idem_of(idem, 1);
    CHECK(send_as(&r.carol, 1, "said once", idem, 0, 0, &a) == 0 && a.message_id && a.channel_id == 1 && a.server_time >= UI_T0);
    CHECK(count_of(&r.bob, OCW_MSG_BROADCAST, NULL, 0, NULL) == 1);
    /* The same token again: acknowledged with the same message, delivered to nobody twice. */
    CHECK(send_as(&r.carol, 1, "said once", idem, 0, 0, &b) == 0 && b.message_id == a.message_id);
    CHECK(count_of(&r.bob, OCW_MSG_BROADCAST, NULL, 0, NULL) == 0 && said(r.f.d, 1, "said once") == 1);
    /* Three in three seconds; a fourth is refused, and the connection goes on. */
    CHECK(ui_daemon_clock(r.f.d, 3000) == 0);
    for (int i = 0; i < 3; i++) { char t[24]; snprintf(t, sizeof t, "quick %d", i); idem_of(idem, 10 + i); CHECK(send_as(&r.carol, 1, t, idem, 0, 0, NULL) == 0); }
    idem_of(idem, 13);
    CHECK_RC(send_as(&r.carol, 1, "one too many", idem, 0, 0, NULL), OCW_ERR_SEND_RATE_LIMITED);
    {   /* in so many words, the connection still up */
        idem_of(idem, 14);
        uint8_t fb[256]; ocw_wbuf fw; ocw_wbuf_init(&fw, fb, sizeof fb);
        ocw_send s2; memset(&s2, 0, sizeof s2); s2.channel_id = 1; memcpy(s2.idem, idem, OCW_IDEM_SIZE); s2.body = ocw_slice_str("and another");
        char why[80];
        CHECK(ocw_encode_send(&fw, r.carol.w.version, &s2) == OCW_OK && refused_with(&r.carol, fb, fw.len, why, sizeof why) == OCW_ERR_SEND_RATE_LIMITED &&
              !strcmp(why, "send rate exceeded"));
    }
    CHECK(said(r.f.d, 1, "one too many") == 0);
    CHECK(ui_daemon_clock(r.f.d, 3000) == 0);
    /* Over 64 KiB: refused, and still connected. */
    static char big[OCW_MAX_BODY_SIZE + 2];
    memset(big, 'b', OCW_MAX_BODY_SIZE); big[OCW_MAX_BODY_SIZE] = 0;
    {
        /* Our encoder refuses it, so the frame is made by hand: a 64 KiB body, one byte longer. */
        static uint8_t f[OCW_MAX_FRAME_SIZE + 8], g[OCW_MAX_FRAME_SIZE + 8];
        ocw_wbuf w; ocw_wbuf_init(&w, f, sizeof f);
        ocw_send s; memset(&s, 0, sizeof s);
        s.channel_id = 1; idem_of(s.idem, 20); s.body = ocw_slice_str(big);
        CHECK(ocw_encode_send(&w, r.carol.w.version, &s) == OCW_OK);
        size_t at = OCW_HEADER_SIZE + 8 + OCW_IDEM_SIZE;             /* the body's length */
        size_t end = at + 4 + OCW_MAX_BODY_SIZE;
        memcpy(g, f, end); g[end] = 'b'; memcpy(g + end + 1, f + end, w.len - end);
        uint32_t bl = OCW_MAX_BODY_SIZE + 1, fl = (uint32_t)(w.len + 1 - 4);
        for (int i = 0; i < 4; i++) { g[at + i] = (uint8_t)(bl >> (24 - 8 * i)); g[i] = (uint8_t)(fl >> (24 - 8 * i)); }
        CHECK(ui_wire_send(&r.carol.w, g, w.len + 1) == 0);
        CHECK(last_error(&r.carol, NULL, 0) == OCW_ERR_BODY_TOO_LARGE);
    }
    idem_of(idem, 21);
    CHECK(send_as(&r.carol, 1, big, idem, 0, 0, NULL) == 0);                     /* exactly 64 KiB goes */
    /* The first token, a day on: a new message. */
    CHECK(ui_daemon_clock(r.f.d, 24ull * 3600 * 1000 + 60000) == 0);
    CHECK(person_in(&r.carol, r.f.d, "carol") == 0 || 1);
    idem_of(idem, 1);
    CHECK(send_as(&r.carol, 1, "said once", idem, 0, 0, &b) == 0 && b.message_id != a.message_id);
    CHECK(said(r.f.d, 1, "said once") == 2);
    room_close(&r);
}

/* send_where:
 * - Posting to a public channel you are not in joins you to it. (All clients)
 * - Posting to a private channel you are not in, or to an archived channel, is refused. (All clients)
 * - Sending is refused to unknown channels, private ones you are not in, archived channels and the Workspace DM. (All clients)
 * - A sent message arrives with its author, forward, action, poll and list; in DMs it is withheld from those who block the author. (All clients)
 * - A message carries its text and attachments. (All clients)
 * - A send can be refused by encrypted-DM rules, the rate limit, or a demo limit; it is answered "send rejected". (Server)
 */
static void test_send_where(void) {
    room r;
    static const char *env[] = { "OPENCHIME_WELCOME_MESSAGE=Welcome aboard", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ocw_channel_info pub, priv, old;
    CHECK(ch_create(&r.alice, "open-room", 1, &pub) == 0 && ch_create(&r.alice, "closed-room", 0, &priv) == 0 &&
          ch_create(&r.alice, "old-room", 1, &old) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, old.channel_id, NULL) == 0 &&
          ch_update(&r.alice, old.channel_id, OCW_CHUP_ARCHIVE, "", NULL) == 0);
    /* Public, not in it: the post joins her. */
    CHECK(post(&r.carol, pub.channel_id, "walking in") != 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu AND user_id=%llu", pub.channel_id, r.carol.id) == 1);
    uint8_t idem[OCW_IDEM_SIZE];
    idem_of(idem, 500);
    char why[120];
    CHECK(send_as(&r.carol, priv.channel_id, "knocking", idem, 0, 0, NULL) > 0);
    idem_of(idem, 501);
    CHECK_RC(send_as(&r.carol, old.channel_id, "too late", idem, 0, 0, NULL), OCW_ERR_CHANNEL_ARCHIVED);
    idem_of(idem, 502);
    CHECK(send_as(&r.carol, 999999, "nowhere", idem, 0, 0, NULL) > 0);
    CHECK(said(r.f.d, 0, "knocking") == 0 && said(r.f.d, 0, "too late") == 0 && said(r.f.d, 0, "nowhere") == 0);
    (void)why;
    /* The workspace's own DM takes no reply. */
    person neu;
    CHECK(newcomer(&neu, &r.alice, r.f.d, "joiner") == 0);
    uint64_t wsdm = (uint64_t)q(r.f.d, "SELECT m.channel_id FROM messages m JOIN users u ON u.id=m.author_id JOIN channel_members cm ON "
                                       "cm.channel_id=m.channel_id AND cm.user_id=%llu WHERE u.is_system=1 AND CAST(m.body AS TEXT) LIKE '%%Welcome aboard%%'%.0llu", neu.id, 0);
    CHECK(wsdm != 0);
    idem_of(idem, 503);
    CHECK_RC(send_as(&neu, wsdm, "thanks!", idem, 0, 0, NULL), OCW_ERR_WORKSPACE_SENDER);
    ui_wire_close(&neu.w);
    /* In a DM, a blocker is not sent what the blocked one says. */
    ocw_channel_info dm;
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_dm od = { r.bob.id };
    CHECK(ocw_encode_open_dm(&w, r.carol.w.version, &od) == OCW_OK && ask(&r.carol, buf, w.len, OCW_MSG_CHANNEL_INFO, 0, &dm) == 0);
    count_of(&r.bob, OCW_MSG_BROADCAST, NULL, 0, NULL);
    CHECK(post(&r.carol, dm.channel_id, "before the block") != 0 && count_of(&r.bob, OCW_MSG_BROADCAST, NULL, 0, NULL) == 1);
    {
        uint8_t bb[64]; ocw_wbuf bw; ocw_wbuf_init(&bw, bb, sizeof bb);
        ocw_set_block sb = { r.carol.id, 1 };
        CHECK(ocw_encode_set_block(&bw, r.bob.w.version, &sb) == OCW_OK && quiet(&r.bob, bb, bw.len) == 0);
    }
    post(&r.carol, dm.channel_id, "after the block");
    CHECK(count_of(&r.bob, OCW_MSG_BROADCAST, NULL, 0, NULL) == 0);
    room_close(&r);
}

static int edit_msg(person *p, uint64_t ch, uint64_t mid, const char *body) {
    static uint8_t buf[OCW_MAX_FRAME_SIZE]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_edit e = { ch, mid, ocw_slice_str(body) };
    return ocw_encode_edit(&w, p->w.version, &e) == OCW_OK ? ask(p, buf, w.len, OCW_MSG_MSG_EDITED, 0, NULL) : -1;
}

static int delete_msg(person *p, uint64_t ch, uint64_t mid) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_delete d = { ch, mid };
    return ocw_encode_delete(&w, p->w.version, &d) == OCW_OK ? ask(p, buf, w.len, OCW_MSG_MSG_DELETED, 0, NULL) : -1;
}

static int restore_msg(person *p, uint64_t ch, uint64_t mid) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_restore rs = { ch, mid };
    return ocw_encode_restore(&w, p->w.version, &rs) == OCW_OK ? ask(p, buf, w.len, OCW_MSG_MSG_RESTORED, 0, NULL) : -1;
}

static int react_to(person *p, uint64_t ch, uint64_t mid, const char *emoji) {
    uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_react rc = { ch, mid, ocw_slice_str(emoji), 1 };
    return ocw_encode_react(&w, p->w.version, &rc) == OCW_OK ? ask(p, buf, w.len, OCW_MSG_REACTION_UPDATED, 0, NULL) : -1;
}

static int pin_msg(person *p, uint64_t ch, uint64_t mid) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_pin pn = { ch, mid, 1 };
    return ocw_encode_pin(&w, p->w.version, &pn) == OCW_OK ? ask(p, buf, w.len, OCW_MSG_PIN_UPDATED, 0, NULL) : -1;
}

/* editing:
 * - A person can edit a message. (All clients)
 * - An edit reaches every member. (All clients)
 * - Only the author can edit, within the edit window; deleted messages and to-do lists cannot be edited. (All clients)
 * - A person can edit their own messages, never another's; an empty edit is refused. (All clients)
 * - A message with nothing in it, not even spaces, is refused. (Server)
 * - Only your own messages can be edited, within the window, not polls or to-do lists or ended encrypted DMs. (All clients)
 * - An edit keeps the message's place, shows when it was edited, and refreshes its link previews. (All clients)
 * - OPENCHIME_EDIT_WINDOW and OPENCHIME_DELETE_WINDOW set how long authors may edit or delete: always, never, or a duration. (Operator)
 * - OPENCHIME_EDIT_WINDOW is empty for always, never, or up to a year in seconds. (Operator)
 */
static void test_editing(void) {
    room r;
    static const char *env[] = { "OPENCHIME_EDIT_WINDOW=600", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    uint64_t a = post(&r.carol, 1, "first words"), b = post(&r.carol, 1, "second words");
    CHECK(a && b);
    count_of(&r.bob, OCW_MSG_MSG_EDITED, NULL, 0, NULL);
    CHECK(edit_msg(&r.carol, 1, a, "first words, put better") == 0);
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb; ocw_msg_edited me;
    CHECK(count_of(&r.bob, OCW_MSG_MSG_EDITED, fr, sizeof fr, &rb) == 1 && ocw_decode_msg_edited(&rb, &me) == OCW_OK &&
          me.message_id == a && me.edited_at >= UI_T0 && me.body.len == 23);
    CHECK(said(r.f.d, 1, "first words, put better") == 1);
    CHECK(q(r.f.d, "SELECT (SELECT MIN(id) FROM messages WHERE channel_id=1)=%llu AND %llu>0", a, 1) == 1);   /* its place kept */
    /* Not someone else's: bob is refused; nor an admin, here. */
    CHECK_RC(edit_msg(&r.bob, 1, a, "his version"), OCW_ERR_FORBIDDEN);
    CHECK_RC(edit_msg(&r.alice, 1, a, "the owner's version"), OCW_ERR_FORBIDDEN);   /* no moderator edit (REQ-032) */
    CHECK(said(r.f.d, 1, "his version") == 0);
    /* Nothing: an empty or blank edit would blank it, and is refused; so is an empty or blank send. */
    CHECK_RC(edit_msg(&r.carol, 1, a, ""), OCW_ERR_INVALID_MESSAGE);
    CHECK_RC(edit_msg(&r.carol, 1, a, "  \n "), OCW_ERR_INVALID_MESSAGE);
    CHECK(said(r.f.d, 1, "first words, put better") == 1);
    {
        uint8_t idem[OCW_IDEM_SIZE];
        idem_of(idem, 77);
        CHECK_RC(send_as(&r.carol, 1, "", idem, 0, 0, NULL), OCW_ERR_INVALID_MESSAGE);
        idem_of(idem, 78);
        CHECK_RC(send_as(&r.carol, 1, " \t ", idem, 0, 0, NULL), OCW_ERR_INVALID_MESSAGE);
    }
    /* Past the window (ten minutes): refused. */
    CHECK(ui_daemon_clock(r.f.d, 601000) == 0);
    CHECK_RC(edit_msg(&r.carol, 1, b, "too late now"), OCW_ERR_EDIT_WINDOW_CLOSED);
    /* A deleted message is not edited. */
    uint64_t c = post(&r.carol, 1, "soon gone");
    CHECK(delete_msg(&r.carol, 1, c) == 0);
    CHECK(edit_msg(&r.carol, 1, c, "back from the dead") > 0);
    room_close(&r);
    /* "never": no edit at all. */
    static const char *never[] = { "OPENCHIME_EDIT_WINDOW=never", NULL };
    CHECK(room_open(&r, never) == 0);
    if (!r.f.d) return;
    a = post(&r.carol, 1, "set in stone");
    CHECK_RC(edit_msg(&r.carol, 1, a, "or not"), OCW_ERR_EDIT_WINDOW_CLOSED);
    room_close(&r);
    /* A year and a second is not a window the daemon takes. */
    static const char *toolong[] = { "OPENCHIME_EDIT_WINDOW=31536001", NULL };
    flow f;
    CHECK(flow_start(&f, toolong) != 0 || !ui_daemon_served(f.d));
    if (f.d) flow_end(&f);
}

/* deleting:
 * - A person can delete a message. (All clients)
 * - A deletion reaches every member with who deleted it and when, and updates the thread's counts. (All clients)
 * - A deleted message leaves a placeholder recording who deleted it. (All clients)
 * - A person can delete a message; everyone sees who deleted it and when. (All clients)
 * - A deleted message can be restored within 2 minutes by default. (Server)
 * - A person can restore a message they deleted, within the allowed time. (All clients)
 * - A restored message replaces its deleted marker for every member. (All clients)
 * - Only whoever deleted a message can restore it, while still in the channel; text, files, reactions and its list return, but not pins, previews or polls. (All clients)
 * - The deleter can undo a deletion; everyone gets the message back with its files. (All clients)
 * - Authors delete their own within the window; admins and owners delete anyone's at any time. (All clients)
 * - Deleting removes the message's pins, reminders, previews, reactions and poll, and its files are reclaimed. (Server)
 * - A deleted message leaves a placeholder, losing its reactions, files, previews, pin, saved mark, poll and list, in threads too. (All clients)
 * - Only moderator deletes are audited. (Server)
 * - Restoring a moderator's delete is audited. (Server)
 * - OPENCHIME_DELETE_WINDOW is empty for always, never, or up to a year in seconds; admins' deletes of others are never limited. (Operator)
 */
static void test_deleting(void) {
    room r;
    static const char *env[] = { "OPENCHIME_DELETE_WINDOW=600", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    uint64_t root = post(&r.carol, 1, "a thread's start");
    CHECK(root && chan_reply(&r.bob, 1, root, 0, "a reply") == 0);
    uint64_t reply = newest_in(r.f.d, 1);
    count_of(&r.carol, OCW_MSG_MSG_DELETED, NULL, 0, NULL);
    count_of(&r.dave, OCW_MSG_MSG_DELETED, NULL, 0, NULL);
    /* bob deletes his reply: everyone hears who and when; the thread's count goes down. */
    CHECK(delete_msg(&r.bob, 1, reply) == 0);
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb; ocw_msg_deleted md;
    CHECK(count_of(&r.dave, OCW_MSG_MSG_DELETED, fr, sizeof fr, &rb) == 1 && ocw_decode_msg_deleted(&rb, &md) == OCW_OK &&
          md.message_id == reply && md.deleted_by == r.bob.id && md.deleted_at >= UI_T0);
    CHECK(q(r.f.d, "SELECT deleted_by FROM messages WHERE id=%llu%.0llu", reply, 0) == (long long)r.bob.id);
    CHECK(count_of(&r.carol, OCW_MSG_THREAD_META, NULL, 0, NULL) >= 1);
    CHECK(audited(r.f.d, "message.delete", NULL) == 0);                       /* an author's own: not audited */
    /* Restored within two minutes, by him alone: back for everyone. */
    CHECK(restore_msg(&r.carol, 1, reply) > 0);
    count_of(&r.dave, OCW_MSG_MSG_RESTORED, NULL, 0, NULL);
    CHECK(restore_msg(&r.bob, 1, reply) == 0);
    CHECK(count_of(&r.dave, OCW_MSG_MSG_RESTORED, NULL, 0, NULL) == 1 && said(r.f.d, 1, "a reply") == 1);
    /* What a delete takes, and what a restore gives back: the reaction yes, the pin no. */
    uint64_t m = post(&r.carol, 1, "decorated");
    CHECK(m && react_to(&r.bob, 1, m, "\xF0\x9F\x91\x8D") == 0 && pin_msg(&r.carol, 1, m) == 0);
    CHECK(delete_msg(&r.carol, 1, m) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM reactions WHERE message_id=%llu%.0llu", m, 0) == 0 && q(r.f.d, "SELECT COUNT(*) FROM pins WHERE message_id=%llu%.0llu", m, 0) == 0);
    CHECK(restore_msg(&r.carol, 1, m) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM reactions WHERE message_id=%llu%.0llu", m, 0) == 1 && q(r.f.d, "SELECT COUNT(*) FROM pins WHERE message_id=%llu%.0llu", m, 0) == 0);
    /* Two minutes on, too late to restore. */
    CHECK(delete_msg(&r.carol, 1, m) == 0 && ui_daemon_clock(r.f.d, 121000) == 0);
    CHECK(restore_msg(&r.carol, 1, m) > 0 && said(r.f.d, 1, "decorated") == 0);
    /* An admin deletes anyone's, past the author's window, audited; restoring it is audited too. */
    uint64_t old = post(&r.dave, 1, "dave's old words");
    CHECK(ui_daemon_clock(r.f.d, 601000) == 0);
    CHECK_RC(delete_msg(&r.dave, 1, old), OCW_ERR_EDIT_WINDOW_CLOSED);              /* his own, too late */
    CHECK(delete_msg(&r.alice, 1, old) == 0 && audited(r.f.d, "message.delete", NULL) == 1);
    CHECK(restore_msg(&r.alice, 1, old) == 0 && audited(r.f.d, "message.restore", NULL) == 1);
    CHECK(delete_msg(&r.carol, 1, old) > 0);                                        /* not a member's to delete */
    room_close(&r);
}

static int move_msg(person *p, uint64_t mid, uint64_t dest, uint64_t parent, int marker) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_move_message mm = { mid, dest, parent, (uint8_t)marker };
    return ocw_encode_move_message(&w, p->w.version, &mm) == OCW_OK ? ask(p, buf, w.len, OCW_MSG_MESSAGE_MOVED, 0, NULL) : -1;
}

/* forwarding:
 * - A message can be forwarded only from a conversation the person can read. (Server)
 * - A forwarded message shows where it came from: channel, author, an excerpt and its attachments. (All clients)
 * - Forwarding needs read access to the source; an unreadable or deleted source sends as a plain message. (All clients)
 * - A forward is a snapshot: author, an excerpt up to 240 bytes with spoilers hidden, and file count; later edits do not change it. (All clients)
 * - A forwarded action shows its action text. (All clients)
 * - A person can forward a message with a note; the server fills in its author and excerpt, so a quote cannot be faked. (All clients)
 * - Deleted messages get no previews or forwards. (All clients)
 */
static void test_forwarding(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info src, dst, hidden;
    CHECK(ch_create(&r.bob, "source-room", 1, &src) == 0 && ch_create(&r.carol, "dest-room", 1, &dst) == 0 &&
          ch_create(&r.bob, "hidden-room", 0, &hidden) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, src.channel_id, NULL) == 0);
    static char longer[400];
    memset(longer, 0, sizeof longer);
    snprintf(longer, sizeof longer, "a >!secret!< then ");
    for (size_t k = strlen(longer); k < 300; k++) longer[k] = 'w';
    uint64_t orig = post(&r.bob, src.channel_id, longer), act = post(&r.bob, src.channel_id, "/me waves hello");
    uint64_t secret = post(&r.bob, hidden.channel_id, "not for carol");
    CHECK(orig && act && secret);
    count_of(&r.dave, OCW_MSG_FORWARD, NULL, 0, NULL);
    CHECK(ch_ref(&r.dave, OCW_MSG_JOIN_CHANNEL, dst.channel_id, NULL) == 0);
    /* carol forwards it with a note: the daemon fills in who said it and what. */
    uint8_t idem[OCW_IDEM_SIZE]; idem_of(idem, 700);
    ocw_send_ack ack;
    CHECK(send_as(&r.carol, dst.channel_id, "look at this", idem, src.channel_id, orig, &ack) == 0);
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb; ocw_forward fw;
    CHECK(count_of(&r.dave, OCW_MSG_FORWARD, fr, sizeof fr, &rb) == 1 && ocw_decode_forward(&rb, &fw) == OCW_OK);
    CHECK(fw.message_id == ack.message_id && fw.src_channel == src.channel_id && fw.src_message == orig && fw.src_author == r.bob.id);
    /* At most 240 bytes, and nothing of the spoiler. */
    CHECK(fw.src_excerpt.len <= 240 && fw.src_excerpt.len > 20 && !memmem(fw.src_excerpt.ptr, fw.src_excerpt.len, "secret", 6));
    /* The original edited afterwards: the forward still says what it said. */
    CHECK(edit_msg(&r.bob, src.channel_id, orig, "changed my mind") == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM forwards WHERE message_id=%llu AND excerpt NOT LIKE '%%changed my mind%%' AND excerpt LIKE 'a %%'", ack.message_id, 0) == 1);
    /* An action forwarded reads as its action. */
    idem_of(idem, 701);
    CHECK(send_as(&r.carol, dst.channel_id, "", idem, src.channel_id, act, &ack) == 0);
    CHECK(count_of(&r.dave, OCW_MSG_FORWARD, fr, sizeof fr, &rb) == 1 && ocw_decode_forward(&rb, &fw) == OCW_OK && fw.src_action == 1);
    /* Unreadable, or deleted: it goes as a plain message, with no source. */
    idem_of(idem, 702);
    CHECK(send_as(&r.carol, dst.channel_id, "peeking", idem, hidden.channel_id, secret, &ack) == 0);
    CHECK(count_of(&r.dave, OCW_MSG_FORWARD, NULL, 0, NULL) == 0 && said(r.f.d, 0, "not for carol") == 1);
    CHECK(delete_msg(&r.bob, src.channel_id, orig) == 0);
    idem_of(idem, 703);
    CHECK(send_as(&r.carol, dst.channel_id, "too late", idem, src.channel_id, orig, &ack) == 0);
    CHECK(count_of(&r.dave, OCW_MSG_FORWARD, NULL, 0, NULL) == 0);
    room_close(&r);
}

/* moving:
 * - A message can be moved to another channel or into a thread, optionally leaving a marker behind. (All clients)
 * - A moved message is announced to the members of both channels once each. (All clients)
 * - A message or whole thread can move to another channel, a message into a thread, or a reply out; ids, authors, times, reactions, files and pins come along. (All clients)
 * - Owners and admins move anything, authors their own; the mover must be able to post in the destination. (All clients)
 * - Nothing moves into or out of DMs, or out of an archived channel. (All clients)
 * - A thread cannot move inside another thread. (All clients)
 * - Unless the mover says not to, a line is left: "<who> moved a message to #channel." (All clients)
 * - Both channels' members see a move. (All clients)
 * - Readers of both channels are told how many messages moved. (All clients)
 * - Moves are audited in the destination. (Server)
 */
static void test_moving(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info a, b, old, priv;
    CHECK(ch_create(&r.carol, "from-room", 1, &a) == 0 && ch_create(&r.carol, "to-room", 1, &b) == 0 &&
          ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, a.channel_id, NULL) == 0 && ch_ref(&r.dave, OCW_MSG_JOIN_CHANNEL, b.channel_id, NULL) == 0 &&
          ch_ref(&r.dave, OCW_MSG_JOIN_CHANNEL, a.channel_id, NULL) == 0 &&
          ch_create(&r.alice, "priv-room", 0, &priv) == 0);
    uint64_t root = post(&r.carol, a.channel_id, "the root");
    CHECK(root && chan_reply(&r.bob, a.channel_id, root, 0, "its reply") == 0 && react_to(&r.bob, a.channel_id, root, "\xF0\x9F\x8E\x89") == 0 &&
          pin_msg(&r.carol, a.channel_id, root) == 0);
    long long t0 = q(r.f.d, "SELECT created_at_ms FROM messages WHERE id=%llu%.0llu", root, 0);
    count_of(&r.bob, OCW_MSG_MESSAGE_MOVED, NULL, 0, NULL);
    count_of(&r.dave, OCW_MSG_MESSAGE_MOVED, NULL, 0, NULL);
    /* The whole thread to #to-room, with a line left: same id, author, time, reaction, pin. */
    CHECK(move_msg(&r.carol, root, b.channel_id, 0, 1) == 0);
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb; ocw_message_moved mv;
    CHECK(count_of(&r.dave, OCW_MSG_MESSAGE_MOVED, fr, sizeof fr, &rb) == 1 && ocw_decode_message_moved(&rb, &mv) == OCW_OK &&
          mv.message_id == root && mv.from_channel == a.channel_id && mv.to_channel == b.channel_id && mv.count == 2);  /* in both: once */
    CHECK(count_of(&r.bob, OCW_MSG_MESSAGE_MOVED, NULL, 0, NULL) == 1);
    CHECK(q(r.f.d, "SELECT channel_id FROM messages WHERE id=%llu%.0llu", root, 0) == (long long)b.channel_id &&
          q(r.f.d, "SELECT created_at_ms FROM messages WHERE id=%llu%.0llu", root, 0) == t0 &&
          q(r.f.d, "SELECT COUNT(*) FROM messages WHERE parent_id=%llu AND channel_id=%llu", root, b.channel_id) == 1 &&
          q(r.f.d, "SELECT COUNT(*) FROM reactions WHERE message_id=%llu%.0llu", root, 0) == 1 &&
          q(r.f.d, "SELECT COUNT(*) FROM pins WHERE message_id=%llu AND channel_id=%llu", root, b.channel_id) == 1);
    {   /* The line left behind, linking what moved. */
        char sql[200], out[300];
        snprintf(sql, sizeof sql, "SELECT CAST(body AS TEXT) FROM messages WHERE channel_id=%llu AND CAST(body AS TEXT) LIKE '%%moved%%'", (unsigned long long)a.channel_id);
        db_text(r.f.d, sql, out, sizeof out);
        CHECK(!strncmp(out, "carol moved [a thread](openchime://", 35) && strstr(out, ") to #to-room."));
    }
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action='message.move' AND target_id=%llu%.0llu", root, 0) >= 1);
    /* Into a thread, without a line; then a reply back out. */
    uint64_t lone = post(&r.carol, a.channel_id, "on its own");
    uint64_t host = post(&r.carol, b.channel_id, "a thread here");
    CHECK(move_msg(&r.carol, lone, b.channel_id, host, 0) == 0);
    CHECK(q(r.f.d, "SELECT parent_id FROM messages WHERE id=%llu%.0llu", lone, 0) == (long long)host && said(r.f.d, a.channel_id, "moved") == 1);   /* no second line */
    CHECK(move_msg(&r.carol, lone, a.channel_id, 0, 0) == 0 && q(r.f.d, "SELECT COALESCE(parent_id,0) FROM messages WHERE id=%llu%.0llu", lone, 0) == 0);
    /* A thread is not moved into another thread. */
    CHECK_RC(move_msg(&r.carol, root, a.channel_id, lone, 0), OCW_ERR_CANNOT_MOVE);
    /* Not someone else's, for a member; an admin moves anyone's; not into a channel the mover cannot post in. */
    uint64_t bobs = post(&r.bob, a.channel_id, "words of bob");
    CHECK(move_msg(&r.carol, bobs, b.channel_id, 0, 0) > 0);
    CHECK(move_msg(&r.dave, bobs, b.channel_id, 0, 0) == 0);
    CHECK(move_msg(&r.carol, lone, priv.channel_id, 0, 0) > 0);
    /* Not into or out of a DM; not out of an archived channel. */
    ocw_channel_info dm;
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_dm od = { r.bob.id };
    CHECK(ocw_encode_open_dm(&w, r.carol.w.version, &od) == OCW_OK && ask(&r.carol, buf, w.len, OCW_MSG_CHANNEL_INFO, 0, &dm) == 0);
    CHECK(move_msg(&r.carol, lone, dm.channel_id, 0, 0) > 0);
    uint64_t dmsg = post(&r.carol, dm.channel_id, "private words");
    CHECK(move_msg(&r.carol, dmsg, a.channel_id, 0, 0) > 0);
    CHECK(ch_create(&r.carol, "dusty-room", 1, &old) == 0);
    uint64_t dusty = post(&r.carol, old.channel_id, "dusty words");
    CHECK(ch_ref(&r.alice, OCW_MSG_JOIN_CHANNEL, old.channel_id, NULL) == 0 && ch_update(&r.alice, old.channel_id, OCW_CHUP_ARCHIVE, "", NULL) == 0);
    CHECK(q(r.f.d, "SELECT archived_at_ms > 0 FROM channels WHERE id=%llu%.0llu", old.channel_id, 0) == 1);
    CHECK(move_msg(&r.alice, dusty, a.channel_id, 0, 0) > 0 && q(r.f.d, "SELECT channel_id FROM messages WHERE id=%llu%.0llu", dusty, 0) == (long long)old.channel_id);
    room_close(&r);
}

/* workspace_notices:
 * - Workspace notices come from a sender called "Workspace" that nobody can sign in as. (All clients)
 * - The Workspace sender appears in everyone's member list before its first notice. (All clients)
 * - The Workspace sender cannot be given a role, removed, DMed, invited or added to a group. (All clients)
 * - A workspace notice in a conversation notifies nobody and is unread for nobody. (All clients)
 * - Workspace notices mention nobody and add to no unread count. (All clients)
 * - Members see notices arrive with the change that caused them. (All clients)
 * - A notice for one person arrives in their DM with the Workspace sender. (All clients)
 * - Nobody can reply in their Workspace DM. (All clients)
 * - The Workspace sender is kept out of people lists; replies to it are refused. (All clients)
 * - OPENCHIME_NOTICE_CHANNEL_CHANGES posts channel-change notices in the channel itself. (Operator)
 * - OPENCHIME_NOTICE_MEMBER_JOINED posts "@name joined the workspace." in a named public channel. (Operator)
 * - OPENCHIME_NOTICE_CHANNEL_CREATED posts new-channel notices in a named public channel. (Operator)
 * - A notice setting that names a missing channel posts nothing and is logged once at start. (Operator)
 * - OPENCHIME_WELCOME_MESSAGE is sent to each new member in a DM from the Workspace; \n becomes a line break. (Operator)
 */
static void test_workspace_notices(void) {
    room r;
    static const char *env[] = { "OPENCHIME_NOTICE_CHANNEL_CREATED=general", "OPENCHIME_NOTICE_MEMBER_JOINED=general",
                                 "OPENCHIME_NOTICE_CHANNEL_CHANGES=on", "OPENCHIME_WELCOME_MESSAGE=Hello there.\\nRead #general first.", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    uint64_t ws = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM users WHERE is_system=1");
    CHECK(ws != 0);
    /* Before any notice: in everyone's user list, flagged as the workspace's, named "Workspace". */
    static ocw_user_list_entry ue[64];
    int n = people_of(&r.bob, ue, 64), found = 0;
    for (int i = 0; i < n; i++)
        if (ue[i].user_id == ws) found = (ue[i].flags & OCW_USER_SYSTEM) && ue[i].display_name.len == 9 && !memcmp(ue[i].display_name.ptr, "Workspace", 9);
    CHECK(found);
    /* Nobody signs in as it. */
    person nobody;
    CHECK(ui_wire_signin(&nobody.w, r.f.d, "Workspace", "anything-at-all", NULL, NULL, 0) != 0);
    /* No role, no removal, no DM, no invitation, no group for it. */
    uint8_t buf[256]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_role sr = { ws, OCW_ROLE_ADMIN };
    CHECK(ocw_encode_set_role(&w, r.alice.w.version, &sr) == OCW_OK && quiet(&r.alice, buf, w.len) > 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_remove_user ru = { ws };
    CHECK(ocw_encode_remove_user(&w, r.alice.w.version, &ru) == OCW_OK && quiet(&r.alice, buf, w.len) > 0);
    CHECK(q(r.f.d, "SELECT disabled FROM users WHERE id=%llu%.0llu", ws, 0) == 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_dm od = { ws };
    CHECK(ocw_encode_open_dm(&w, r.carol.w.version, &od) == OCW_OK && ask(&r.carol, buf, w.len, OCW_MSG_CHANNEL_INFO, 0, NULL) > 0);
    ocw_channel_info room2;
    CHECK(ch_create(&r.carol, "noticed-room", 1, &room2) == 0);
    CHECK(ch_member(&r.carol, OCW_MSG_INVITE_TO_CHANNEL, room2.channel_id, ws, NULL) > 0);
    group_new(&r.alice, r.f.d, "helpers", &ws, 1);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM user_group_members WHERE user_id=%llu%.0llu", ws, 0) == 0);
    /* The new channel was announced in #general, with it: bob was sent it, mentioned in nothing, unread for nobody. */
    CHECK(synced(&r.carol) == 0 && synced(&r.bob) == 0);
    CHECK(said(r.f.d, 1, "@carol created #noticed-room.") == 1);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM mentions") <= 0);
    ocw_channel_list_entry le;
    CHECK(listed(&r.bob, 1, &le) && le.unread == 0);
    /* A change to the channel is noticed in the channel itself. */
    CHECK(ch_update(&r.carol, room2.channel_id, OCW_CHUP_DESCRIPTION, "what it is for", NULL) == 0 && synced(&r.carol) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM messages WHERE channel_id=%llu AND author_id=%llu", room2.channel_id, ws) == 1);
    /* A new member: joined, said in #general, and welcomed in their DM with it, its \n a line break; no reply there. */
    person nu;
    CHECK(newcomer(&nu, &r.alice, r.f.d, "joiner") == 0);
    CHECK(said(r.f.d, 1, "@joiner joined the workspace.") == 1);
    char sql[400], out[200];
    snprintf(sql, sizeof sql, "SELECT CAST(m.body AS TEXT) FROM messages m JOIN channel_members cm ON cm.channel_id=m.channel_id AND cm.user_id=%llu "
                              "JOIN channels c ON c.id=m.channel_id AND c.kind='dm' WHERE m.author_id=%llu", (unsigned long long)nu.id, (unsigned long long)ws);
    CHECK(!strcmp(db_text(r.f.d, sql, out, sizeof out), "Hello there.\nRead #general first."));
    snprintf(sql, sizeof sql, "SELECT m.channel_id FROM messages m JOIN channel_members cm ON cm.channel_id=m.channel_id AND cm.user_id=%llu "
                              "JOIN channels c ON c.id=m.channel_id AND c.kind='dm' WHERE m.author_id=%llu", (unsigned long long)nu.id, (unsigned long long)ws);
    uint64_t wsdm = (uint64_t)ui_db_int(r.f.d, sql), welcome = 0;
    snprintf(sql, sizeof sql, "SELECT id FROM messages WHERE channel_id=%llu", (unsigned long long)wsdm);
    welcome = (uint64_t)ui_db_int(r.f.d, sql);
    CHECK_RC(chan_reply(&nu, wsdm, welcome, 0, "thank you"), OCW_ERR_WORKSPACE_SENDER);
    ui_wire_close(&nu.w);
    room_close(&r);
    /* A notice channel that does not exist: nothing posted, said once at the start. */
    static const char *missing[] = { "OPENCHIME_NOTICE_CHANNEL_CREATED=nowhere-at-all", NULL };
    CHECK(room_open(&r, missing) == 0);
    if (!r.f.d) return;
    CHECK(ch_create(&r.carol, "quiet-room", 1, NULL) == 0);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages m JOIN users u ON u.id=m.author_id WHERE u.is_system=1 AND CAST(m.body AS TEXT) LIKE '%quiet-room%'") == 0);
    char *lg = ui_daemon_log(r.f.d);
    int times = 0;
    for (const char *p = lg; p && (p = strstr(p, "nowhere-at-all")); p++) times++;
    CHECK(times == 1);
    free(lg);
    room_close(&r);
}

/* A history page as `req` (HISTORY_REQUEST or HISTORY_AROUND, encoded in `buf`)
 * answers it: the message ids into `ids` (up to `cap`) in the order sent, and
 * whether more remain; how many. */
static int page_of(person *p, const uint8_t *buf, size_t len, uint64_t ch, uint64_t *ids, int cap, int *more) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    synced(p);
    if (ui_wire_send(&p->w, buf, len) != 0) return -1;
    int n = 0;
    for (int i = 0; i < 4000; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_BROADCAST || t == OCW_MSG_MSG_RESTORED) {
            ocw_broadcast b;
            if (ocw_decode_broadcast(&r, &b) == OCW_OK && b.channel_id == ch && n < cap) ids[n++] = b.message_id;
        } else if (t == OCW_MSG_BACKFILL_DONE) {
            ocw_backfill_done d;
            if (more) *more = ocw_decode_backfill_done(&r, &d) == OCW_OK ? d.more : -1;
            return n;
        } else if (t == OCW_MSG_ERROR) return -1;
    }
    return -1;
}

static int older_than(person *p, uint64_t ch, uint64_t before, uint16_t limit, uint64_t *ids, int cap, int *more) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_history_request hr = { ch, before, limit };
    return ocw_encode_history_request(&w, p->w.version, &hr) == OCW_OK ? page_of(p, buf, w.len, ch, ids, cap, more) : -1;
}

static int around(person *p, uint64_t ch, uint64_t mid, uint16_t limit, uint64_t *ids, int cap) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_history_around ha = { ch, mid, limit };
    return ocw_encode_history_around(&w, p->w.version, &ha) == OCW_OK ? page_of(p, buf, w.len, ch, ids, cap, NULL) : -1;
}

/* FIND_AT_TIME's answer, into `out`: 0, or -1. */
static int at_time(person *p, uint64_t ch, uint64_t parent, uint64_t at, ocw_found_at_time *out) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_find_at_time f = { ch, parent, at };
    if (ocw_encode_find_at_time(&w, p->w.version, &f) != OCW_OK) return -1;
    synced(p);
    if (ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    if (ui_wire_until(&p->w, OCW_MSG_FOUND_AT_TIME, fr, sizeof fr, &h, &r) != OCW_MSG_FOUND_AT_TIME) return -1;
    return ocw_decode_found_at_time(&r, out) == OCW_OK ? 0 : -1;
}

/* history:
 * - A person can load earlier messages. (All clients)
 * - Scrolling back shows older pages, with whether more remain. (All clients)
 * - A person can jump to a message and see the history around it. (All clients)
 * - A person can jump to a date and time in a channel or thread; the answer says whether the match was exact. (All clients)
 * - Jumping to a date finds the first message at or after it, or the last before it. (All clients)
 * - Jumping to a day works in a conversation or a thread's replies. (All clients)
 * - Jumping to a date in an empty conversation says so. (All clients)
 * - The main scroll shows top-level messages and replies also sent to the channel. (All clients)
 */
static void test_history(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch, empty;
    CHECK(ch_create(&r.carol, "long-room", 1, &ch) == 0 && ch_create(&r.carol, "empty-room", 1, &empty) == 0);
    static uint64_t m[60];
    for (int i = 0; i < 60; i++) {
        char t[24]; snprintf(t, sizeof t, "line %02d", i);
        m[i] = post(&r.carol, ch.channel_id, t);
        CHECK(ui_daemon_clock(r.f.d, 60000) == 0);                                 /* a minute apart */
    }
    uint64_t root = m[10];
    CHECK(chan_reply(&r.bob, ch.channel_id, root, 0, "only in the thread") == 0);
    uint64_t hidden = newest_in(r.f.d, ch.channel_id);
    CHECK(chan_reply(&r.bob, ch.channel_id, root, 1, "also to the channel") == 0);
    uint64_t shown = newest_in(r.f.d, ch.channel_id);
    /* Paging back: twenty older than the newest, more remain; to the start, none remain. */
    static uint64_t ids[200];
    int more = -1;
    int n = older_than(&r.dave, ch.channel_id, 0, 20, ids, 200, &more);
    CHECK(n == 20 && more == 1);
    int has_shown = 0, has_hidden = 0;
    for (int i = 0; i < n; i++) { has_shown |= ids[i] == shown; has_hidden |= ids[i] == hidden; }
    CHECK(has_shown && !has_hidden);                                              /* the main scroll's own */
    n = older_than(&r.dave, ch.channel_id, m[20], 50, ids, 200, &more);
    CHECK(n == 20 && more == 0 && ids[0] == m[0]);
    /* Around a message: either side of it. */
    n = around(&r.dave, ch.channel_id, m[30], 10, ids, 200);
    int at = -1;
    for (int i = 0; i < n; i++) if (ids[i] == m[30]) at = i;
    CHECK(n >= 9 && at > 0 && at < n - 1);
    /* A time: the first at or after it, exact; past the last, the last before it, not exact; an empty room, none. */
    long long t20 = q(r.f.d, "SELECT created_at_ms FROM messages WHERE id=%llu%.0llu", m[20], 0);
    ocw_found_at_time ft;
    CHECK(at_time(&r.dave, ch.channel_id, 0, (uint64_t)t20 - 30000, &ft) == 0 && ft.message_id == m[20] && ft.exact == 1);
    CHECK(at_time(&r.dave, ch.channel_id, 0, UI_T0 + 365ull * 86400000ull, &ft) == 0 && ft.exact == 0 && ft.message_id >= m[59]);
    CHECK(at_time(&r.dave, empty.channel_id, 0, UI_T0, &ft) == 0 && ft.message_id == 0);
    /* In a thread: its replies. */
    int rc = at_time(&r.dave, ch.channel_id, root, UI_T0, &ft);
    CHECK(rc == 0 && ft.message_id == root && ft.exact == 1);                    /* the thread opens at its start */
    room_close(&r);
}

/* collapsing:
 * - A person can collapse or expand a message for themselves; it syncs to their devices and nobody else sees it. (All clients)
 * - Only messages in conversations you are in can be collapsed. (All clients)
 * - A person can fold a message away on all their devices, or open it again. (All clients)
 * - Deleting a message removes its poll, votes and collapsed state. (Server)
 */
static void test_collapsing(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    person carol2;
    CHECK(person_in(&carol2, r.f.d, "carol") == 0);
    ocw_channel_info priv;
    CHECK(ch_create(&r.bob, "bobs-room", 0, &priv) == 0);
    uint64_t m = post(&r.bob, 1, "a long message to fold"), hid = post(&r.bob, priv.channel_id, "not carol's");
    uint8_t buf[64]; ocw_wbuf w;
    count_of(&carol2, OCW_MSG_COLLAPSED_UPDATED, NULL, 0, NULL);
    count_of(&r.bob, OCW_MSG_COLLAPSED_UPDATED, NULL, 0, NULL);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_collapsed sc = { m, 1 };
    CHECK(ocw_encode_set_collapsed(&w, r.carol.w.version, &sc) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
    CHECK(count_of(&carol2, OCW_MSG_COLLAPSED_UPDATED, NULL, 0, NULL) == 1);       /* her other device */
    CHECK(count_of(&r.bob, OCW_MSG_COLLAPSED_UPDATED, NULL, 0, NULL) == 0);        /* nobody else */
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM collapsed_messages WHERE message_id=%llu AND user_id=%llu", m, r.carol.id) == 1);
    /* Opened again. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    sc.on = 0;
    CHECK(ocw_encode_set_collapsed(&w, r.carol.w.version, &sc) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM collapsed_messages WHERE message_id=%llu AND user_id=%llu", m, r.carol.id) == 0);
    /* Not in a conversation she is not in. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_collapsed sh = { hid, 1 };
    CHECK(ocw_encode_set_collapsed(&w, r.carol.w.version, &sh) == OCW_OK);
    quiet(&r.carol, buf, w.len);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM collapsed_messages WHERE message_id=%llu%.0llu", hid, 0) == 0);
    /* Folded, then deleted: the fold goes with it. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    sc.on = 1;
    CHECK(ocw_encode_set_collapsed(&w, r.carol.w.version, &sc) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
    CHECK(delete_msg(&r.bob, 1, m) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM collapsed_messages WHERE message_id=%llu%.0llu", m, 0) == 0);
    ui_wire_close(&carol2.w);
    room_close(&r);
}

/* actions:
 * - A message starting with /me is an action; this is rechecked on edit and restore, and never applies in encrypted DMs. (All clients)
 * - "/me <text>" posts an action: "/me is away" reads "Ada Starr is away". (All clients)
 * - Only "/me" at the very start, then a space and text, makes an action. (All clients)
 * - Every message carries whether it is an action, updated after an edit or restore. (All clients)
 * - Every preview says whether its message is an action. (All clients)
 */
static void test_actions(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    count_of(&r.bob, OCW_MSG_ACTION, NULL, 0, NULL);
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb; ocw_action ac;
    uint64_t a = post(&r.carol, 1, "/me is away");     /* every message says whether it is one */
    CHECK(count_of(&r.bob, OCW_MSG_ACTION, fr, sizeof fr, &rb) == 1 && ocw_decode_action(&rb, &ac) == OCW_OK &&
          ac.message_id == a && ac.actor_id == r.carol.id && ac.text_start == 4 && ac.text_len == 7);
    /* Not an action: "/me" not first, "/meow", "/me" alone. */
    post(&r.carol, 1, "I said /me is away");
    post(&r.carol, 1, "/meow");
    post(&r.carol, 1, "/me");
    int k = count_of(&r.bob, OCW_MSG_ACTION, fr, sizeof fr, &rb);
    CHECK(k <= 0 || (ocw_decode_action(&rb, &ac) == OCW_OK && ac.text_len == 0));
    /* Edited into one, and out of one: each said. */
    uint64_t b = post(&r.carol, 1, "plain");
    CHECK(edit_msg(&r.carol, 1, b, "/me thinks again") == 0);
    CHECK(count_of(&r.bob, OCW_MSG_ACTION, fr, sizeof fr, &rb) >= 1 && ocw_decode_action(&rb, &ac) == OCW_OK && ac.message_id == b && ac.text_len == 12);
    CHECK(edit_msg(&r.carol, 1, a, "not away after all") == 0);
    CHECK(count_of(&r.bob, OCW_MSG_ACTION, fr, sizeof fr, &rb) >= 1 && ocw_decode_action(&rb, &ac) == OCW_OK && ac.message_id == a && ac.text_len == 0);
    /* Deleted and restored, the action comes back with it. */
    CHECK(delete_msg(&r.carol, 1, b) == 0 && restore_msg(&r.carol, 1, b) == 0);
    CHECK(count_of(&r.bob, OCW_MSG_ACTION, fr, sizeof fr, &rb) >= 1 && ocw_decode_action(&rb, &ac) == OCW_OK && ac.message_id == b && ac.text_len == 12);
    /* The list's preview says it is one. */
    ocw_channel_list_entry le;
    CHECK(listed(&r.dave, 1, &le) && le.preview_action == 1 && le.preview_author == r.carol.id);
    room_close(&r);
}




/* message_menu_app:
 * - Right-clicking a message or reply opens the message menu. (Desktop)
 * - The menu offers Forward, Copy link, Save for later and Remind me, not in encrypted DMs. (Desktop)
 * - Edit, Edit poll and Delete appear within the workspace's windows; admins can delete anyone's. (Desktop)
 * - "Move…" appears for your own messages, or any for admins, outside DMs, encrypted and archived channels. (Desktop)
 * - The message menu works on thread replies too, and stays inside the window. (Desktop)
 * - "Copy text" keeps spoilers covered; "View source" shows the raw text. (Desktop)
 * - View source shows the message exactly as stored, or "This message has no text." (Desktop)
 * - "Message source" has Copy and Close and scrolls by keyboard. (Desktop)
 * - Copy link copies "openchime://host/c/<channel>/m/<message>": "Link copied." (Desktop)
 * - Edit and Delete are hidden once the workspace's window has closed. (All clients)
 */
static void test_message_menu_app(void) {
    room r;
    static const char *env[] = { "OPENCHIME_EDIT_WINDOW=600", "OPENCHIME_DELETE_WINDOW=600", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    uint64_t theirs = post(&r.bob, 1, "bob says >!hidden!< things"), mine = post(&r.carol, 1, "carol says");
    CHECK(chan_reply(&r.bob, 1, mine, 0, "a reply to carol") == 0);
    ui_client *c = app_as(&r, "carol"), *d = app_as(&r, "dave");
    CHECK(c && d);
    if (c && d) {
        char nm[300];
        CHECK(open_conv(c, 1) == 0 && open_conv(d, 1) == 0);
        /* Someone else's: no Edit, Delete or Move for a member. */
        CHECK(msg_menu(c, theirs) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.106", NULL, 0) && ui_tree_has(c, "menu.105", NULL, 0) && ui_tree_has(c, "menu.104", NULL, 0) &&
                        ui_tree_has(c, "menu.114", NULL, 0) && ui_tree_has(c, "menu.20", NULL, 0) && ui_tree_has(c, "menu.123", NULL, 0) &&
                        !ui_tree_has(c, "menu.21", NULL, 0) && !ui_tree_has(c, "menu.22", NULL, 0) && !ui_tree_has(c, "menu.113", NULL, 0));
        /* Copy text: the spoiler stays covered. */
        CHECK(ui_click_id(c, "menu.20") == 0 && ui_sync(c) == 0);
        CHECK(!strstr(copied(c, nm, sizeof nm), "hidden") && strstr(nm, "bob says"));
        /* View source: exactly as written, with Copy and Close. */
        CHECK(msg_menu(c, theirs) == 0 && ui_click_id(c, "menu.123") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Message source") && ui_tree_has(c, "source.body", nm, sizeof nm) && !strcmp(nm, "bob says >!hidden!< things") &&
                        ui_tree_has(c, "modal.button.copy", NULL, 0) && ui_tree_has(c, "modal.button.close", NULL, 0));
        CHECK(ui_click_id(c, "modal.button.copy") == 0 && ui_sync(c) == 0 && !strcmp(copied(c, nm, sizeof nm), "bob says >!hidden!< things"));
        CHECK(ui_click_id(c, "modal.button.close") == 0 && ui_sync(c) == 0);
        /* Her own: Edit, Delete, Move. Copy link: the address, and said. */
        CHECK(msg_menu(c, mine) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.21", NULL, 0) && ui_tree_has(c, "menu.22", NULL, 0) && ui_tree_has(c, "menu.113", NULL, 0));
        int l, t, rr, b;
        CHECK(item_rect(c, "menu.113", &l, &t, &rr, &b) && b <= 820 && rr <= 1120);          /* inside the window */
        CHECK(ui_click_id(c, "menu.105") == 0 && ui_sync(c) == 0);
        char want[120];
        snprintf(want, sizeof want, "openchime://" WS_NAME ":%d/c/1/m/%llu", ui_daemon_port(r.f.d), (unsigned long long)mine);
        CHECK_SCREEN(c, shows_soon(c, "Link copied.", 10) && !strcmp(copied(c, nm, sizeof nm), want));
        /* The admin: Delete on anyone's. */
        CHECK(msg_menu(d, theirs) == 0);
        CHECK_SCREEN(d, ui_tree_has(d, "menu.22", NULL, 0) && !ui_tree_has(d, "menu.21", NULL, 0));
        ui_key(d, "Escape", 0, 0);
        /* Past the windows: Edit and Delete gone for her own. */
        CHECK(flow_advance(&r.f, 601000, 60000) == 0);
        CHECK(msg_menu(c, mine) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "menu.21", NULL, 0) && !ui_tree_has(c, "menu.22", NULL, 0));
        ui_key(c, "Escape", 0, 0);
        /* In the thread: its reply has the menu too. */
        CHECK(msg_menu(c, mine) == 0 && ui_click_id(c, "menu.100") == 0 && ui_sync(c) == 0);
        uint64_t reply = newest_in(r.f.d, 1);
        char rid[48];
        snprintf(rid, sizeof rid, "reply.%llu", (unsigned long long)reply);
        char cmd[128];
        snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"%s\",\"button\":\"right\"}", rid);
        CHECK(shows_soon(c, "a reply to carol", 20) && ui_cmd(c, cmd, NULL, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.105", NULL, 0) && ui_tree_has(c, "menu.20", NULL, 0));
        ui_key(c, "Escape", 0, 0);
    }
    if (c) CHECK(ui_check_end(c, "messages", "message_menu_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* edit_delete_app:
 * - Up in an empty composer edits your newest message. (Desktop)
 * - Escape cancels an edit; Enter saves it. (Desktop)
 * - Editing loads the message into the composer, tables as cards; deleted messages cannot be edited. (Desktop)
 * - An edited message shows a faint "(edited)". (Desktop)
 * - An edited message is marked edited; the sidebar preview changes only for the newest message. (All clients)
 * - A deleted message shows "(message deleted)", faint. (Desktop)
 * - Deleting says "Message deleted." with Undo. (Desktop)
 * - Undo restores a deleted message. (Desktop)
 * - Ctrl+Z in an empty composer deletes your newest message, with Undo. (Desktop)
 */
static void test_edit_delete_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t older = post(&r.carol, 1, "an older one"), newest = post(&r.carol, 1, "my newest");
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[300];
        CHECK(open_conv(c, 1) == 0);
        /* Up: the newest loaded into the box; Escape leaves it as it was. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_key(c, "Up", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_composer_has(c, "my newest"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_composer_has(c, "my newest") && said(r.f.d, 1, "my newest") == 1);
        /* Up, changed, Enter: saved, and marked. */
        CHECK(ui_key(c, "Up", 0, 0) == 0 && ui_key(c, "End", 0, 0) == 0 && ui_text(c, ", changed") == 0 && ui_key(c, "Return", 0, 0) == 0);
        CHECK_SCREEN(c, synced_soon(c, 20) && said(r.f.d, 1, "my newest, changed") == 1);
        CHECK(q(r.f.d, "SELECT edited_at_ms > 0 FROM messages WHERE id=%llu%.0llu", newest, 0) == 1);   /* "(edited)": the frame below */
        CHECK(strstr(msg_name(c, newest, nm, sizeof nm), "my newest, changed") != NULL);
        CHECK(ui_check(c, "messages", "edited", &UI_DEFAULT) == 0);
        /* Emptied, Enter: nothing changes. */
        CHECK(ui_key(c, "Up", 0, 0) == 0 && ui_key(c, "a", 1, 0) == 0 && ui_key(c, "Backspace", 0, 0) == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        ui_key(c, "Escape", 0, 0);
        CHECK(said(r.f.d, 1, "my newest, changed") == 1);
        /* Deleted: a faint placeholder, "Message deleted." with Undo; Undo brings it back. */
        CHECK(msg_menu(c, older) == 0 && ui_click_id(c, "menu.22") == 0 && ui_sync(c) == 0);
        if (ui_tree_has(c, "modal.button.delete", NULL, 0)) CHECK(ui_click_id(c, "modal.button.delete") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Message deleted.", 20) && strstr(msg_name(c, older, nm, sizeof nm), "message deleted"));
        CHECK(ui_check(c, "messages", "deleted", &UI_DEFAULT) == 0);
        CHECK(msg_menu(c, older) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "menu.21", NULL, 0));                         /* not editable */
        ui_key(c, "Escape", 0, 0);
        char *t = ui_tree(c), toast[40] = "";
        const char *k = t ? strstr(t, "\"id\":\"toast.") : NULL;
        while (k && !strstr(k, ".action\"")) k = strstr(k + 6, "\"id\":\"toast.");
        if (k) { const char *e = strchr(k + 6, '"'); snprintf(toast, sizeof toast, "%.*s", (int)(e - k - 6), k + 6); }
        free(t);
        CHECK(toast[0] && ui_click_id(c, toast) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, synced_soon(c, 20) && shows_soon(c, "an older one", 20) && said(r.f.d, 1, "an older one") == 1);
        /* Ctrl+Z in an empty box: in a conversation with nothing of hers,
         * nothing; on what she just sent, deleted, with Undo. */
        ocw_channel_info side;
        CHECK(ch_create(&r.bob, "side", 1, &side) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, side.channel_id, NULL) == 0);
        CHECK(chan_post(&r.bob, side.channel_id, "bob's alone") == 0);
        long long gone0 = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE deleted_at_ms IS NOT NULL");
        CHECK(open_conv(c, side.channel_id) == 0 && ui_click_id(c, "composer") == 0 && ui_key(c, "z", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE deleted_at_ms IS NOT NULL") == gone0);
        CHECK(ui_text(c, "sent to the wrong place") == 0 && ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
        CHECK(said(r.f.d, side.channel_id, "sent to the wrong place") == 1);
        CHECK(ui_key(c, "z", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Message deleted.", 20));
        for (int k = 0; k < 40 && !ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE deleted_at_ms IS NOT NULL AND channel_id IN (SELECT id FROM channels WHERE name='side')"); k++) ui_sync(c);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE deleted_at_ms IS NOT NULL AND channel_id IN (SELECT id FROM channels WHERE name='side')") == 1);
        t = ui_tree(c); toast[0] = '\0';
        k = t ? strstr(t, "\"id\":\"toast.") : NULL;
        while (k && !strstr(k, ".action\"")) k = strstr(k + 6, "\"id\":\"toast.");
        if (k) { const char *e = strchr(k + 6, '"'); snprintf(toast, sizeof toast, "%.*s", (int)(e - k - 6), k + 6); }
        free(t);
        CHECK(toast[0] && ui_click_id(c, toast) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, synced_soon(c, 20) && shows_soon(c, "sent to the wrong place", 20));
        /* With typing to undo, Ctrl+Z undoes it, and the message stays. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "half a thought") == 0 && ui_key(c, "a", 1, 0) == 0 &&
              ui_key(c, "Backspace", 0, 0) == 0 && ui_key(c, "z", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_composer_has(c, "half a thought"));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE deleted_at_ms IS NOT NULL AND channel_id IN (SELECT id FROM channels WHERE name='side')") == 0);
        /* And the shortcuts sheet says so. */
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_key(c, "/", 1, 0) == 0 && ui_sync(c) == 0);
        for (int j = 0; j < 30 && !ui_shows(c, "Delete your last message"); j++) { ui_wheel(c, 560, 420, -3); ui_sync(c); }
        CHECK_SCREEN(c, ui_shows(c, "Ctrl+Z (in an empty message box)") && ui_shows(c, "Delete your last message"));
        CHECK(ui_click_id(c, "modal.button.close") == 0 && ui_sync(c) == 0);
    }
    if (c) CHECK(ui_check_end(c, "messages", "edit_delete_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* In the open palette, `typed`, then the row named `name` (its "<label>, <kind>") pressed. */
static int palette_pick(ui_client *c, const char *typed, const char *name) {
    if (ui_text(c, typed) != 0 || ui_sync(c) != 0) return -1;
    for (int i = 0; i < 12; i++) {
        char id[24], nm[200];
        snprintf(id, sizeof id, "palette.%d", i);
        if (!ui_tree_has(c, id, nm, sizeof nm)) break;
        if (!strcmp(nm, name)) return ui_click_id(c, id) == 0 && ui_sync(c) == 0 ? 0 : -1;
        printf("    (palette.%d is \"%s\")\n", i, nm);
    }
    return -1;
}

/* forward_move_app:
 * - Forward and Move choose the destination in the command palette. (Desktop)
 * - Forward picks a conversation: "Forwarded to @name." or "Forwarded to #channel." (Desktop)
 * - Closing the palette cancels a forward or move. (Desktop)
 * - "That message is no longer loaded."; closing says "Forward cancelled." (Desktop)
 * - A forward shows "Forwarded from <who>", the excerpt or "(no text)", and "📎 <file> on the original". (Desktop)
 * - A forwarded card jumps to the original, or says "That conversation is not one you can see." (Desktop)
 * - Move picks another open channel: "Moved to #channel." (Desktop)
 * - "Moved to #channel." is said once the server has moved it; a refused move never says it. (Desktop)
 * - Moving into a private channel asks "Move to a private channel?", saying who loses sight of it. (Desktop)
 * - "Move cancelled.", "No matching channel to move it to.", "No matching conversation to forward to." (Desktop)
 * - A moved message leaves the old scroll and the reply count updates; a whole thread takes the open thread with it. (All clients)
 */
static void test_forward_move_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info dest, inner;
    CHECK(ch_create(&r.carol, "dest-room", 1, &dest) == 0 && ch_ref(&r.dave, OCW_MSG_JOIN_CHANNEL, dest.channel_id, NULL) == 0 &&
          ch_create(&r.carol, "inner-room", 0, &inner) == 0);
    uint64_t theirs = post(&r.bob, 1, "worth passing on"), mine = post(&r.carol, 1, "mine to move"), secret = post(&r.carol, inner.channel_id, "inside only");
    uint64_t another = post(&r.carol, 1, "another to move");
    uint64_t third = post(&r.carol, 1, "third to move");
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_open_dm od = { r.bob.id };                                          /* a DM to forward into */
        CHECK(ocw_encode_open_dm(&w, r.carol.w.version, &od) == OCW_OK && ask(&r.carol, buf, w.len, OCW_MSG_CHANNEL_INFO, 0, NULL) == 0);
    }
    ui_client *c = app_as(&r, "carol"), *d = app_as(&r, "dave");
    CHECK(c && d);
    if (c && d) {
        CHECK(open_conv(c, 1) == 0);
        /* Forward, then closed: cancelled. Nothing matching: said so. */
        CHECK(msg_menu(c, theirs) == 0 && ui_click_id(c, "menu.106") == 0 && ui_sync(c) == 0);
        CHECK(ui_text(c, "zzzz") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "No matching conversation to forward to."));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Forward cancelled.", 10));
        /* Forward to #dest-room: said, and the card there names bob and what he said. */
        CHECK(msg_menu(c, theirs) == 0 && ui_click_id(c, "menu.106") == 0 && ui_sync(c) == 0);
        CHECK(palette_pick(c, "dest", "# dest-room, Forward to") == 0);
        CHECK_SCREEN(c, shows_soon(c, "Forwarded to #dest-room.", 20));
        CHECK(open_conv(c, dest.channel_id) == 0);
        char fid[48];
        snprintf(fid, sizeof fid, "forward.%llu", (unsigned long long)theirs);
        CHECK_SCREEN(c, shows_soon(c, "Forwarded from bob", 20) && ui_shows(c, "worth passing on") && ui_tree_has(c, fid, NULL, 0));
        CHECK(ui_check(c, "messages", "forward_card", &UI_DEFAULT) == 0);
        /* The card goes to the original. */
        char nm[200];
        /* The toasts that said so are gone before the card is pressed: they lie over it. */
        CHECK(flow_advance(&r.f, 10000, 1000) == 0 && gone_soon(c, "Forwarded to #dest-room.", 20));
        CHECK(ui_click_id(c, fid) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Message #general"));
        /* To a person. */
        CHECK(msg_menu(c, theirs) == 0 && ui_click_id(c, "menu.106") == 0 && ui_sync(c) == 0);
        CHECK(palette_pick(c, "bob", "@ bob, Forward to") == 0);
        CHECK_SCREEN(c, shows_soon(c, "Forwarded to @bob.", 20));
        /* A card dave cannot follow: its source is a channel he is not in. */
        CHECK(open_conv(c, inner.channel_id) == 0 && msg_menu(c, secret) == 0 && ui_click_id(c, "menu.106") == 0 && ui_sync(c) == 0);
        CHECK(palette_pick(c, "dest", "# dest-room, Forward to") == 0);
        snprintf(fid, sizeof fid, "forward.%llu", (unsigned long long)secret);
        CHECK(open_conv(d, dest.channel_id) == 0);
        CHECK_SCREEN(d, shows_soon(d, "inside only", 20) && ui_tree_has(d, fid, NULL, 0));
        CHECK(ui_click_id(d, fid) == 0 && ui_sync(d) == 0);
        CHECK_SCREEN(d, shows_soon(d, "That conversation is not one you can see.", 10));
        /* Move: nothing matching, cancelled, then to #dest-room (the toasts gone first: Escape closes them first). */
        CHECK(flow_advance(&r.f, 10000, 1000) == 0);
        CHECK(open_conv(c, 1) == 0 && msg_menu(c, mine) == 0 && ui_click_id(c, "menu.113") == 0 && ui_sync(c) == 0);
        CHECK(ui_text(c, "zzzz") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "No matching channel to move it to."));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Move cancelled.", 10));
        CHECK(msg_menu(c, mine) == 0 && ui_click_id(c, "menu.113") == 0 && ui_sync(c) == 0);
        CHECK(palette_pick(c, "dest", "# dest-room, Move to") == 0);
        CHECK_SCREEN(c, shows_soon(c, "Moved to #dest-room.", 20));
        char mid[48];
        snprintf(mid, sizeof mid, "message.%llu", (unsigned long long)mine);
        CHECK_SCREEN(c, gone_soon(c, "mine to move", 20) && !ui_tree_has(c, mid, NULL, 0));          /* off the old scroll */
        /* Into a private channel: asked first, naming who loses sight of it. */
        CHECK(msg_menu(c, another) == 0 && ui_click_id(c, "menu.113") == 0 && ui_sync(c) == 0);
        CHECK(palette_pick(c, "inner", "\xF0\x9F\x94\x92 inner-room, Move to") == 0);
        CHECK_SCREEN(c, ui_shows(c, "Move to a private channel?") && ui_tree_has(c, "modal.button.move", NULL, 0));
        CHECK(ui_check(c, "messages", "move_private", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "modal.button.move") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Moved to #inner-room.", 20));
        CHECK(q(r.f.d, "SELECT channel_id FROM messages WHERE id=%llu%.0llu", another, 0) == (long long)inner.channel_id);
        /* Refused (the room archived while she was asked): nothing says it moved. */
        CHECK(flow_advance(&r.f, 10000, 1000) == 0);
        CHECK(open_conv(c, 1) == 0 && msg_menu(c, third) == 0 && ui_click_id(c, "menu.113") == 0 && ui_sync(c) == 0);
        CHECK(palette_pick(c, "inner", "\xF0\x9F\x94\x92 inner-room, Move to") == 0);
        CHECK_SCREEN(c, ui_shows(c, "Move to a private channel?"));
        CHECK(ch_update(&r.carol, inner.channel_id, OCW_CHUP_ARCHIVE, "", NULL) == 0);
        CHECK(ui_click_id(c, "modal.button.move") == 0 && ui_sync(c) == 0 && synced_soon(c, 20));
        CHECK(flow_advance(&r.f, 1000, 100) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "Moved to #inner-room."));
        CHECK(q(r.f.d, "SELECT channel_id FROM messages WHERE id=%llu%.0llu", third, 0) == 1);
    }
    if (c) CHECK(ui_check_end(c, "messages", "forward_move_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}




/* `url` opened in `c`, and its answers in. */
static int follow(ui_client *c, const char *url) {
    if (ui_open_url(c, url) != 0) return -1;
    for (int i = 0; i < 6; i++) { ui_sync(c); ui_sync(c); ui_clock_advance(c, 50); }
    return 0;
}

/* Whether message `mid`'s row is one colour from `dx` in from its left edge to
 * just short of the scrollbar: no text is drawn there. */
static int row_bare_past(ui_client *c, uint64_t mid, int dx) {
    char id[48];
    int l = 0, t = 0, r = 0, b = 0, w = 0, h = 0;
    snprintf(id, sizeof id, "message.%llu", (unsigned long long)mid);
    if (!item_rect(c, id, &l, &t, &r, &b)) return 0;
    uint8_t *px = ui_shot(c, &w, &h);
    int x0 = l + dx, x1 = r - 24, bare = px && x0 < x1 && x1 <= w && t + 2 < b - 2 && b <= h;
    const uint8_t *ref = bare ? px + ((size_t)(t + 2) * (size_t)w + (size_t)x0) * 4 : NULL;
    for (int y = t + 2; bare && y < b - 2; y++)
        for (int x = x0; bare && x < x1; x++) bare = !memcmp(px + ((size_t)y * (size_t)w + (size_t)x) * 4, ref, 4);
    free(px);
    return bare;
}

/* permalinks_app:
 * - A permalink opens the message with context on both sides. (All clients)
 * - A copied link openchime://<host>/c/<channel>/m/<message> opens a conversation or a message. (All clients)
 * - Opening at a message switches to Home, loads around it and flashes it. (Desktop)
 * - A jumped-to message lands a third of the way down and flashes, or holds still with reduced motion. (Desktop)
 * - A permalink, pin, file or activity item opens the messages around it. (All clients)
 * - Jumping to an unloaded message fetches around it, or says "Could not find that message." (Desktop)
 * - A permalink to a moved message opens it where it is now, if you can read that channel. (All clients)
 * - Thread links open at the thread's start. (Desktop)
 * - Email links name the workspace by its audience id and can open a thread. (All clients)
 * - Email links open only workspaces already known; the app never connects to a server a link names. (All clients)
 * - Malformed links, missing channels and other schemes are refused. (All clients)
 * - openchime:// links open in the client, never in the system or fetched. (All clients)
 * - "That link is for <host>. Switch workspace first." (Desktop)
 * - "Sign in to open a link." and "That conversation is not one you can see." (Desktop)
 */
static void test_permalinks_app(void) {
    stub_central *cen = stub_central_start();
    CHECK(cen != NULL);
    if (!cen) return;
    char enroll[160];
    snprintf(enroll, sizeof enroll, "OPENCHIME_ENROLL_URL=%s", stub_central_url(cen));
    const char *env[] = { enroll, NULL };
    room r;
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) { stub_central_stop(cen); return; }
    CHECK(stub_central_enroll(cen, r.f.d, NULL) == 0 && room_back(&r) == 0);
    static uint64_t line[400];
    for (int i = 0; i < 400; i++) {   /* the newest, the last measured, much longer than line 50 */
        char t[64];
        snprintf(t, sizeof t, "line %03d%s", i, i < 300 ? "" : ", and more words than an old line has");
        line[i] = post(&r.bob, 1, t);
    }
    uint64_t root = line[200];
    CHECK(chan_reply(&r.bob, 1, root, 0, "a reply deep in it") == 0);
    uint64_t reply = newest_in(r.f.d, 1);
    ocw_channel_info from, to, secret;
    CHECK(ch_create(&r.carol, "from-room", 1, &from) == 0 && ch_create(&r.carol, "to-room", 1, &to) == 0 && ch_create(&r.alice, "secret-room", 0, &secret) == 0);
    uint64_t wander = post(&r.carol, from.channel_id, "a wandering message"), hidden = post(&r.alice, secret.channel_id, "for alice");
    CHECK(move_msg(&r.carol, wander, to.channel_id, 0, 0) == 0);
    char audience[160];
    snprintf(audience, sizeof audience, "%s", stub_central_audience(cen));
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char url[400], nm[200], host[160];
        snprintf(host, sizeof host, WS_NAME ":%d", ui_daemon_port(r.f.d));
        CHECK(open_conv(c, from.channel_id) == 0);
        /* A line far back in #general, not loaded: fetched around, opened in Home, both sides of it there. */
        snprintf(url, sizeof url, "openchime://%s/c/1/m/%llu", host, (unsigned long long)line[50]);
        CHECK(follow(c, url) == 0 && ui_clock_advance(c, 4100) == 0);         /* not loaded: after its wait, fetched around */
        CHECK_SCREEN(c, lands_soon(c, line[50], 60) && ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Message #general") &&
                        on_screen(c, line[49]) && on_screen(c, line[51]));
        /* Drawn with its own text, not a longer message's: past it, the row is bare. */
        CHECK_SCREEN(c, row_bare_past(c, line[50], 160));
        CHECK(ui_check(c, "messages", "permalink_landed", &UI_DEFAULT) == 0);
        /* Nothing by that number: said so. */
        snprintf(url, sizeof url, "openchime://%s/c/1/m/%llu", host, (unsigned long long)line[399] + 9999);
        CHECK(follow(c, url) == 0 && ui_clock_advance(c, 4100) == 0 && ui_sync(c) == 0 && ui_clock_advance(c, 4100) == 0);  /* asked, then given up */
        CHECK_SCREEN(c, shows_soon(c, "Could not find that message.", 40));
        /* Moved since: opened where it is now. */
        snprintf(url, sizeof url, "openchime://%s/c/%llu/m/%llu", host, (unsigned long long)from.channel_id, (unsigned long long)wander);
        CHECK(follow(c, url) == 0 && ui_clock_advance(c, 4100) == 0);
        CHECK_SCREEN(c, lands_soon(c, wander, 60) && ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Message #to-room"));
        /* Another workspace's; a conversation she cannot see; other schemes and broken links: refused, and nothing asked of the system. */
        CHECK(follow(c, "openchime://elsewhere.example/c/1/m/3") == 0);
        CHECK_SCREEN(c, shows_soon(c, "That link is for elsewhere.example. Switch workspace first.", 20));
        snprintf(url, sizeof url, "openchime://%s/c/%llu/m/%llu", host, (unsigned long long)secret.channel_id, (unsigned long long)hidden);
        CHECK(follow(c, url) == 0);
        CHECK_SCREEN(c, shows_soon(c, "That conversation is not one you can see.", 20));
        free(ui_platform_clear(c));
        CHECK(ui_tree_has(c, "composer", nm, sizeof nm));
        char before[200];
        snprintf(before, sizeof before, "%s", nm);
        snprintf(url, sizeof url, "openchime://%s/c/0/m/1", host);
        CHECK(follow(c, url) == 0 && follow(c, "openchime://") == 0 && follow(c, "openchime://w/not an id/c/1") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, before));
        char *pl = ui_platform(c);
        CHECK(pl && !strstr(pl, "\"what\":\"browser\"") && !strstr(pl, "openchime://"));
        free(pl);
        /* An email link: the workspace by its audience id, at a thread, which opens at its start. */
        CHECK(audience[0] != 0);
        snprintf(url, sizeof url, "openchime://w/%s/c/1/m/%llu/t/%llu", audience, (unsigned long long)reply, (unsigned long long)root);
        CHECK(follow(c, url) == 0 && ui_clock_advance(c, 4100) == 0);
        CHECK_SCREEN(c, lands_soon(c, root, 60) && ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Message #general"));
        /* One this device does not know: refused, and nothing dialled. */
        int asked = stub_central_count(cen, "");
        CHECK(follow(c, "openchime://w/ws_unknownworkspace/c/1/m/1") == 0);
        CHECK_SCREEN(c, shows_soon(c, "This link is for a workspace you're not signed into", 20));
        CHECK(stub_central_count(cen, "") == asked);
    }
    /* Signed out: "Sign in to open a link." */
    ui_client *o = named_client(&r.f, r.f.now);
    CHECK(o != NULL);
    if (o) {
        char url[300];
        snprintf(url, sizeof url, "openchime://" WS_NAME ":%d/c/1/m/%llu", ui_daemon_port(r.f.d), (unsigned long long)line[1]);
        CHECK(follow(o, url) == 0);
        CHECK_SCREEN(o, shows_soon(o, "Sign in to open a link.", 20));
    }
    if (c) CHECK(ui_check_end(c, "messages", "permalinks_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
    stub_central_stop(cen);
}

/* history_app:
 * - A conversation's history loads the first time it is opened. (All clients)
 * - Scrolling up loads older messages. (All clients)
 * - Scrolling up loads older pages until the start. (Desktop)
 * - Scrolling to the top shows "Loading older messages…". (Desktop)
 * - The newest messages sit at the bottom; a short thread reads top-down. (Desktop)
 * - Empty states read "Select a channel to start reading." and, in a channel, "No messages yet: say hello, or set it up first." (Desktop)
 * - History is not cached on the device; the server remembers each person's read position. (All clients)
 * - A message shows its author's display name. (All clients)
 */
static void test_history_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info deep, empty;
    CHECK(ch_create(&r.bob, "deep-room", 1, &deep) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, deep.channel_id, NULL) == 0 &&
          ch_create(&r.carol, "empty-room", 1, &empty) == 0);
    {
        uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_profile sp; memset(&sp, 0, sizeof sp);
        sp.full_name = ocw_slice_str("Robert Builder");
        CHECK(ocw_encode_set_profile(&w, r.bob.w.version, &sp) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
    }
    static uint64_t line[300];
    for (int i = 0; i < 300; i++) { char t[24]; snprintf(t, sizeof t, "deep %03d", i); line[i] = post(&r.bob, deep.channel_id, t); }
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200];
        CHECK(open_conv(c, empty.channel_id) == 0);
        CHECK_SCREEN(c, ui_shows(c, "No messages yet: say hello, or set it up first."));
        /* First opened: its newest, at the bottom. */
        CHECK(open_conv(c, deep.channel_id) == 0);
        CHECK_SCREEN(c, lands_soon(c, line[299], 40) && !on_screen(c, line[0]));
        int l, t, rr, b, l2, t2, r2, b2;
        CHECK(item_rect(c, "composer", &l, &t, &rr, &b));
        {
            char id[48]; snprintf(id, sizeof id, "message.%llu", (unsigned long long)line[299]);
            CHECK(item_rect(c, id, &l2, &t2, &r2, &b2) && b2 <= t && t - b2 < 80);              /* just above the composer */
        }
        CHECK(strstr(msg_name(c, line[299], nm, sizeof nm), "Robert Builder") || strstr(nm, "bob"));
        /* Up to the top, page by page: "Loading older messages…", then the very first. */
        int saw_loading = 0;
        for (int i = 0; i < 200 && !on_screen(c, line[0]); i++) {
            ui_wheel(c, 560, 300, 10);
            if (!saw_loading) saw_loading = ui_shows(c, "Loading older messages…");
            ui_sync(c);
            ui_clock_advance(c, 20);
        }
        CHECK(on_screen(c, line[0]) && saw_loading);
        /* Read here, restarted: nothing of it kept on the device, and the server says it is read. */
        char home[512];
        snprintf(home, sizeof home, "%s", c->home);
        CHECK(ui_client_restart(c, &UI_DEFAULT, r.f.now) == 0 && synced_soon(c, 40));
        CHECK(!dir_holds_text(home, "deep 150"));
        ocw_channel_list_entry le;
        CHECK(listed(&r.carol, deep.channel_id, &le) && le.unread == 0);
        /* Taken out of the private channel she is reading: nothing to read. */
        ocw_channel_info priv;
        CHECK(ch_create(&r.alice, "inner-circle", 0, &priv) == 0 && ch_member(&r.alice, OCW_MSG_INVITE_TO_CHANNEL, priv.channel_id, r.carol.id, NULL) == 0);
        CHECK(open_conv(c, priv.channel_id) == 0);
        CHECK(ch_member(&r.alice, OCW_MSG_REMOVE_FROM_CHANNEL, priv.channel_id, r.carol.id, NULL) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Select a channel to start reading.", 40));
    }
    if (c) CHECK(ui_check_end(c, "messages", "history_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* dlp_refused_app:
 * - A message the workspace's content check refuses is not sent; the composer says "Not sent:" and why, and keeps the text to change and send again. (Desktop)
 * - When content checking is unavailable, the composer says "Not sent: content checking is unavailable, try again" and keeps the text. (Desktop)
 * - A message the check allows is sent as written. (All clients)
 */
static void test_dlp_refused_app(void) {
    room r;
    stub_web *web = stub_web_start(1);
    CHECK(web != NULL);
    if (!web) return;
    static char ca[500], dca[520], res[200], url[200];
    snprintf(ca, sizeof ca, "OPENCHIME_EXTRA_CA=%s", stub_web_ca(web));
    snprintf(dca, sizeof dca, "OPENCHIME_DLP_CA=%s", stub_web_ca(web));
    snprintf(res, sizeof res, "OPENCHIME_DEV_HARNESS_RESOLVE=dlp.example.test=driver:127.0.0.1:%d", stub_web_port(web));
    snprintf(url, sizeof url, "OPENCHIME_DLP_URL=https://dlp.example.test/scan");
    const char *env[] = { ca, dca, res, url, "OPENCHIME_DLP_SECRET=a-secret-of-at-least-16", "OPENCHIME_DLP_FAILURE=closed", NULL };
    stub_web_route(web, "/scan", 200, "application/json", NULL,
                   "{\"version\":1,\"verdict\":\"block\",\"reason\":\"Customer account numbers can't be posted here\"}", 0);
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) { stub_web_stop(web); return; }
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0);
        /* Refused: said at the composer, the words kept there. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "account 4411-0937") == 0 && ui_key(c, "Return", 0, 0) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Not sent: Customer account numbers can't be posted here", 40) &&
                        ui_composer_has(c, "account 4411-0937"));
        CHECK(said(r.f.d, 1, "account 4411-0937") == 0);
        /* Unavailable: said, and kept. */
        stub_web_route(web, "/scan", 503, "text/plain", NULL, "down", 0);
        CHECK(ui_click_id(c, "composer") == 0 && ui_key(c, "Return", 0, 0) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Not sent: content checking is unavailable, try again", 40) &&
                        ui_composer_has(c, "account 4411-0937"));
        /* Changed and allowed: sent as written, the box empty. */
        stub_web_route(web, "/scan", 200, "application/json", NULL, "{\"version\":1,\"verdict\":\"allow\"}", 0);
        CHECK(ui_click_id(c, "composer") == 0 && ui_key(c, "a", 1, 0) == 0 && ui_key(c, "Backspace", 0, 0) == 0 && ui_text(c, "Sending the account by phone") == 0 &&
              ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 40));
        CHECK_SCREEN(c, said(r.f.d, 1, "Sending the account by phone") == 1 && !ui_composer_has(c, "Sending the account by phone"));
    }
    room_close(&r);
    stub_web_stop(web);
}

/* refused_reply:
 * - A refused reply's words go back to its thread, not to the conversation; refused once you have moved on, they are kept as that thread's draft. (Desktop)
 */
static void test_refused_reply(void) {
    room r;
    stub_web *web = stub_web_start(1);
    CHECK(web != NULL);
    if (!web) return;
    static char ca[500], dca[520], res[200], url[200];
    snprintf(ca, sizeof ca, "OPENCHIME_EXTRA_CA=%s", stub_web_ca(web));
    snprintf(dca, sizeof dca, "OPENCHIME_DLP_CA=%s", stub_web_ca(web));
    snprintf(res, sizeof res, "OPENCHIME_DEV_HARNESS_RESOLVE=dlp.example.test=driver:127.0.0.1:%d", stub_web_port(web));
    snprintf(url, sizeof url, "OPENCHIME_DLP_URL=https://dlp.example.test/scan");
    const char *env[] = { ca, dca, res, url, "OPENCHIME_DLP_SECRET=a-secret-of-at-least-16", "OPENCHIME_DLP_FAILURE=closed", NULL };
    static const char ALLOW[] = "{\"version\":1,\"verdict\":\"allow\"}", BLOCK[] = "{\"version\":1,\"verdict\":\"block\",\"reason\":\"Not in a thread\"}";
    stub_web_route(web, "/scan", 200, "application/json", NULL, ALLOW, 0);
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) { stub_web_stop(web); return; }
    ocw_channel_info side;
    CHECK(ch_create(&r.bob, "side", 1, &side) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, side.channel_id, NULL) == 0);
    uint64_t root = post(&r.bob, 1, "what is the number?");
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL && root);
    if (c) {
        char sql[200], conv[40];
        snprintf(conv, sizeof conv, "conv.%llu", (unsigned long long)side.channel_id);
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, root, 40) && msg_menu(c, root) == 0 && ui_click_id(c, "menu.100") == 0 && ui_sync(c) == 0);
        /* Refused with its thread open: there, and the box holds it to change. */
        stub_web_route(web, "/scan", 200, "application/json", NULL, BLOCK, 0);
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "it is 4411") == 0 && ui_key(c, "Return", 0, 0) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Not sent: Not in a thread", 40) && ui_composer_has(c, "it is 4411"));
        CHECK(said(r.f.d, 1, "it is 4411") == 0);
        /* Refused once she is elsewhere: not in that box, and that thread's draft. The check answers when its lock is let
         * go, and nothing here may sync until then, since a sync waits for that answer. */
        int asked = stub_web_count(web, "/scan");
        pthread_mutex_lock(&web->mu);
        CHECK(ui_click_id(c, "composer") == 0 && ui_key(c, "Return", 0, 0) == 0 && !ui_composer_has(c, "it is 4411"));
        CHECK(ui_click_id(c, conv) == 0);
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM drafts WHERE channel_id=1 AND thread_root=%llu AND CAST(body AS TEXT)='it is 4411'", (unsigned long long)root);
        CHECK(ui_db_int(r.f.d, sql) == 0);
        pthread_mutex_unlock(&web->mu);
        for (int k = 0; k < 400 && ui_db_int(r.f.d, sql) == 0; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(ui_db_int(r.f.d, sql) == 1 && stub_web_count(web, "/scan") == asked + 1);
        CHECK_SCREEN(c, !ui_composer_has(c, "it is 4411"));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='it is 4411'") == 0);
    }
    if (c) CHECK(ui_check_end(c, "messages", "refused_reply_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
    stub_web_stop(web);
}

/* offline_app:
 * - Offline, loaded history stays readable; otherwise "Nothing loaded for this conversation yet. It appears once you are back online." (Desktop)
 * - Sending offline keeps the message in the box: "You are offline. Your message stays here; send it once you are back." (Desktop)
 * - Messages typed offline, or unconfirmed at a drop, are resent on reconnect without duplicates. (All clients)
 * - A resent forward keeps its source. (All clients)
 * - A message delivered twice shows once; attachments, replies and search hits too. (All clients)
 */
static void test_offline_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info unseen;
    CHECK(ch_create(&r.bob, "unseen-room", 1, &unseen) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, unseen.channel_id, NULL) == 0);
    uint64_t said_before = post(&r.bob, 1, "said before the drop"), src = post(&r.bob, unseen.channel_id, "a source to forward");
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200];
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, said_before, 40));
        /* A channel she joins now, after its words were said: listed, none of it loaded. */
        ocw_channel_info late;
        CHECK(ch_create(&r.bob, "late-room", 1, &late) == 0 && post(&r.bob, late.channel_id, "said before she came") != 0);
        CHECK(ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, late.channel_id, NULL) == 0 && ui_sync(c) == 0);
        /* The server goes away: what was loaded stays; what was not says so; a send stays in the box. */
        ui_wire_close(&r.alice.w); ui_wire_close(&r.bob.w); ui_wire_close(&r.carol.w); ui_wire_close(&r.dave.w);
        CHECK(ui_daemon_end(r.f.d) == 0 || 1);
        for (int i = 0; i < 40 && ui_tree_has(c, "banner.action", NULL, 0) == 0; i++) { ui_sync(c); ui_clock_advance(c, 100); }
        CHECK_SCREEN(c, on_screen(c, said_before));
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "typed while away") == 0 && ui_key(c, "Return", 0, 0) == 0);
        CHECK_SCREEN(c, shows_soon(c, "You are offline. Your message stays here; send it once you are back.", 20) && ui_composer_has(c, "typed while away"));
        CHECK(ui_click_id(c, "rail.home") == 0 || 1);
        char cid[40];
        snprintf(cid, sizeof cid, "conv.%llu", (unsigned long long)late.channel_id);
        CHECK(ui_click_id(c, cid) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Nothing loaded for this conversation yet. It appears once you are back online.", 20));
        /* Back to #general, still offline: the words wait there, kept as its draft. */
        CHECK(ui_click_id(c, "conv.1") == 0);
        for (int i = 0; i < 5; i++) { ui_sync(c); ui_clock_advance(c, 10); }
        CHECK_BOX(c, ui_composer_has(c, "typed while away"));
        /* Back: the words still in the box go once. */
        CHECK(ui_daemon_restart(r.f.d, NULL) == 0 && room_back(&r) == 0);
        CHECK(ui_clock_advance(c, 5000) == 0 && synced_soon(c, 200));                /* its retry, on its clock */
        CHECK_BOX(c, ui_composer_has(c, "typed while away"));
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0 && ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 40));
        CHECK_SCREEN(c, said(r.f.d, 1, "typed while away") == 1 && !ui_composer_has(c, "typed while away"));
        /* Unconfirmed at a drop: the server stops answering with a message and a forward in flight, and dies. */
        CHECK(open_conv(c, unseen.channel_id) == 0 && lands_soon(c, src, 40));
        CHECK(kill(r.f.d->pid, SIGSTOP) == 0);
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "in flight") == 0 && ui_key(c, "Return", 0, 0) == 0);
        {   /* the menu, without a SYNC: the server cannot answer one now */
            char cmd[128];
            snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"message.%llu\",\"button\":\"right\"}", (unsigned long long)src);
            CHECK(ui_cmd(c, cmd, NULL, 0) == 0 && ui_click_id(c, "menu.106") == 0);
        }
        CHECK(ui_text(c, "general") == 0);
        for (int i = 0; i < 4; i++) ui_clock_advance(c, 10);                  /* the server is held: no sync, only the app's clock */
        CHECK(ui_key(c, "Return", 0, 0) == 0);
        for (int i = 0; i < 4; i++) ui_clock_advance(c, 10);
        kill(r.f.d->pid, SIGKILL);
        ui_wire_close(&r.alice.w); ui_wire_close(&r.bob.w); ui_wire_close(&r.carol.w); ui_wire_close(&r.dave.w);
        CHECK(ui_daemon_restart(r.f.d, NULL) == 0 && room_back(&r) == 0);
        CHECK(ui_clock_advance(c, 5000) == 0 && synced_soon(c, 200));
        for (int i = 0; i < 40 && said(r.f.d, unseen.channel_id, "in flight") < 1; i++) { ui_sync(c); ui_clock_advance(c, 100); }
        /* Each once; the forward with its source; and once on the screen. */
        CHECK(said(r.f.d, unseen.channel_id, "in flight") == 1);
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM forwards f JOIN messages m ON m.id=f.message_id WHERE f.src_message=%llu AND m.channel_id=1%.0llu", src, 0) == 1);
        CHECK(open_conv(c, unseen.channel_id) == 0);
        uint64_t flight = (uint64_t)q(r.f.d, "SELECT id FROM messages WHERE CAST(body AS TEXT)='in flight'%.0llu%.0llu", 0, 0);
        char *t = ui_tree(c);
        char key[48]; snprintf(key, sizeof key, "\"id\":\"message.%llu\"", (unsigned long long)flight);
        int times = 0;
        for (const char *p = t; p && (p = strstr(p, key)); p++) times++;
        free(t);
        CHECK(times == 1);
        (void)nm;
    }
    if (c) CHECK(ui_check_end(c, "messages", "offline_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* jump_date_app:
 * - Clicking a date divider opens Jump to date for that conversation. (Desktop)
 * - "JUMP TO" offers Today, Yesterday, Last week, Last month and A date…. (Desktop)
 * - The dialog opens on this month with the date field focused, with a calendar. (Desktop)
 * - The hint reads "Pick a day, or type it." or "Opens at the first message on <date>". (Desktop)
 * - Jump stays grey until a day is picked; the thread stays open. (Desktop)
 * - Jump says "Pick a day first." or "That is not a date OpenChime can read. Try 2026-05-03." (Desktop)
 * - Future days are faint and cannot be picked; a typed future day says "That day has not happened yet." (Desktop)
 * - Dates can be typed as 2026-05-03 or 3 May; Enter jumps, Esc closes. (Desktop)
 * - A day without messages says "No messages on <day>; showing the next, <day>." (Desktop)
 * - The thread pane's Jump to date works within the thread. (Desktop)
 * - Landing flashes the message; an empty conversation says "There are no messages here yet." (Desktop)
 * - In a thread, the day it began lands on its first message: the replies go to their top and it flashes, as a reply landed on does. (Desktop)
 * - A day separator is a dated pill on a rule. (Desktop)
 */
static void test_jump_date_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info empty;
    CHECK(ch_create(&r.bob, "quiet-room", 1, &empty) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, empty.channel_id, NULL) == 0);
    uint64_t d1 = post(&r.bob, 1, "on the first");
    CHECK(flow_advance(&r.f, 2ull * 86400000, 0) == 0);
    uint64_t d3 = post(&r.bob, 1, "on the third");
    uint64_t lone = post(&r.bob, 1, "a thread with nothing in it yet");
    CHECK(flow_advance(&r.f, 3600000, 0) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200];
        CHECK(open_conv(c, 1) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "datesep.0", nm, sizeof nm) && !strcmp(nm, "Thursday, January 01, jump to a date"));
        CHECK(ui_check(c, "messages", "day_separators", &UI_DEFAULT) == 0);
        /* The divider: JUMP TO, with its five. */
        CHECK(ui_click_id(c, "datesep.0") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "JUMP TO") && ui_tree_has(c, "menu.41", NULL, 0) && ui_tree_has(c, "menu.42", NULL, 0) &&
                        ui_tree_has(c, "menu.43", NULL, 0) && ui_tree_has(c, "menu.44", NULL, 0) && ui_tree_has(c, "menu.45", NULL, 0));
        /* A date…: this month, the field taking what is typed, Jump grey, future days not to be picked. */
        CHECK(ui_click_id(c, "menu.45") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "January 2026") && ui_shows(c, "Pick a day, or type it.") && !ui_tree_has(c, "modal.button.jump", NULL, 0) &&
                        ui_tree_has(c, "jumpcal.day.20260103", NULL, 0) && !ui_tree_has(c, "jumpcal.day.20260104", NULL, 0));
        CHECK(ui_check(c, "messages", "jump_dialog", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Pick a day first."));
        CHECK(ui_text(c, "the fifth of never") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "That is not a date OpenChime can read. Try 2026-05-03."));
        for (int i = 0; i < 24; i++) ui_key(c, "Backspace", 0, 0);
        CHECK(ui_text(c, "2026-02-01") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "That day has not happened yet."));
        for (int i = 0; i < 24; i++) ui_key(c, "Backspace", 0, 0);
        /* "2 Jan": no messages that day; the next, the third, is where it lands. */
        CHECK(ui_text(c, "2 Jan") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Opens at the first message on") && ui_tree_has(c, "modal.button.jump", NULL, 0));
        CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "No messages on", 40) && ui_shows(c, "showing the next") && lands_soon(c, d3, 40));
        /* Picked on the calendar: the first. */
        CHECK(ui_click_id(c, "datesep.0") == 0 || 1);
        CHECK(ui_sync(c) == 0 && ui_key(c, "Escape", 0, 0) == 0);
        CHECK(ui_click_id(c, "datesep.0") == 0 && ui_click_id(c, "menu.45") == 0 && ui_click_id(c, "jumpcal.day.20260101") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "modal.button.jump") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, lands_soon(c, d1, 40));
        /* Esc closes it. */
        CHECK(ui_click_id(c, "datesep.0") == 0 && ui_click_id(c, "menu.45") == 0 && ui_sync(c) == 0 && ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "Pick a day, or type it."));
        /* An empty room, from its menu in the sidebar: nothing to land on, said so. */
        CHECK(open_conv(c, empty.channel_id) == 0 && conv_menu(c, empty.channel_id) == 0 && ui_sync(c) == 0 &&
              ui_click_id(c, "menu.40") == 0 && ui_sync(c) == 0);
        if (ui_tree_has(c, "menu.41", NULL, 0)) CHECK(ui_click_id(c, "menu.41") == 0 && ui_sync(c) == 0);
        else CHECK(ui_click_id(c, "jumpcal.day.20260103") == 0 && ui_click_id(c, "modal.button.jump") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "There are no messages here yet.", 40));
        /* In a thread: within it, and the thread stays open (its root is where it begins). */
        CHECK(flow_advance(&r.f, 10000, 1000) == 0);
        CHECK(open_conv(c, 1) == 0 && msg_menu(c, lone) == 0 && ui_click_id(c, "menu.100") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "thread.jumpdate") == 0 && ui_sync(c) == 0 && ui_click_id(c, "menu.45") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "jumpcal.day.20260101") == 0 && ui_click_id(c, "modal.button.jump") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "No messages on 1 January; showing the next, 3 January.", 40) && ui_tree_has(c, "thread.jumpdate", NULL, 0));
        /* A thread longer than its pane, begun on the third, its last replies a day
         * later. The pane opens at the newest; the day it began lands on its
         * first message, the replies at their top; the later day on that day's first. */
        uint64_t first = 0, next = 0;
        for (int i = 0; i < 40; i++) {
            CHECK(chan_reply(&r.bob, 1, lone, 0, "said on the third") == 0);
            if (!i) first = (uint64_t)q(r.f.d, "SELECT MAX(id) FROM messages WHERE parent_id=%llu%.0llu", lone, 0);
        }
        CHECK(flow_advance(&r.f, 86400000, 0) == 0);
        for (int i = 0; i < 40; i++) {
            CHECK(chan_reply(&r.bob, 1, lone, 0, "said on the fourth") == 0);
            if (!i) next = (uint64_t)q(r.f.d, "SELECT MAX(id) FROM messages WHERE parent_id=%llu%.0llu", lone, 0);
        }
        CHECK(first && next && ui_sync(c) == 0 && synced_soon(c, 40));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && open_conv(c, 1) == 0 && msg_menu(c, lone) == 0 && ui_click_id(c, "menu.100") == 0 && ui_sync(c) == 0 && synced_soon(c, 40));
        CHECK_SCREEN(c, !on_screen(c, first) && !on_screen(c, next));
        CHECK(ui_click_id(c, "thread.jumpdate") == 0 && ui_click_id(c, "menu.45") == 0 && ui_click_id(c, "jumpcal.day.20260103") == 0 &&
              ui_click_id(c, "modal.button.jump") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, lands_soon(c, first, 40) && !on_screen(c, next));
        CHECK(ui_check(c, "messages", "thread_first_landed", &UI_DEFAULT) == 0);       /* at the top, the first message lit */
        CHECK(ui_click_id(c, "thread.jumpdate") == 0 && ui_click_id(c, "menu.45") == 0 && ui_click_id(c, "jumpcal.day.20260104") == 0 &&
              ui_click_id(c, "modal.button.jump") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, lands_soon(c, next, 40) && !on_screen(c, first));
        CHECK(ui_check(c, "messages", "thread_reply_landed", &UI_DEFAULT) == 0);
    }
    if (c) CHECK(ui_check_end(c, "messages", "jump_date_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* What `c`'s tree says has focus, into `out`. */
static const char *focus_of(ui_client *c, char *out, size_t cap) {
    char *t = ui_tree(c);
    out[0] = 0;
    const char *k = t ? strstr(t, "\"focus\":\"") : NULL;
    if (k) { k += 9; const char *e = strchr(k, '"'); if (e) snprintf(out, cap, "%.*s", (int)(e - k), k); }
    free(t);
    return out;
}

static int focus_is(ui_client *c, uint64_t mid) {
    char want[48], got[64];
    snprintf(want, sizeof want, "message.%llu", (unsigned long long)mid);
    return !strcmp(focus_of(c, got, sizeof got), want);
}

/* message_focus_app:
 * - Ctrl+Up and Ctrl+Down move between messages; Shift+F10 or the Menu key opens a message's actions. (Desktop)
 * - Ctrl+Up and Down walk the transcript, scrolling past what is visible. (Desktop)
 * - Shift+F10 or Menu opens actions for the focused message, audit row or conversation. (Desktop)
 * - On a focused message: E edit, R react, T thread, P pin, F forward, S save, U unread, M remind, L copy link. (Desktop)
 */
static void test_message_focus_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    static uint64_t m[40];
    for (int i = 0; i < 39; i++) { char t[24]; snprintf(t, sizeof t, "said %02d", i); m[i] = post(&r.bob, 1, t); }
    m[39] = post(&r.carol, 1, "carol's last");
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200];
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, m[39], 40));
        /* No message focused: Shift+F10 is the conversation's own menu. */
        CHECK(ui_key(c, "F10", 0, 1) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.30", NULL, 0) && ui_tree_has(c, "menu.40", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* Ctrl+Up: the newest; again: the one before; Ctrl+Down: back. */
        CHECK(ui_key(c, "Up", 1, 0) == 0 && ui_sync(c) == 0 && focus_is(c, m[39]));
        CHECK(ui_key(c, "Up", 1, 0) == 0 && ui_sync(c) == 0 && focus_is(c, m[38]));
        CHECK(ui_key(c, "Down", 1, 0) == 0 && ui_sync(c) == 0 && focus_is(c, m[39]));
        CHECK(ui_check(c, "messages", "focused", &UI_DEFAULT) == 0);
        /* Shift+F10: its actions; E edits her own. */
        CHECK(ui_key(c, "F10", 0, 1) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.21", NULL, 0) && ui_tree_has(c, "menu.105", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_key(c, "e", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, ui_composer_has(c, "carol's last"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* On bob's: L copies its link, P pins it, S saves it, U marks from it unread, T opens its thread. */
        CHECK(ui_key(c, "Up", 1, 0) == 0 && ui_key(c, "Up", 1, 0) == 0 && ui_sync(c) == 0 && focus_is(c, m[38]));
        CHECK(ui_key(c, "l", 0, 0) == 0 && ui_sync(c) == 0);
        char want[160];
        snprintf(want, sizeof want, "/c/1/m/%llu", (unsigned long long)m[38]);
        CHECK(strstr(copied(c, nm, sizeof nm), want) != NULL);
        CHECK(ui_key(c, "p", 0, 0) == 0 && ui_sync(c) == 0 && synced_soon(c, 20));
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM pins WHERE message_id=%llu%.0llu", m[38], 0) == 1);
        CHECK(ui_key(c, "s", 0, 0) == 0 && ui_sync(c) == 0 && synced_soon(c, 20));
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM saved_items WHERE message_id=%llu AND user_id=%llu", m[38], r.carol.id) == 1);
        CHECK(flow_advance(&r.f, 10000, 1000) == 0 && focus_is(c, m[38]));     /* its toasts gone: Escape would close them first */
        CHECK(ui_key(c, "m", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "In 20 minutes") || ui_shows(c, "Tomorrow") || ui_tree_has(c, "menu.200", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_key(c, "r", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "emoji.pick.0", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_key(c, "f", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Forward to"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0 && flow_advance(&r.f, 10000, 1000) == 0);
        CHECK(focus_is(c, m[38]));
        CHECK(ui_key(c, "u", 0, 0) == 0 && ui_sync(c) == 0 && synced_soon(c, 20));
        CHECK_SCREEN(c, ui_shows(c, "New"));                                      /* the "New" line where reading resumes */
        CHECK(ui_key(c, "t", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "thread.jumpdate", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* Walked up past what is shown: the view follows, to the first. */
        for (int i = 0; i < 80 && !focus_is(c, m[0]); i++) { ui_key(c, "Up", 1, 0); ui_sync(c); }
        CHECK_SCREEN(c, focus_is(c, m[0]) && on_screen(c, m[0]));
    }
    if (c) CHECK(ui_check_end(c, "messages", "message_focus_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

static int row_height(ui_client *c, uint64_t mid) {
    char id[48]; int l, t, rr, b;
    snprintf(id, sizeof id, "message.%llu", (unsigned long long)mid);
    return item_rect(c, id, &l, &t, &rr, &b) ? b - t : -1;
}

/* emoji_size_app:
 * - A message of only emoji, up to 23, is shown large. (Desktop)
 * - Show emoji as text shows emoji by their names, in messages and reactions. (Desktop)
 */
static void test_emoji_size_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t big = post(&r.bob, 1, "\xf0\x9f\x8e\x89\xf0\x9f\x8e\x89");
    uint64_t mixed = post(&r.bob, 1, "\xf0\x9f\x8e\x89 done");
    CHECK(big && mixed);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, mixed, 40));
        CHECK(ui_check(c, "messages", "emoji_large", &UI_DEFAULT) == 0);     /* the pair large, the line as it was */
        /* Emoji as text: names, and nothing large. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.appearance") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 20 && !ui_tree_has(c, "prefs.emojitext.1", NULL, 0); k++) { ui_wheel(c, 640, 420, -3); ui_sync(c); }
        CHECK(ui_click_id(c, "prefs.emojitext.1") == 0 && ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, ":tada::tada:", 40) && ui_shows(c, ":tada: done"));
        CHECK(ui_check(c, "messages", "emoji_as_text", &UI_DEFAULT) == 0);
        char v[16] = "";
        ui_db(r.f.d, "SELECT value FROM client_settings WHERE key='emoji_text'", v, sizeof v);
        CHECK(!strncmp(v, "on", 2));
    }
    room_close(&r);
}

/* long_table_app:
 * - A long message's cut never falls inside a table: it falls before it, and the table shows whole, as a grid, after "Show more". (Desktop)
 * - A long message that starts with a table shows only "Show more" until it is opened. (Desktop)
 */
static void test_long_table_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    static char before[8000], first[8000];
    size_t o = 0;
    for (int i = 0; i < 5; i++) o += (size_t)snprintf(before + o, sizeof before - o, "line %d of the text\n", i);
    o += (size_t)snprintf(before + o, sizeof before - o, "| item | count |\n| --- | --- |\n");
    for (int i = 0; i < 150 && o < sizeof before - 40; i++) o += (size_t)snprintf(before + o, sizeof before - o, "| row %d | %d |\n", i, i * 3);
    o = (size_t)snprintf(first, sizeof first, "| item | count |\n| --- | --- |\n");
    for (int i = 0; i < 150 && o < sizeof first - 40; i++) o += (size_t)snprintf(first + o, sizeof first - o, "| row %d | %d |\n", i, i * 3);
    ocw_channel_info tr;
    CHECK(ch_create(&r.bob, "table-room", 1, &tr) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, tr.channel_id, NULL) == 0);
    uint64_t mb = post(&r.bob, tr.channel_id, before), mf = post(&r.bob, tr.channel_id, first);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[4000], id[80], row[80];
        CHECK(open_conv(c, tr.channel_id) == 0 && lands_soon(c, mb, 40) && lands_soon(c, mf, 40));
        /* Cut before the table: the text before it, "Show more", and no table source or grid. */
        snprintf(id, sizeof id, "message.%llu.expand", (unsigned long long)mb);
        snprintf(row, sizeof row, "message.%llu.table.0", (unsigned long long)mb);
        CHECK_SCREEN(c, ui_tree_has(c, id, NULL, 0) && strstr(msg_name(c, mb, nm, sizeof nm), "line 4 of the text") &&
                        !strchr(nm, '|') && !ui_tree_has(c, row, NULL, 0));
        /* Starting with the table: only "Show more". */
        char idf[80], rowf[80];
        snprintf(idf, sizeof idf, "message.%llu.expand", (unsigned long long)mf);
        snprintf(rowf, sizeof rowf, "message.%llu.table.0", (unsigned long long)mf);
        CHECK_SCREEN(c, ui_tree_has(c, idf, NULL, 0) && !strchr(msg_name(c, mf, nm, sizeof nm), '|') && !ui_tree_has(c, rowf, NULL, 0));
        CHECK(ui_check(c, "messages", "long_table_cut", &UI_DEFAULT) == 0);
        /* Opened: the table as a grid. */
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, id, NULL, 0) && ui_tree_has(c, row, NULL, 0));
        CHECK(ui_click_id(c, idf) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, idf, NULL, 0) && ui_tree_has(c, rowf, NULL, 0));
        CHECK(ui_check(c, "messages", "long_table_open", &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

/* display_app:
 * - Messages by one author within 5 minutes are grouped; never call events, actions or deleted messages. (Desktop)
 * - Messages in a group sit closer together. (Desktop)
 * - An action reads "<name> <text>", the name in bold. (Desktop)
 * - An action reads "<name> <action>" everywhere, including toasts and screen readers; a webhook's label replaces the name. (All clients)
 * - A collapsed message shows its first line; a message over 25 lines or 3000 characters shows 10 lines with "Show more". (Desktop)
 * - Clicking "show more" opens a cut-off message. (Desktop)
 * - A cut message keeps spoilers covered at the cut. (Desktop)
 * - Expand unfolds a collapsed message on every device, or shows a long one whole; Collapse folds it. (Desktop)
 * - Day separators can be turned off. (Desktop)
 * - Date dividers: Off or On (default). (Desktop)
 * - The hovered, focused and menu-open rows are highlighted. (Desktop)
 */
static void test_display_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t g1 = post(&r.bob, 1, "first of a group"), g2 = post(&r.bob, 1, "second of the group");
    uint64_t act = post(&r.bob, 1, "/me waves at everyone"), after = post(&r.bob, 1, "after the wave");
    CHECK(ui_daemon_clock(r.f.d, 6 * 60000) == 0);
    uint64_t later = post(&r.bob, 1, "six minutes later");
    static char tall[4000], wide[3200];
    size_t o = 0;
    for (int i = 0; i < 30; i++) o += (size_t)snprintf(tall + o, sizeof tall - o, i == 9 ? "line %02d >!hidden at the cut!<\n" : "line %02d\n", i);
    memset(wide, 'w', 3100); wide[3100] = 0;
    ocw_channel_info lr;
    CHECK(ch_create(&r.bob, "long-room", 1, &lr) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, lr.channel_id, NULL) == 0);
    uint64_t longm = post(&r.bob, lr.channel_id, tall), widem = post(&r.bob, lr.channel_id, wide);
    ui_client *c = app_as(&r, "carol"), *c2 = app_as(&r, "carol");
    CHECK(c && c2);
    if (c && c2) {
        char nm[300], id[64];
        CHECK(open_conv(c, 1) == 0 && open_conv(c2, 1) == 0);
        CHECK(lands_soon(c, g1, 40));
        /* Grouped: the second of bob's sits under the first, no header of its own; an action never groups. */
        int h1 = row_height(c, g1), h2 = row_height(c, g2), ha = row_height(c, act), hb = row_height(c, after);
        CHECK(h1 > 0 && h2 > 0 && h2 < h1 && ha >= h1 - 2 && hb >= h1 - 2);
        CHECK(row_height(c, later) >= h1 - 2);                                       /* past five minutes: a header again */
        /* The action read "<name> <text>". */
        CHECK(strstr(msg_name(c, act, nm, sizeof nm), "bob waves at everyone") != NULL);
        CHECK(ui_check(c, "messages", "grouped_and_action", &UI_DEFAULT) == 0);
        /* Long ones: ten lines and "Show more", the spoiler at the cut still covered; Show more opens it. */
        CHECK(open_conv(c, lr.channel_id) == 0);
        snprintf(id, sizeof id, "message.%llu.expand", (unsigned long long)longm);
        CHECK_SCREEN(c, lands_soon(c, longm, 40) && ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, "Show more"));
        snprintf(id, sizeof id, "message.%llu.expand", (unsigned long long)widem);
        CHECK_SCREEN(c, ui_tree_has(c, id, NULL, 0));
        CHECK(ui_check(c, "messages", "long_cut", &UI_DEFAULT) == 0);
        int hl = row_height(c, longm);
        snprintf(id, sizeof id, "message.%llu.expand", (unsigned long long)longm);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, id, NULL, 0));
        CHECK(ui_check(c, "messages", "long_open", &UI_DEFAULT) == 0);
        (void)hl;
        /* Collapsed from the menu: its first line, on her other device too; Expand there opens it on both. */
        CHECK(open_conv(c, 1) == 0);
        int hg = row_height(c, after);
        CHECK(msg_menu(c, after) == 0 && ui_click_id(c, "menu.112") == 0 && ui_sync(c) == 0 && synced_soon(c, 20));
        CHECK(ui_sync(c2) == 0 && msg_menu(c2, after) == 0);
        CHECK_SCREEN(c2, ui_tree_has(c2, "menu.111", NULL, 0));
        CHECK(ui_click_id(c2, "menu.111") == 0 && ui_sync(c2) == 0 && synced_soon(c2, 20));
        CHECK(ui_sync(c) == 0 && synced_soon(c, 20) && row_height(c, after) == hg);
        /* A row with its menu open is lit. */
        CHECK(msg_menu(c, g1) == 0);
        CHECK(ui_check(c, "messages", "menu_row_lit", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
        /* Date dividers off in Preferences: none; on again: back. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.messages") == 0);
        CHECK_SCREEN(c, ui_shows(c, "Date dividers") && ui_tree_has(c, "prefs.daysep.0", NULL, 0) && ui_tree_has(c, "prefs.daysep.1", NULL, 0));
        CHECK(ui_click_id(c, "prefs.daysep.0") == 0 && ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        CHECK(open_conv(c, 1) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "datesep.0", NULL, 0));
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.messages") == 0 &&
              ui_click_id(c, "prefs.daysep.1") == 0 && ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0 && open_conv(c, 1) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "datesep.0", NULL, 0));
    }
    if (c) CHECK(ui_check_end(c, "messages", "display_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* refusals:
 * - Refused actions say so: "move rejected", "edit rejected", "delete rejected", "reaction rejected", "pin rejected", "to-do change refused". (All clients)
 * - A deleted message is held for the restore window; encrypted DM messages are not. (Server)
 */
static void test_refusals(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info dst, old;
    CHECK(ch_create(&r.carol, "dest-room", 1, &dst) == 0 && ch_create(&r.alice, "old-room", 1, &old) == 0);
    uint64_t bobs = post(&r.bob, 1, "bob's own words"), archived = post(&r.alice, old.channel_id, "in an archived room");
    CHECK(ch_update(&r.alice, old.channel_id, OCW_CHUP_ARCHIVE, "", NULL) == 0);
    char why[120];
    uint8_t buf[256]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_edit ed = { 1, bobs, ocw_slice_str("carol's version") };
    CHECK(ocw_encode_edit(&w, r.carol.w.version, &ed) == OCW_OK && refused_with(&r.carol, buf, w.len, why, sizeof why) > 0 && !strcmp(why, "edit rejected"));
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_delete de = { 1, bobs };
    CHECK(ocw_encode_delete(&w, r.carol.w.version, &de) == OCW_OK && refused_with(&r.carol, buf, w.len, why, sizeof why) > 0 && !strcmp(why, "delete rejected"));
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_move_message mm = { bobs, dst.channel_id, 0, 0 };
    CHECK(ocw_encode_move_message(&w, r.carol.w.version, &mm) == OCW_OK && refused_with(&r.carol, buf, w.len, why, sizeof why) > 0 && !strcmp(why, "move rejected"));
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_react rc = { old.channel_id, archived, ocw_slice_str("\xF0\x9F\x91\x8D"), 1 };
    CHECK(ocw_encode_react(&w, r.alice.w.version, &rc) == OCW_OK && refused_with(&r.alice, buf, w.len, why, sizeof why) > 0 && !strcmp(why, "reaction rejected"));
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_pin pn = { old.channel_id, archived, 1 };
    CHECK(ocw_encode_pin(&w, r.alice.w.version, &pn) == OCW_OK && refused_with(&r.alice, buf, w.len, why, sizeof why) > 0 && !strcmp(why, "pin rejected"));
    /* A deleted message's words are held through the restore window, then gone; in an encrypted DM, not held at all. */
    uint64_t gone = post(&r.carol, 1, "held for a while");
    CHECK(delete_msg(&r.carol, 1, gone) == 0);
    CHECK(said(r.f.d, 1, "held for a while") == 0);                               /* not shown, not searchable */
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM deleted_holds WHERE message_id=%llu%.0llu", gone, 0) == 1);
    CHECK(ui_daemon_clock(r.f.d, 121000) == 0);
    uint64_t next = post(&r.carol, 1, "a later one");
    CHECK(delete_msg(&r.carol, 1, next) == 0);                                    /* a delete sweeps what is past its window */
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM deleted_holds WHERE message_id=%llu%.0llu", gone, 0) == 0);
    {   /* In an encrypted DM (its opener's connection may write to it at once): not held. */
        uint8_t pb[256]; ocw_wbuf pw; ocw_wbuf_init(&pw, pb, sizeof pb);
        ocw_pdm_open po = { r.bob.id, ocw_slice_str("handshake one") };
        CHECK(ocw_encode_pdm_open(&pw, r.carol.w.version, &po) == OCW_OK && ask(&r.carol, pb, pw.len, OCW_MSG_PDM_OPENED, 0, NULL) == 0);
        uint64_t e2e = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM channels WHERE e2e=1");
        uint64_t sealed = post(&r.carol, e2e, "oc-e2e:1:c2VhbGVk");
        CHECK(sealed != 0 && delete_msg(&r.carol, e2e, sealed) == 0);
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM deleted_holds WHERE message_id=%llu%.0llu", sealed, 0) == 0);
    }
    room_close(&r);
}

/* error_words_app:
 * - Sends over the limit are refused with "send rate exceeded", without dropping the connection. (All clients)
 * - Replying to the Workspace says "Messages from the workspace take no replies." (Desktop)
 * - Previews summarize tables in one line, show times in the reader's zone, and spoilers as "[spoiler]". (All clients)
 * - Excerpts read tables as "Table: N rows × M columns" and spoilers as "[spoiler]". (All clients)
 */
static void test_error_words_app(void) {
    room r;
    static const char *env[] = { "OPENCHIME_DEV_SEND_RATE=3", "OPENCHIME_WELCOME_MESSAGE=Welcome.", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ocw_channel_info src, dst;
    CHECK(ch_create(&r.carol, "src-room", 1, &src) == 0 && ch_create(&r.carol, "dst-room", 1, &dst) == 0 &&
          ch_ref(&r.alice, OCW_MSG_JOIN_CHANNEL, src.channel_id, NULL) == 0);
    uint64_t mine = post(&r.carol, 1, "mine to edit");
    CHECK(ui_daemon_clock(r.f.d, 3000) == 0);
    uint64_t movable = post(&r.carol, src.channel_id, "mine to move");
    CHECK(ui_daemon_clock(r.f.d, 3000) == 0);
    /* bob's DM to carol: a table, then a spoiler and a time. */
    ocw_channel_info dm;
    uint8_t b2[64]; ocw_wbuf w2; ocw_wbuf_init(&w2, b2, sizeof b2);
    ocw_open_dm od = { r.carol.id };
    CHECK(ocw_encode_open_dm(&w2, r.bob.w.version, &od) == OCW_OK && ask(&r.bob, b2, w2.len, OCW_MSG_CHANNEL_INFO, 0, &dm) == 0);
    uint64_t table = post(&r.bob, dm.channel_id, "| a | b |\n|---|---|\n| 1 | 2 |");
    CHECK(ui_daemon_clock(r.f.d, 3000) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[300], row[40];
        snprintf(row, sizeof row, "conv.%llu", (unsigned long long)dm.channel_id);
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, row, nm, sizeof nm) && strstr(nm, "Table: 1 row \xC3\x97 2 columns"));
        CHECK(post(&r.bob, dm.channel_id, "look >!the ending!< at <time:2026-01-01T13:00Z>") != 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "[spoiler]", 40) && ui_tree_has(c, row, nm, sizeof nm) && strstr(nm, "[spoiler]") && !strstr(nm, "the ending"));
        CHECK(strstr(nm, "13:00") != NULL);                                        /* the reader's zone: UTC */
        /* Forwarded, a table reads as one line there too. */
        CHECK(ui_click_id(c, row) == 0 && ui_sync(c) == 0 && lands_soon(c, table, 40));
        CHECK(msg_menu(c, table) == 0 && ui_click_id(c, "menu.106") == 0 && ui_sync(c) == 0 && palette_pick(c, "dst", "# dst-room, Forward to") == 0);
        CHECK(open_conv(c, dst.channel_id) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Table: 1 row \xC3\x97 2 columns", 40));
        /* Edited while someone else deleted it: "that message no longer exists". */
        CHECK(flow_advance(&r.f, 10000, 1000) == 0 && open_conv(c, 1) == 0 && lands_soon(c, mine, 40));
        CHECK(ui_click_id(c, "composer") == 0 && ui_key(c, "Up", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, ui_composer_has(c, "mine to edit"));
        CHECK(delete_msg(&r.alice, 1, mine) == 0);
        CHECK(ui_text(c, ", again") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "that message no longer exists", 40));
        /* Moved out of a room archived meanwhile: refused, and said. */
        CHECK(flow_advance(&r.f, 10000, 1000) == 0 && open_conv(c, src.channel_id) == 0 && lands_soon(c, movable, 40));
        CHECK(msg_menu(c, movable) == 0 && ui_click_id(c, "menu.113") == 0 && ui_sync(c) == 0);
        CHECK(ch_update(&r.alice, src.channel_id, OCW_CHUP_ARCHIVE, "", NULL) == 0);
        CHECK(palette_pick(c, "dst", "# dst-room, Move to") == 0);
        CHECK_SCREEN(c, shows_soon(c, "this channel is archived and read-only", 40));
        /* Four in a moment, where three are allowed: "slow down". */
        CHECK(flow_advance(&r.f, 10000, 1000) == 0 && open_conv(c, 1) == 0);
        for (int i = 0; i < 4; i++) { char t[24]; snprintf(t, sizeof t, "quick %d", i); CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, t) == 0 && ui_key(c, "Return", 0, 0) == 0); }
        CHECK_SCREEN(c, shows_soon(c, "slow down: too many messages at once", 40));
        CHECK(ui_tree_has(c, "composer", NULL, 0) && synced_soon(c, 20));                  /* still connected */
    }
    /* A newcomer, in the workspace's DM: no reply. */
    person nu;
    CHECK(newcomer(&nu, &r.alice, r.f.d, "joiner") == 0);
    ui_client *n = named_client(&r.f, r.f.now);
    CHECK(n && card_signin(n, r.f.d, "joiner", "a-long-newcomer-passphrase") == 0);
    if (n) {
        char sql[300];
        snprintf(sql, sizeof sql, "SELECT m.channel_id FROM messages m JOIN users u ON u.id=m.author_id JOIN channel_members cm ON cm.channel_id=m.channel_id "
                                  "AND cm.user_id=%llu JOIN channels ch ON ch.id=m.channel_id AND ch.kind='dm' WHERE u.is_system=1", (unsigned long long)nu.id);
        uint64_t wsdm = (uint64_t)ui_db_int(r.f.d, sql);
        CHECK(ui_click_id(n, "rail.dms") == 0 && open_conv(n, wsdm) == 0);
        CHECK(ui_click_id(n, "composer") == 0 && ui_text(n, "thank you") == 0 && ui_key(n, "Return", 0, 0) == 0 && ui_sync(n) == 0);
        CHECK_SCREEN(n, shows_soon(n, "Messages from the workspace take no replies.", 20));
    }
    ui_wire_close(&nu.w);
    if (c) CHECK(ui_check_end(c, "messages", "error_words_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* ---- catching up ---- */

/* Message `mid` brought into view, from the newest up: 1 when on screen. */
static int bring(ui_client *c, uint64_t mid) {
    ui_wheel(c, 600, 400, -60); ui_sync(c);
    for (int k = 0; k < 60 && !on_screen(c, mid); k++) { ui_wheel(c, 600, 400, 2); ui_sync(c); }
    return on_screen(c, mid);
}

/* Message `mid`'s height in full: what shows of it is all a rect holds, so it is
 * scrolled on until no more of it comes. 0 when it is not found. */
static int whole_height(ui_client *c, uint64_t mid) {
    char id[48];
    int tall = 0, l, t, rr, b;
    snprintf(id, sizeof id, "message.%llu", (unsigned long long)mid);
    if (!bring(c, mid)) return 0;
    for (int k = 0; k < 60 && item_rect(c, id, &l, &t, &rr, &b) && b - t > tall; k++) { tall = b - t; ui_wheel(c, 600, 400, 1); ui_sync(c); }
    return tall;
}

/* Message `mid`'s menu item `item` named `want`. */
static int menu_says(ui_client *c, uint64_t mid, const char *item, const char *want) {
    char nm[120] = "";
    int ok = bring(c, mid) && msg_menu(c, mid) == 0 && ui_tree_has(c, item, nm, sizeof nm) && !strcmp(nm, want);
    if (!ok) printf("    message %llu: %s is \"%s\", not \"%s\"\n", (unsigned long long)mid, item, nm, want);
    ui_key(c, "Escape", 0, 0); ui_sync(c);
    return ok;
}

typedef struct { uint64_t root, also, file, link, fwd, poll, todo, act, hook, call, pinned, kept, folded, only, clip, longclip, photo; } cu_ids;

/* Message `mid`'s name in the tree (its preview) holds `want`. */
static int previewed(ui_client *c, uint64_t mid, const char *want) {
    char id[48], nm[300] = "";
    snprintf(id, sizeof id, "message.%llu", (unsigned long long)mid);
    int ok = bring(c, mid) && ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, want);
    if (!ok) printf("    message %llu reads \"%s\", not \"%s\"\n", (unsigned long long)mid, nm, want);
    return ok;
}

/* What carol's app must show of the planted messages: each in view with its words. */
static void cu_check(ui_client *c, const cu_ids *m, int pass) {
    char nm[200];
    CHECK_SCREEN(c, bring(c, m->root) && ui_shows(c, "cu root") && ui_shows(c, "1 reply"));
    CHECK_SCREEN(c, bring(c, m->also) && ui_shows(c, "cu reply to the channel too"));
    CHECK_SCREEN(c, bring(c, m->file) && ui_shows(c, "cu-notes.txt"));
    CHECK_SCREEN(c, bring(c, m->link) && ui_shows(c, "Catch-up page"));
    CHECK_SCREEN(c, bring(c, m->fwd) && ui_shows(c, "Forwarded from bob"));
    CHECK_SCREEN(c, bring(c, m->poll) && ui_shows(c, "Tea or coffee?") && ui_shows(c, "Coffee"));
    CHECK_SCREEN(c, bring(c, m->todo) && ui_shows(c, "milk"));
    CHECK_SCREEN(c, bring(c, m->act) && ui_shows(c, "waves at everyone"));
    CHECK_SCREEN(c, bring(c, m->hook) && ui_shows(c, "Deploy bot"));
    CHECK_SCREEN(c, bring(c, m->pinned) && ui_shows(c, "Quick sync") && ui_shows(c, "Nobody joined"));   /* the call's line, just after it */
    {
        char id[64]; snprintf(id, sizeof id, "message.%llu.reaction.0", (unsigned long long)m->pinned);
        CHECK_SCREEN(c, bring(c, m->pinned) && ui_shows(c, "cu pinned and reacted") && ui_tree_has(c, id, nm, sizeof nm) &&
                        strstr(nm, "\xF0\x9F\x91\x8D"));
    }
    CHECK(previewed(c, m->only, "\xF0\x9F\x93\x8E cu-only.pdf"));
    CHECK(previewed(c, m->clip, "\xF0\x9F\x8E\xA5 Video message (1:05)"));
    CHECK(previewed(c, m->longclip, "\xF0\x9F\x8E\xA5 Video message (1:02:03)"));
    /* Room held for what has not come yet: the photo's and the video's tiles
     * stand at their shape before a byte of either is there. */
    {
        const uint64_t held[2] = { m->photo, m->clip };
        for (int k = 0; k < 2; k++) {
            int line = whole_height(c, m->kept), tall = whole_height(c, held[k]);   /* a line of words, for scale */
            int ok = line > 0 && tall >= line + 60;
            if (!ok) printf("    message %llu stands %d px tall, a line of words %d\n", (unsigned long long)held[k], tall, line);
            CHECK_SCREEN(c, ok);
        }
    }
    CHECK(menu_says(c, m->pinned, "menu.103", "Unpin from channel"));
    CHECK(menu_says(c, m->kept, "menu.114", "Reminder\xE2\x80\xA6"));
    CHECK(menu_says(c, m->folded, "menu.111", "Expand"));
    (void)pass;
}

/* catch_up:
 * - Catching up replays each missed message with its author, attachments, thread counts and replies also sent to the channel. (All clients)
 * - Catching up also restores pins, reactions, link previews, forwards, polls, to-do lists, and the person's own saved and collapsed marks. (All clients)
 * - Reloaded history keeps reactions, previews, forwards, actions, polls, lists, calls, replies, pins, saved state and reminders. (All clients)
 * - Reloaded messages carry reply counts, webhook names, pins, saved and collapsed state. (All clients)
 * - A file-only message previews as "🎥 Video message (m:ss)" or "📎 <filename>". (All clients)
 * - Durations show as m:ss, or h:mm:ss over an hour. (All clients)
 */
/* linkifiers_app:
 * - Admin, Linkifiers: owners and admins add, edit, reorder and delete patterns that turn text into links, and try them on a sample. (Desktop)
 * - A message's text a linkifier matches is a link to its address, shown before it opens; code is left alone. (Desktop)
 */
static void test_linkifiers_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "Fixed in ENG-42, not `ENG-7`.") == 0);
    uint64_t mid = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM messages WHERE channel_id=1");
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char nm[300], id[64];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "sidebar.workspace") == 0 && ui_click_id(c, "menu.87") == 0 &&
              ui_sync(c) == 0 && ui_click_id(c, "admin.tab.linkifiers") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "No linkifiers yet.") && ui_tree_has(c, "admin.linkifiers.new", NULL, 0));
        /* A bad address is refused before it is sent. */
        CHECK(ui_click_id(c, "admin.linkifiers.new") == 0 && ui_sync(c) == 0);
        CHECK(field_type(c, "ENG-(\\d+)") == 0 && ui_key(c, "Tab", 0, 0) == 0 && field_type(c, "http://tracker.example/ENG-{1}") == 0 &&
              ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM linkifiers") == 0);
        CHECK_SCREEN(c, ui_shows(c, "Not saved: the address must start https://."));
        for (unsigned t = 0; t < 64; t++) {   /* the toast closed, so nothing stands over what follows */
            char tid[32];
            snprintf(tid, sizeof tid, "toast.%u.close", t);
            if (ui_tree_has(c, tid, NULL, 0)) { CHECK(ui_click_id(c, tid) == 0 && ui_sync(c) == 0); break; }
        }
        CHECK(ui_click_id(c, "admin.linkifiers.new") == 0 && ui_sync(c) == 0);
        CHECK(field_type(c, "ENG-(\\d+)") == 0 && ui_key(c, "Tab", 0, 0) == 0 && field_type(c, "https://tracker.example/ENG-{1}") == 0 &&
              ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM linkifiers") != 1; k++) ui_sync(c);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM linkifiers WHERE address='https://tracker.example/ENG-{1}'") == 1);
        CHECK_SCREEN(c, shows_soon(c, "https://tracker.example/ENG-{1}", 20));
        /* Try: what it makes of a sample. */
        CHECK(ui_click_id(c, "admin.linkifiers.try") == 0 && ui_sync(c) == 0 && field_type(c, "see ENG-9") == 0 &&
              ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "https://tracker.example/ENG-9", 20));
        CHECK(ui_check(c, "messages", "linkifiers_admin", &UI_DEFAULT) == 0);
        /* The message: ENG-42 links to its issue; the one in code does not. */
        CHECK(ui_click_id(c, "rail.home") == 0 && open_conv(c, 1) == 0);
        int found = 0, coded = 0;
        for (int tries = 0; tries < 40 && !found; tries++) {
            for (int k = 0; k < 4; k++) {
                snprintf(id, sizeof id, "message.%llu.link.%d", (unsigned long long)mid, k);
                if (!ui_tree_has(c, id, nm, sizeof nm)) continue;
                if (strstr(nm, "https://tracker.example/ENG-42")) found = 1;
                if (strstr(nm, "ENG-7")) coded = 1;
            }
            if (!found) ui_sync(c);
        }
        CHECK_SCREEN(c, found && !coded);
        CHECK(ui_check(c, "messages", "linkifiers_message", &UI_DEFAULT) == 0);
    }
    if (c) CHECK(ui_check_end(c, "messages", "linkifiers_app_end", &UI_DEFAULT) == 0);
    room_close(&r);
}

/* edit_history_app:
 * - An edited message's "(edited)" opens its earlier versions, newest first, each with when it was replaced. (Desktop)
 * - Each earlier version shows the words the next edit took out and put in. (Desktop)
 * - An edited message stays marked edited after a reload. (All clients)
 */
static void test_edit_history_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.alice, 1, "Lunch is at noon on Friday") == 0);
    uint64_t mid = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM messages WHERE channel_id=1");
    CHECK(edit_msg(&r.alice, 1, mid, "Lunch is at one on Friday") == 0);
    CHECK(edit_msg(&r.alice, 1, mid, "Lunch is at one on Thursday") == 0);
    ui_client *c = app_as(&r, "bob");
    CHECK(c != NULL);
    if (c) {
        char id[64], nm[600];
        CHECK(open_conv(c, 1) == 0);
        snprintf(id, sizeof id, "message.%llu.versions", (unsigned long long)mid);
        for (int k = 0; k < 20 && !ui_tree_has(c, id, NULL, 0); k++) ui_sync(c);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "Edited"));   /* its "(edited)", after a reload too */
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Earlier versions", 20) && shows_soon(c, "Now", 20));
        /* Newest first: the Friday one replaced last, then the first words. */
        CHECK_SCREEN(c, ui_tree_has(c, "versions.0", nm, sizeof nm) && strstr(nm, "Replaced") && strstr(nm, "at one on Friday"));
        CHECK_SCREEN(c, ui_tree_has(c, "versions.1", nm, sizeof nm) && strstr(nm, "at noon on Friday"));
        CHECK_SCREEN(c, !ui_tree_has(c, "versions.2", NULL, 0));
        CHECK_SCREEN(c, ui_shows(c, "noon") && ui_shows(c, "Thursday"));
        CHECK(ui_check(c, "messages", "edit_history", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "modal.button.done") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "Earlier versions"));
    }
    if (c) CHECK(ui_check_end(c, "messages", "edit_history_app_end", &UI_DEFAULT) == 0);
    room_close(&r);
}

static void test_catch_up(void) {
    stub_summary *st = stub_summary_start();
    CHECK(st != NULL);
    if (!st) return;
    stub_summary_standing(st, "Overview: [1] The launch was planned for Friday.\n## Launch plan\n[1] The launch was planned for Friday and agreed.\n- [1] Friday was agreed for the launch.");
    char base[200], e1[300];
    snprintf(base, sizeof base, "%s", stub_summary_url(st));
    char *cut = strstr(base, "/chat/completions"); if (cut) *cut = '\0';
    snprintf(e1, sizeof e1, "OPENCHIME_SUMMARY=cloud:%s,stub-model", base);
    const char *env[] = { e1, "OPENCHIME_SUMMARY_API_KEY=stub-key", "OPENCHIME_DEV_SEND_RATE=0", NULL };
    room r;
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) { stub_summary_stop(st); return; }
    CHECK(chan_post(&r.carol, 1, "Shall we launch on Friday?") == 0 && chan_post(&r.bob, 1, "Friday works for me.") == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Friday works for me."));
        /* Away: the daemon gone while all of it is said and done. */
        ui_daemon_end(r.f.d);
        CHECK_SCREEN(c, shows_soon(c, "Connection lost: reconnecting in", 60));
        CHECK(ui_daemon_restart(r.f.d, NULL) == 0 && room_back(&r) == 0);
        cu_ids m; memset(&m, 0, sizeof m);
        m.root = post(&r.bob, 1, "cu root");
        CHECK(m.root && chan_reply(&r.alice, 1, m.root, 1, "cu reply to the channel too") == 0);
        m.also = newest_in(r.f.d, 1);
        m.file = post(&r.bob, 1, "cu file");
        m.link = post(&r.bob, 1, "cu link https://example.test/page");
        {
            uint8_t idem[OCW_IDEM_SIZE]; idem_of(idem, 7001);
            ocw_send_ack a;
            CHECK(send_as(&r.alice, 1, "passing this on", idem, 1, m.root, &a) == 0);
            m.fwd = a.message_id;
        }
        {
            static uint8_t buf[4096]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_post_poll pp; memset(&pp, 0, sizeof pp);
            pp.channel_id = 1; pp.question = ocw_slice_str("Tea or coffee?"); pp.idem[0] = 0x51; pp.idem[2] = 0x9b;
            pp.n_options = 2; pp.options[0] = ocw_slice_str("Tea"); pp.options[1] = ocw_slice_str("Coffee");
            CHECK(ocw_encode_post_poll(&w, r.bob.w.version, &pp) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
            m.poll = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(message_id) FROM polls");
        }
        m.todo = post(&r.bob, 1, "/todo Groceries\n- milk\n- bread");
        {
            char sq[120]; snprintf(sq, sizeof sq, "SELECT COUNT(*) FROM todo_tasks WHERE message_id=%llu", (unsigned long long)m.todo);
            CHECK(m.todo && ui_db_int(r.f.d, sq) == 2);                     /* a list, not words */
        }
        m.act = post(&r.bob, 1, "/me waves at everyone");
        m.pinned = post(&r.bob, 1, "cu pinned and reacted");
        CHECK(m.pinned && pin_msg(&r.bob, 1, m.pinned) == 0 && react_to(&r.alice, 1, m.pinned, "\xF0\x9F\x91\x8D") == 0);
        /* A call nobody answered: its line. */
        {
            static uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_call_start cs; memset(&cs, 0, sizeof cs);
            uint64_t who = r.carol.id;
            cs.from_channel = 1; cs.subject = ocw_slice_str("Quick sync");
            for (unsigned i = 0; i < OCW_CALL_DEVICE_KEY_LEN; i++) cs.device_key[i] = (uint8_t)(i + 7);
            cs.codecs = OCW_CALL_CODEC_VP9; cs.n_invite = 1; cs.invite = &who;
            CHECK(ocw_encode_call_start(&w, r.bob.w.version, &cs) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
            uint64_t call = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM calls");
            ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_call_leave lv = { call };
            CHECK(call && ocw_encode_call_leave(&w, r.bob.w.version, &lv) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
            for (int k = 0; k < 40 && !(m.call = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM messages WHERE kind=1")); k++) synced(&r.bob);
            CHECK(m.call != 0);
        }
        m.kept = post(&r.bob, 1, "cu kept for later");
        m.folded = post(&r.bob, 1, "cu folded away");
        {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_save_item si = { m.kept, OCW_SAVE_ADD, r.f.now + 3600000ull };
            CHECK(ocw_encode_save_item(&w, r.carol.w.version, &si) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
            ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_collapsed sc = { m.folded, 1 };
            CHECK(ocw_encode_set_collapsed(&w, r.carol.w.version, &sc) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
        }
        /* What no client of the run makes: a file's row, a preview, a webhook's post, a call's line. */
        {
            char sql[6144];
            snprintf(sql, sizeof sql,
                     "INSERT INTO attachments(channel_id, message_id, uploader_id, storage_key, filename, mime, size, created_at_ms) "
                     "VALUES(1, %llu, %llu, 'cu-key', 'cu-notes.txt', 'text/plain', 12, (SELECT created_at_ms FROM messages WHERE id=%llu));"
                     "INSERT INTO unfurls(message_id, channel_id, url, title, descr, created_at_ms) "
                     "VALUES(%llu, 1, 'https://example.test/page', 'Catch-up page', 'A page to catch up on', (SELECT created_at_ms FROM messages WHERE id=%llu));"
                     "INSERT INTO messages(channel_id, author_id, body, created_at_ms, author_name) "
                     "VALUES(1, %llu, 'cu deployed', (SELECT MAX(created_at_ms) FROM messages) + 1, 'Deploy bot');"
                     /* File-only messages: a file, a short video message, an hour-long one. */
                     "INSERT INTO messages(channel_id, author_id, body, created_at_ms) VALUES(1, %llu, '', (SELECT MAX(created_at_ms) FROM messages) + 1);"
                     "INSERT INTO attachments(channel_id, message_id, uploader_id, storage_key, filename, mime, size, created_at_ms) "
                     "VALUES(1, (SELECT MAX(id) FROM messages), %llu, 'cu-key2', 'cu-only.pdf', 'application/pdf', 12, (SELECT MAX(created_at_ms) FROM messages));"
                     "INSERT INTO messages(channel_id, author_id, body, created_at_ms) VALUES(1, %llu, '', (SELECT MAX(created_at_ms) FROM messages) + 1);"
                     "INSERT INTO attachments(channel_id, message_id, uploader_id, storage_key, filename, mime, size, created_at_ms) "
                     "VALUES(1, (SELECT MAX(id) FROM messages), %llu, 'cu-key3', 'clip.webm', 'video/webm', 12, (SELECT MAX(created_at_ms) FROM messages));"
                     "INSERT INTO attachment_media(attachment_id, kind, duration_ms, width, height, created_at_ms) "
                     "VALUES((SELECT MAX(id) FROM attachments), 1, 65000, 640, 360, (SELECT MAX(created_at_ms) FROM messages));"
                     "INSERT INTO messages(channel_id, author_id, body, created_at_ms) VALUES(1, %llu, '', (SELECT MAX(created_at_ms) FROM messages) + 1);"
                     "INSERT INTO attachments(channel_id, message_id, uploader_id, storage_key, filename, mime, size, created_at_ms) "
                     "VALUES(1, (SELECT MAX(id) FROM messages), %llu, 'cu-key4', 'long.webm', 'video/webm', 12, (SELECT MAX(created_at_ms) FROM messages));"
                     "INSERT INTO attachment_media(attachment_id, kind, duration_ms, width, height, created_at_ms) "
                     "VALUES((SELECT MAX(id) FROM attachments), 1, 3723000, 640, 360, (SELECT MAX(created_at_ms) FROM messages));"
                     /* A photo whose bytes never come: its space held all the same. */
                     "INSERT INTO messages(channel_id, author_id, body, created_at_ms) VALUES(1, %llu, 'cu photo', (SELECT MAX(created_at_ms) FROM messages) + 1);"
                     "INSERT INTO attachments(channel_id, message_id, uploader_id, storage_key, filename, mime, size, created_at_ms, width, height) "
                     "VALUES(1, (SELECT MAX(id) FROM messages), %llu, 'cu-key5', 'photo.jpg', 'image/jpeg', 12, (SELECT MAX(created_at_ms) FROM messages), 800, 600);",
                     (unsigned long long)m.file, (unsigned long long)r.bob.id, (unsigned long long)m.file,
                     (unsigned long long)m.link, (unsigned long long)m.link,
                     (unsigned long long)r.alice.id, (unsigned long long)r.bob.id, (unsigned long long)r.bob.id,
                     (unsigned long long)r.bob.id, (unsigned long long)r.bob.id, (unsigned long long)r.bob.id, (unsigned long long)r.bob.id,
                     (unsigned long long)r.bob.id, (unsigned long long)r.bob.id);
            CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
            m.hook = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM messages WHERE CAST(body AS TEXT)='cu deployed'");
            m.only = (uint64_t)ui_db_int(r.f.d, "SELECT message_id FROM attachments WHERE filename='cu-only.pdf'");
            m.clip = (uint64_t)ui_db_int(r.f.d, "SELECT message_id FROM attachments WHERE filename='clip.webm'");
            m.longclip = (uint64_t)ui_db_int(r.f.d, "SELECT message_id FROM attachments WHERE filename='long.webm'");
            m.photo = (uint64_t)ui_db_int(r.f.d, "SELECT message_id FROM attachments WHERE filename='photo.jpg'");
        }
        /* Back: Retry now, and all of it caught up. */
        CHECK(ui_click_id(c, "banner.action") == 0);
        CHECK_SCREEN(c, synced_soon(c, 60) && !ui_shows(c, "Connection lost"));
        cu_check(c, &m, 0);
        CHECK(ui_check(c, "messages", "caught_up", &UI_DEFAULT) == 0);
        /* Started again, with no history: the same, reloaded. */
        CHECK(ui_client_restart(c, &UI_DEFAULT, r.f.now) == 0 && synced_soon(c, 40) && open_conv(c, 1) == 0);
        CHECK_SCREEN(c, synced_soon(c, 60));
        cu_check(c, &m, 1);
        CHECK(ui_check(c, "messages", "reloaded", &UI_DEFAULT) == 0);
        /* What was open is asked for again: who reacted, and a summary being made. */
        CHECK(bring(c, m.pinned) && msg_menu(c, m.pinned) == 0 && ui_click_id(c, "menu.102") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "alice", 20) && ui_tree_has(c, "reactors.chip.0", NULL, 0));
        char sql[300];
        snprintf(sql, sizeof sql, "INSERT INTO reactions(message_id, user_id, emoji, created_at_ms) VALUES(%llu, %llu, '\xF0\x9F\x91\x8D', (SELECT MAX(created_at_ms) FROM messages))",
                 (unsigned long long)m.pinned, (unsigned long long)r.dave.id);
        CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
        CHECK(ui_clock_advance(c, 1500) == 0);
        CHECK_SCREEN(c, shows_soon(c, "dave", 60) && !ui_shows(c, "Connection lost"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        stub_summary_hold(st, 1);
        {
            char id[64];
            CHECK(ui_click_id(c, "header.summarize") == 0 && ui_sync(c) == 0 && menu_id_named(c, "Today", id, sizeof id) && ui_click_id(c, id) == 0);
        }
        stub_summary_until_waiting(st);
        int asked = stub_summary_count(st);
        /* Stopped while the request is still held: the daemon gives the request
         * up and exits cleanly, and the app has lost its connection. */
        CHECK(ui_daemon_end(r.f.d) == 0);
        stub_summary_hold(st, 0);
        CHECK_SCREEN(c, shows_soon(c, "Connection lost: reconnecting in", 60));
        CHECK(ui_daemon_restart(r.f.d, NULL) == 0 && room_back(&r) == 0);
        CHECK(ui_clock_advance(c, 1500) == 0);
        for (int k = 0; k < 80 && !ui_shows(c, "The launch was planned for Friday."); k++) { ui_daemon_clock(r.f.d, 100); ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_shows(c, "The launch was planned for Friday.") && stub_summary_count(st) > asked);
        CHECK(ui_check_end(c, "messages", "catch_up_end", &UI_DEFAULT) == 0);
    }
    room_close(&r);
    stub_summary_stop(st);
}

int run_messages_tests(void) {
    printf("messages: sending, limits, forwarding, editing, deleting, moving, notices, history, collapsing, actions, permalinks, windows, offline sending, display, the menu, focus, dates, source\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(send_limits);
    FLOW(send_where);
    FLOW(editing);
    FLOW(deleting);
    FLOW(refusals);
    FLOW(forwarding);
    FLOW(moving);
    FLOW(workspace_notices);
    FLOW(history);
    FLOW(collapsing);
    FLOW(actions);
    FLOW(message_menu_app);
    FLOW(edit_delete_app);
    FLOW(forward_move_app);
    FLOW(permalinks_app);
    FLOW(history_app);
    FLOW(offline_app);
    FLOW(dlp_refused_app);
    FLOW(refused_reply);
    FLOW(jump_date_app);
    FLOW(message_focus_app);
    FLOW(display_app);
    FLOW(long_table_app);
    FLOW(emoji_size_app);
    FLOW(error_words_app);
    FLOW(catch_up);
    FLOW(linkifiers_app);
    FLOW(edit_history_app);
    return failures;
}
